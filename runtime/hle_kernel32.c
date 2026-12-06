#include "host.h"
#include "sched.h"
#include <string.h>

#include <stdio.h>

HLE(GetCurrentProcess) { RET((uint64_t)-1); }
HLE(GetCurrentThread) { RET((uint64_t)-2); }
HLE(GetCurrentProcessId) { RET(0x1000); }
HLE(GetCurrentThreadId) { RET((uint64_t)c->tid); }
HLE(IsDebuggerPresent) { RET(0); }
HLE(IsProcessorFeaturePresent)
{
    uint32_t f = (uint32_t)A1;
    RET(f == 6 || f == 7 || f == 10 || f == 13 || f == 36 || f == 37 || f == 38);
}
/* strictly increasing: the browser's clock is coarse (0.1 ms or worse), and code that divides by the time between two
   reads would divide by zero where Windows' 100 ns counter always moves */
#ifdef UEW_THREADS
static uint64_t qpc_now(void)
{
    static uint64_t last;
    uint64_t v = host_ticks_ns() / 100, l = __atomic_load_n(&last, __ATOMIC_RELAXED);
    do { if (v <= l) v = l + 1; } while (!__atomic_compare_exchange_n(&last, &l, v, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    return v;
}
#endif
/* every read is real: code that times a stretch of work between two reads (Unreal's startup benchmark, which picks the
   graphics quality) would otherwise see no time pass */
HLE(QueryPerformanceCounter)
{
#ifndef UEW_THREADS
    static uint64_t last;
    uint64_t v = host_ticks_ns() / 100;
    if (v <= last) v = last + 1;
    last = v;
#else
    uint64_t v = qpc_now();
#endif
    ST64(A1, v);
    RET(1);
}
HLE(QueryPerformanceFrequency) { ST64(A1, 10000000); RET(1); }
HLE(GetSystemTimeAsFileTime) { ST64(A1, host_time_100ns()); RET(0); }
HLE(GetSystemTimePreciseAsFileTime) { ST64(A1, host_time_100ns()); RET(0); }
HLE(GetTickCount) { RET((uint32_t)(host_ticks_ns() / 1000000)); }
HLE(GetTickCount64) { RET(host_ticks_ns() / 1000000); }
HLE(InitializeSListHead) { memset(G2H(A1), 0, 2 * GP); RET(0); }
/* x64 frame walking from .pdata (rt.c): the CRT's exception code and stack walkers use these */
void rt_cx_capture(CPU* c, uint64_t ctx, uint64_t rip, uint64_t rsp);
uint64_t rt_uw_lookup(uint64_t pc, uint64_t* ib);
uint64_t rt_uw_virtual(uint64_t ib, uint64_t pc, uint64_t fe, uint64_t ctx, uint64_t* hd, uint64_t* est, uint32_t want);
HLE(RtlCaptureContext) { if (!RT_G32 && A1) rt_cx_capture(c, A1, LD64(R(4)), R(4) + 8); RET(0); }
HLE(RtlLookupFunctionEntry)
{
    uint64_t ib = 0, fe = RT_G32 ? 0 : rt_uw_lookup(A1, &ib);
    if (A2) ST64(A2, ib);
    RET(fe);
}
HLE(RtlVirtualUnwind)
{
    /* (handler type, image base, pc, function entry, context, &handler data, &establisher frame, pointers) */
    uint64_t hd = 0, est = 0, h = rt_uw_virtual(A2, A3, A4, ARG(5), &hd, &est, (uint32_t)A1);
    if (ARG(6)) ST64(ARG(6), hd);
    if (ARG(7)) ST64(ARG(7), est);
    RET(A1 ? h : 0);
}
HLE(UnhandledExceptionFilter) { RET(0); }
HLE(SetUnhandledExceptionFilter) { RET(0); }
HLE(TerminateProcess) { host_log("[exit] TerminateProcess(%d) from %llx", (int)A2, (unsigned long long)LD64(R(4))); rt_exit((int)A2); }
void rt_backtrace(CPU* c, const char* tag);
HLE(ExitProcess) { int code = (int)A1; host_log("[exit] ExitProcess(%d)", code); rt_backtrace(c, "exit"); rt_detach_all(c); rt_exit(code); }
HLE(GetProcessHeap) { RET(0x7000); }
HLE(HeapAlloc) { RET((A2 & 8) ? g_calloc(A3) : g_alloc(A3)); }
HLE(HeapFree) { g_free(A3); RET(1); }
HLE(HeapReAlloc) { RET(g_realloc(A3, A4)); }
HLE(HeapSize) { RET(g_size(A3)); }
HLE(EncodePointer) { RET(A1); }
HLE(DecodePointer) { RET(A1); }
HLE(OutputDebugStringA) { host_log("[debug] %s", GSTR(A1)); RET(0); }

static int tls_used[1088];
static uint64_t tls_addr(CPU* c, uint64_t i, int create);
HLE(TlsAlloc) { for (int i = 0; i < 1088; i++) if (!tls_used[i]) { tls_used[i] = 1; STP(tls_addr(c, (uint64_t)i, 1), 0); RET(i); return; } RET(0xFFFFFFFF); }
HLE(TlsFree) { if (A1 < 1088) tls_used[A1] = 0; RET(1); }
/* TLS values are per thread, where Windows keeps them: TEB TlsSlots (+0x1480, 64) then TlsExpansionSlots (+0x1780) */
/* 32-bit TEB: TlsSlots at +0xE10, TlsExpansionSlots at +0xF94 */
static uint64_t tls_addr(CPU* c, uint64_t i, int create)
{
    uint64_t slots = RT_G32 ? 0xE10 : 0x1480, exp = RT_G32 ? 0xF94 : 0x1780;
    if (i < 64) return c->gsbase + slots + GP * i;
    uint64_t ex = LDP(c->gsbase + exp);
    if (!ex) {
        if (!create) return 0;
        ex = g_calloc(8 * 1024);
        STP(c->gsbase + exp, ex);
    }
    return ex + GP * (i - 64);
}
HLE(TlsGetValue) { uint64_t a = A1 < 1088 ? tls_addr(c, A1, 0) : 0; RET(a ? LDP(a) : 0); }
HLE(TlsSetValue) { if (A1 < 1088) STP(tls_addr(c, A1, 1), A2); RET(1); }
HLE(FlsAlloc) { hle_TlsAlloc(c); }
HLE(FlsFree) { hle_TlsFree(c); }
HLE(FlsGetValue) { hle_TlsGetValue(c); }
HLE(FlsSetValue) { hle_TlsSetValue(c); }

/* Locks are real: a green thread can be switched out inside one (time slices, blocking calls), so another thread
   that wants it yields until it is free. CRITICAL_SECTION keeps RecursionCount at +12 and OwningThread at +16 (+8 and
   +12 in 32-bit code); an SRW lock word is 1 when held exclusively, else 2 per shared holder. */
#define CS_REC(cs) ((cs) + (RT_G32 ? 8 : 12))
#define CS_OWNER(cs) ((cs) + (RT_G32 ? 12 : 16))
static int cs_free(GThread* t) { uint64_t o = LDP(CS_OWNER(t->block_a)); return !o || o == (uint64_t)t->tid; }
/* the owner is claimed with a compare-and-swap, so with real threads the uncontended case needs no global lock */
static int cs_claim(uint64_t cs, uint64_t me)
{
    return RT_G32 ? ATCAS32(CS_OWNER(cs), 0, me) == 0 : ATCAS64(CS_OWNER(cs), 0, me) == 0;
}
void cs_enter(CPU* c, uint64_t cs)
{
    uint64_t me = sched_current_id();
    uint64_t owner = LDP(CS_OWNER(cs));
    if (owner != me && !cs_claim(cs, me)) {
        rt_lock();
        sched_current()->block_a = cs;
        while (!cs_claim(cs, me)) sched_block(c, cs_free, ~0ull);
        rt_unlock();
    }
    ST32(CS_REC(cs), LD32(CS_REC(cs)) + 1);
}
/* like Windows, any thread may leave (some code hands a section from one thread to another) */
void cs_leave(uint64_t cs)
{
    if (!LDP(CS_OWNER(cs))) return;
    uint32_t r = LD32(CS_REC(cs));
    if (r > 1) { ST32(CS_REC(cs), r - 1); return; }
    ST32(CS_REC(cs), 0);
    if (RT_G32) ATXCHG32(CS_OWNER(cs), 0); else ATXCHG64(CS_OWNER(cs), 0);
    sched_notify();
}
static void cs_init(uint64_t cs) { memset(G2H(cs), 0, RT_G32 ? 24 : 40); ST32(cs + GP, 0xFFFFFFFF); }
HLE(InitializeCriticalSection) { cs_init(A1); RET(0); }
HLE(InitializeCriticalSectionAndSpinCount) { cs_init(A1); RET(1); }
HLE(InitializeCriticalSectionEx) { cs_init(A1); RET(1); }
HLE(EnterCriticalSection) { cs_enter(c, A1); RET(0); }
HLE(LeaveCriticalSection) { cs_leave(A1); RET(0); }
HLE(TryEnterCriticalSection)
{
    uint64_t owner = LDP(CS_OWNER(A1)), me = sched_current_id();
    if (owner != me && !cs_claim(A1, me)) { RET(0); return; }
    ST32(CS_REC(A1), LD32(CS_REC(A1)) + 1);
    RET(1);
}
HLE(DeleteCriticalSection) { RET(0); }

static void cs_desc(GThread* t, char* out, int cap)
{
    snprintf(out, cap, " %llx owned by %llu (depth %u)", (unsigned long long)t->block_a, (unsigned long long)LDP(CS_OWNER(t->block_a)),
             (unsigned)LD32(CS_REC(t->block_a)));
}
/* SRW lock word: bit 0 held exclusively, bit 1 a writer is waiting, readers counted in steps of 4. Taking and leaving
   are one atomic operation; only a thread that has to wait takes the global lock (real threads) and blocks. A waiting
   writer makes new readers queue behind it, as on Windows, so readers can't starve it */
static uint64_t srw_cas(uint64_t l, uint64_t e, uint64_t n) { return RT_G32 ? ATCAS32(l, e, n) : ATCAS64(l, e, n); }
static int srw_try(uint64_t l, int shared)
{
    uint64_t v = LDP(l);
    if (shared) return !(v & 3) && srw_cas(l, v, v + 4) == v;
    return v == 0 && srw_cas(l, 0, 1) == 0;
}
static int srw_free(GThread* t);
static void srw_desc(GThread* t, char* out, int cap)
{
    uint64_t v = LDP(t->block_a);
    snprintf(out, cap, " %llx wanted %s, held %s%s", (unsigned long long)t->block_a, t->block_b ? "shared" : "exclusive",
             (v & 1) ? "exclusive" : (v >> 2) ? "shared" : "by nobody", (v & 2) ? ", writer waiting" : "");
}
INIT_FN(lock_names)
{
    sched_name_check(cs_free, "critical section", cs_desc);
    sched_name_check(srw_free, "SRW lock", srw_desc);
}
static int srw_free(GThread* t)
{
    uint64_t v = LDP(t->block_a);
    return t->block_b ? !(v & 3) : !(v & ~2ull);
}
void srw_acquire(CPU* c, uint64_t l, int shared)
{
    if (srw_try(l, shared)) return;
    rt_lock();
    GThread* t = sched_current();
    for (;;) {
        uint64_t v = LDP(l);
        if (shared ? !(v & 3) : !(v & ~2ull)) {
            uint64_t n = v + 4;
            if (!shared) {
                /* keep the waiting mark while another writer still waits */
                GThread* w = sched_find_blocked(srw_free, l, 0);
                n = 1 | (w && w != t ? 2 : 0);
            }
            if (srw_cas(l, v, n) == v) break;
            continue;
        }
        if (!shared && !(v & 2)) { srw_cas(l, v, v | 2); continue; }
        t->block_a = l;
        t->block_b = (uint64_t)shared;
        sched_block(c, srw_free, ~0ull);
        t->block_a = 0;
    }
    rt_unlock();
}
void srw_release(uint64_t l, int shared)
{
    if (shared) { if (RT_G32) ATADD32(l, (uint64_t)-4); else ATADD64(l, (uint64_t)-4); }
    else for (uint64_t v = LDP(l); srw_cas(l, v, v & ~1ull) != v; v = LDP(l)) {}
    sched_notify();
}
HLE(InitializeSRWLock) { STP(A1, 0); RET(0); }
HLE(AcquireSRWLockExclusive) { srw_acquire(c, A1, 0); RET(0); }
HLE(ReleaseSRWLockExclusive) { srw_release(A1, 0); RET(0); }
HLE(AcquireSRWLockShared) { srw_acquire(c, A1, 1); RET(0); }
HLE(ReleaseSRWLockShared) { srw_release(A1, 1); RET(0); }
HLE(TryAcquireSRWLockExclusive) { RET(srw_try(A1, 0)); }
HLE(TryAcquireSRWLockShared) { RET(srw_try(A1, 1)); }

HLE(VirtualAlloc)
{
    uint64_t addr = A1, size = A2, r = 0;
    /* Unity's baselib wants N bytes aligned to N and reserves 2N - 4 KB to find them; on Windows the rest is free
       address space, here it is real memory (16 such blocks of 512 MB ran a 10 GB guest out). Hand back an aligned
       block of just N: baselib's aligned start is then the block itself and it never touches the rest */
    uint64_t half = (size + 0x1000) / 2;
    if (!addr && (A3 & 0x3000) == 0x2000 && size >= (64u << 20) && !((size + 0x1000) & size) && !RT_G32) {
        extern uint64_t MEM_SIZE;
        for (uint64_t a = (MEM_SIZE - half) & ~(half - 1); a >= half && !r; a -= half) r = g_pages_at(a, half);
    }
    if (r) {}
    else if (!addr) r = g_pages(size);
    else if (g_pages_query(addr, NULL)) r = addr & ~0xFFFull;
    else r = g_pages_at(addr & ~0xFFFFull, size + (addr & 0xFFFF));
    /* ?memdebug=1: big reservations and failures */
    static int dbg = -1, said;
    if (dbg < 0) dbg = host_query_flag("memdebug");
    static uint64_t watch = ~0ull;
    if (watch == ~0ull) watch = (uint64_t)host_query_hex("memwatch");
    if (watch && ((r && watch - r < size) || (addr && watch - addr < size)))
        host_log("[memwatch] VirtualAlloc(%llx, %llx, %llx) = %llx from %llx thread %u", (unsigned long long)addr, (unsigned long long)size,
                 (unsigned long long)A3, (unsigned long long)r, (unsigned long long)LDP(R(4)), sched_current_id());
    if (dbg && (size >= (64u << 20) || !r) && said++ < 200) {
        host_log("[mem] VirtualAlloc(%llx, %llx, %llx, %llx) = %llx from %llx thread %u", (unsigned long long)addr, (unsigned long long)size,
                 (unsigned long long)A3, (unsigned long long)A4, (unsigned long long)r, (unsigned long long)LDP(R(4)), sched_current_id());
        /* the allocator's own frames come first; a deep scan reaches whoever asked for the block */
        void rt_backtrace_n(CPU* c, const char* tag, int max);
        if (r && !RT_G32) rt_backtrace_n(c, "mem", 48);
    }
    RET(r);
}
HLE(VirtualFree)
{
    uint64_t len, base = g_pages_query(A1, &len);
    static int dbg = -1;
    if (dbg < 0) dbg = host_query_flag("memdebug");
    if (dbg && base && len >= (64u << 20))
        host_log("[mem] VirtualFree(%llx, %llx, %llx): block %llx+%llx%s from %llx", (unsigned long long)A1, (unsigned long long)A2,
                 (unsigned long long)A3, (unsigned long long)base, (unsigned long long)len, A3 & 0x8000 ? " released" : " decommitted",
                 (unsigned long long)LDP(R(4)));
    static uint64_t watch = ~0ull;
    if (watch == ~0ull) watch = (uint64_t)host_query_hex("memwatch");
    if (watch && base && watch - base < len)
        host_log("[memwatch] VirtualFree(%llx, %llx, %llx) in %llx+%llx from %llx thread %u", (unsigned long long)A1, (unsigned long long)A2,
                 (unsigned long long)A3, (unsigned long long)base, (unsigned long long)len, (unsigned long long)LDP(R(4)), sched_current_id());
    if (!base) { RET(0); return; }
    if (A3 & 0x8000) g_pages_free(base);
    else if (A3 & 0x4000) {
        uint64_t a = A1 & ~0xFFFull, n = A2 ? ((A1 + A2 + 0xFFF) & ~0xFFFull) - a : base + len - a;
        if (a + n > base + len) n = base + len - a;
        memset(G2H(a), 0, (size_t)n);
    }
    RET(1);
}
HLE(VirtualProtect) { if (A4) ST32(A4, 4); RET(1); }
HLE(GetSystemInfo)
{
    uint64_t p = GP;
    memset(G2H(A1), 0, 8 + 3 * p + 16);
    ST32(A1 + 4, 4096);
    STP(A1 + 8, 0x10000);
    STP(A1 + 8 + p, (RT_G32 && MEM_SIZE > 0x7FFF0000ull ? 0x7FFF0000ull : MEM_SIZE) - 1);
    /* the same core count as GetActiveProcessorCount and GetLogicalProcessorInformation: Unreal Engine 3 sizes its
       threads from this one, and with a single core it never starts its rendering thread (Rocket League then uses
       that thread's memory stack uninitialized and divides by zero) */
    int hle_cores(void);
    int ncores = hle_cores();
    STP(A1 + 8 + 2 * p, ncores >= 64 ? ~0ull : (1ull << ncores) - 1);
    ST32(A1 + 8 + 3 * p, (uint32_t)ncores);
    ST32(A1 + 12 + 3 * p, RT_G32 ? 586 : 8664);
    ST32(A1 + 16 + 3 * p, 65536);
    ST16(A1 + 20 + 3 * p, 6);
    RET(0);
}

void wstr_to_utf8(uint64_t p, char* out, size_t cap)
{
    size_t n = 0;
    for (; p && n + 4 < cap; p += 2) {
        uint32_t w = (uint32_t)LD16(p);
        if (!w) break;
        if (w >= 0xD800 && w < 0xDC00) { uint32_t lo = (uint32_t)LD16(p + 2); w = 0x10000 + ((w - 0xD800) << 10) + (lo - 0xDC00); p += 2; }
        if (w < 0x80) out[n++] = (char)w;
        else if (w < 0x800) { out[n++] = (char)(0xC0 | (w >> 6)); out[n++] = (char)(0x80 | (w & 63)); }
        else if (w < 0x10000) { out[n++] = (char)(0xE0 | (w >> 12)); out[n++] = (char)(0x80 | ((w >> 6) & 63)); out[n++] = (char)(0x80 | (w & 63)); }
        else { out[n++] = (char)(0xF0 | (w >> 18)); out[n++] = (char)(0x80 | ((w >> 12) & 63)); out[n++] = (char)(0x80 | ((w >> 6) & 63)); out[n++] = (char)(0x80 | (w & 63)); }
    }
    out[n] = 0;
}

size_t utf8_to_wstr(const char* s, uint64_t out, size_t cap)
{
    size_t n = 0;
    const uint8_t* p = (const uint8_t*)s;
    while (*p && n + 1 < cap) {
        uint32_t w = *p++;
        if (w >= 0xF0) { w = ((w & 7) << 18) | ((p[0] & 63) << 12) | ((p[1] & 63) << 6) | (p[2] & 63); p += 3; }
        else if (w >= 0xE0) { w = ((w & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63); p += 2; }
        else if (w >= 0xC0) { w = ((w & 31) << 6) | (p[0] & 63); p += 1; }
        if (w >= 0x10000) { if (n + 2 >= cap) break; w -= 0x10000; ST16(out + 2 * n++, 0xD800 + (w >> 10)); ST16(out + 2 * n++, 0xDC00 + (w & 1023)); }
        else ST16(out + 2 * n++, w);
    }
    if (cap) ST16(out + 2 * n, 0);
    return n;
}

static const char* hle_modules[] = { "kernel32.dll", "kernelbase.dll", "ntdll.dll", "user32.dll", "gdi32.dll", "advapi32.dll",
    "ole32.dll", "oleaut32.dll", "shell32.dll", "shlwapi.dll", "ws2_32.dll", "winmm.dll", "xinput1_3.dll", "xinput1_4.dll",
    "xinput9_1_0.dll", "d3d11.dll", "dxgi.dll", "d3d9.dll", "dsound.dll", "xaudio2_7.dll", "xaudio2_9.dll", "dbghelp.dll",
    "version.dll", "imm32.dll", "dwmapi.dll", "setupapi.dll", "iphlpapi.dll", "winhttp.dll", "wininet.dll", "crypt32.dll",
    "bcrypt.dll", "d3dcompiler_47.dll", "dinput8.dll", "hid.dll", "psapi.dll", "powrprof.dll", "secur32.dll", "normaliz.dll",
    "steam_api64.dll", "xaudio2_9redist.dll", "x3daudio1_7.dll", "eossdk-win64-shipping.dll", "eossdk-win32-shipping.dll", NULL };
#define HLE_MOD_BASE 0x7FF00000ull
#define SKIP_MOD_BASE 0x7FE00000ull
void hle_set_error(uint32_t e);
static char skipped[32][64];
static int nskipped;
void guest_to_host(const char* guest, char* out, size_t cap);

static uint64_t module_handle(const char* name)
{
    if (!name) return g_exe_base;
    const ModuleInfo* m = rt_find_module(name);
    if (m) return m->base;
    const char* base = name;
    for (const char* p = name; *p; p++)
        if (*p == '\\' || *p == '/') base = p + 1;
    char tmp[260];
    snprintf(tmp, sizeof tmp, "%s", base);
    for (char* p = tmp; *p; p++) if (*p >= 'A' && *p <= 'Z') *p += 32;
    if (!strchr(tmp, '.')) strcat(tmp, ".dll");
    if (!strncmp(tmp, "api-ms-win-", 11) || !strncmp(tmp, "ext-ms-", 7)) return HLE_MOD_BASE;
    for (int i = 0; hle_modules[i]; i++)
        if (!strcmp(hle_modules[i], tmp)) return HLE_MOD_BASE + 0x10000ull * (i + 1);
    for (int i = 0; i < nskipped; i++) if (!strcmp(skipped[i], tmp)) return SKIP_MOD_BASE + 0x10000ull * (uint64_t)i;
    return 0;
}

/* DLLs the build leaves out on purpose (GPU vendor upscalers, ML runtimes, crash reporters): a game that loads one
   gets a stand-in module so plugins that only check for the file carry on; it exports nothing */
static int skipped_dll(const char* lower)
{
    static const char* pat[] = { "nvngx", "sl.", "libxess", "libxell", "amd_fidelityfx", "ffx_", "directml", "crashpad",
                                 "msquic", "nvlowlatency", "gfsdk_aftermath", "winpixeventruntime", "openimagedenoise", "gfnruntimesdk", 0 };
    for (int i = 0; pat[i]; i++) if (!strncmp(lower, pat[i], strlen(pat[i])) || (strstr(lower, pat[i]) && pat[i][strlen(pat[i]) - 1] != '.')) return 1;
    return 0;
}
static uint64_t load_skipped(const char* name)
{
    const char* base = name;
    for (const char* p = name; *p; p++) if (*p == 92 || *p == '/') base = p + 1;
    char tmp[260];
    snprintf(tmp, sizeof tmp, "%s", base);
    for (char* p = tmp; *p; p++) if (*p >= 'A' && *p <= 'Z') *p += 32;
    if (!strchr(tmp, '.')) strcat(tmp, ".dll");
    if (!skipped_dll(tmp) || nskipped >= 32) return 0;
    if (base != name) {
        char host[1200];
        HostStat st;
        guest_to_host(name, host, sizeof host);
        if (!host_stat(host, &st)) return 0;
    }
    for (int i = 0; i < nskipped; i++) if (!strcmp(skipped[i], tmp)) return SKIP_MOD_BASE + 0x10000ull * (uint64_t)i;
    snprintf(skipped[nskipped], sizeof skipped[0], "%s", tmp);
    return SKIP_MOD_BASE + 0x10000ull * (uint64_t)nskipped++;
}

HLE(GetModuleHandleA) { RET(module_handle(A1 ? GSTR(A1) : NULL)); }
HLE(GetModuleHandleW) { char n[520]; if (A1) wstr_to_utf8(A1, n, sizeof n); RET(module_handle(A1 ? n : NULL)); }
HLE(GetModuleHandleExW) { char n[520]; uint64_t h; if (A1 & 4) { const ModuleInfo* m = rt_module_at(A2); h = m ? m->base : 0; } else { if (A2) wstr_to_utf8(A2, n, sizeof n); h = module_handle(A2 ? n : NULL); } if (A3) STP(A3, h); RET(h != 0); }
HLE(GetModuleHandleExA) { uint64_t h; if (A1 & 4) { const ModuleInfo* m = rt_module_at(A2); h = m ? m->base : 0; } else h = module_handle(A2 ? GSTR(A2) : NULL); if (A3) STP(A3, h); RET(h != 0); }
/* every module asked for, once: what a game tries to load says which features it turns on */
static void note_load(const char* n, uint64_t h)
{
    static uint32_t seen[256];
    static int nseen;
    uint32_t k = 2166136261u;
    for (const char* p = n; *p; p++) k = (k ^ (uint8_t)(*p | 0x20)) * 16777619u;
    for (int i = 0; i < nseen; i++) if (seen[i] == k) return;
    if (nseen < 256) seen[nseen++] = k;
    host_log(h ? "[load] LoadLibrary(%s)" : "[load] LoadLibrary(%s) failed", n);
}
HLE(LoadLibraryA) { uint64_t h = module_handle(GSTR(A1)); if (!h) h = load_skipped(GSTR(A1)); note_load(GSTR(A1), h); RET(h); }
HLE(LoadLibraryW) { char n[520]; wstr_to_utf8(A1, n, sizeof n); uint64_t h = module_handle(n); if (!h) h = load_skipped(n); note_load(n, h); RET(h); }
HLE(LoadLibraryExA) { hle_LoadLibraryA(c); }
HLE(LoadLibraryExW) { hle_LoadLibraryW(c); }
HLE(FreeLibrary) { RET(1); }
HLE(GetProcAddress)
{
    uint64_t h = A1;
    const char* name = A2 < 0x10000 ? (const char*)(uintptr_t)A2 : GSTR(A2);
    /* a stand-in module exports nothing: callers that look functions up see them missing and skip the feature */
    if (h >= SKIP_MOD_BASE && h < HLE_MOD_BASE) { hle_set_error(127); RET(0); return; }
    if (h >= HLE_MOD_BASE && A2 < 0x10000) {
        GuestFn hle_by_ordinal(const char* dll, const char* name);
        uint64_t i = (h - HLE_MOD_BASE) / 0x10000;
        char ord[16];
        snprintf(ord, sizeof ord, "#%u", (unsigned)A2);
        GuestFn f = i >= 1 && i <= sizeof hle_modules / sizeof *hle_modules - 1 ? hle_by_ordinal(hle_modules[i - 1], ord) : NULL;
        if (!f) { static int said; if (said++ < 40) host_log("[load] GetProcAddress(%s, %s) not implemented", i >= 1 && i <= sizeof hle_modules / sizeof *hle_modules - 1 ? hle_modules[i - 1] : "?", ord); }
        RET(f ? rt_dyn_thunk(f, ord) : 0);
        return;
    }
    if (h >= HLE_MOD_BASE) {
        uint64_t t = rt_thunk_by_name(name);
        uint64_t eos_proc(const char* name);
        if (!t && !strncmp(name, "EOS_", 4)) t = eos_proc(name);
        uint64_t steam_flat_proc(const char* name);
        if (!t && !strncmp(name, "SteamAPI_", 9)) t = steam_flat_proc(name);
        static int said;
        if (!t && said++ < 40) host_log("[load] GetProcAddress(%s, %s) not implemented", (h - HLE_MOD_BASE) / 0x10000 >= 1 ? hle_modules[(h - HLE_MOD_BASE) / 0x10000 - 1] : "system", name);
        RET(t);
        return;
    }
    uint64_t hle_export_override(const char* module, const char* name);
    const ModuleInfo* m = A2 >= 0x10000 ? rt_module_at(h) : NULL;
    uint64_t o = m ? hle_export_override(m->name, name) : 0;
    uint64_t r = o ? o : rt_get_export(h, name);
    if (!r) {
        static int said;
        const ModuleInfo* mi = rt_module_at(h);
        if (said++ < 40) host_log("[load] GetProcAddress(%s, %s) not found", mi ? mi->name : "?", A2 < 0x10000 ? "#ordinal" : name);
    }
    RET(r);
}

static void module_path(uint64_t h, char* out, size_t cap)
{
    const ModuleInfo* m = rt_module_at(h ? h : g_exe_base);
    char exe[600];
    snprintf(exe, sizeof exe, "C:\\%s", g_exe_rel);
    for (char* p = exe; *p; p++) if (*p == '/') *p = '\\';
    if (!m || !m->is_dll) { snprintf(out, cap, "%s", exe); return; }
    char* slash = strrchr(exe, '\\');
    if (slash) slash[1] = 0;
    snprintf(out, cap, "%s%s", exe, m->name);
}
HLE(GetModuleFileNameA) { char p[300]; module_path(A1, p, sizeof p); size_t n = strlen(p); if (n >= A3) n = A3 ? A3 - 1 : 0; memcpy(G2H(A2), p, n); if (A3) ST8(A2 + n, 0); RET(n); }
HLE(GetModuleFileNameW) { char p[300]; module_path(A1, p, sizeof p); RET(utf8_to_wstr(p, A2, (size_t)A3)); }