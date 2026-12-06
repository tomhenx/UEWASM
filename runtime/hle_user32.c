#include "host.h"
#include "sched.h"

#include <stdio.h>
#include <stdlib.h>

typedef struct { uint64_t proc; char name[128]; uint64_t atom; } WClass;
typedef struct { uint64_t hwnd, proc; int w, h, x, y, visible; uint64_t style, exstyle, userdata; unsigned tid; } Wnd;
/* tid: the thread whose queue it is in (the window's creator, or a PostThreadMessage target); 0 = any thread */
typedef struct { uint64_t hwnd, wparam, lparam; uint32_t msg, time; unsigned tid; } Msg;

static WClass classes[64];
static int nclasses;
static Wnd wins[64];
static int nwins;
/* every thread's posted messages in one list, in posting order; each thread takes only its own (as Windows keeps a
   queue per thread: a thread waiting in GetMessage for its thread messages mustn't take the game window's input) */
enum { QMAX = 1024 };
static Msg queue[QMAX];
static int qn;
static uint8_t keys[256];
static int mouse_x, mouse_y, cursor_count;
/* the "desktop" is the canvas, so games default to the render size the page asked for */
static int screen_dim(int i) { int w, h; host_canvas_size(&w, &h); return i ? h : w; }
#define screen_w screen_dim(0)
#define screen_h screen_dim(1)
static int quit_posted;
static uint64_t raw_pending_dx, raw_pending_dy;
static int raw_x, raw_y, raw_buttons;
/* raw input (WM_INPUT): one record per event, handed out by GetRawInputData (the message's lParam is the record's
   sequence number) or drained by GetRawInputBuffer (Unity's input system reads the keyboard only this way) */
typedef struct { uint32_t seq; uint8_t kb; uint16_t make, kflags, vk; uint32_t msg; int32_t dx, dy; uint16_t bflags; int16_t bdata; } RawEv;
#define RAWQ 512
static RawEv rawq[RAWQ];
static uint32_t rawq_w = 1, rawq_r = 1;   /* next sequence to write / first not drained by GetRawInputBuffer */
static int raw_wanted(int usage);
static uint32_t raw_push(RawEv e)
{
    uint32_t q = __atomic_fetch_add(&rawq_w, 1, __ATOMIC_ACQ_REL);
    e.seq = q;
    rawq[q % RAWQ] = e;
    return q;
}
static uint32_t raw_fill(uint64_t d, const RawEv* e)
{
    uint32_t n = e->kb ? 40 : 48;
    memset(G2H(d), 0, n);
    ST32(d, e->kb ? 1 : 0);
    ST32(d + 4, n);
    ST64(d + 8, e->kb ? 0x60002 : 0x60001);
    if (e->kb) { ST16(d + 24, e->make); ST16(d + 26, e->kflags); ST16(d + 30, e->vk); ST32(d + 32, e->msg); }
    else { ST16(d + 28, e->bflags); ST16(d + 30, (uint16_t)e->bdata); ST32(d + 36, (uint32_t)e->dx); ST32(d + 40, (uint32_t)e->dy); }
    return n;
}
/* DirectInput reads key states and its own mouse motion (relative, consumed per read) */
static int di_dx, di_dy, di_dz;
int user32_key(int vk) { return keys[vk & 255] & 0x80; }
void user32_di_mouse(int* dx, int* dy, int* dz) { *dx = di_dx; *dy = di_dy; *dz = di_dz; di_dx = di_dy = di_dz = 0; }

#define HWND_BASE 0x20000ull
#define WM_SIZE 0x0005
#define WM_CHAR 0x0102
#define WM_INPUT 0x00FF
static int in_dbg = -1;
#define IL(...) do { if (in_dbg < 0) in_dbg = host_query_flag("inputdebug"); if (in_dbg) host_log("[input] " __VA_ARGS__); } while (0)
#define IS_KEY(m) ((m) >= 0x100 && (m) <= 0x109)

static Wnd* wnd(uint64_t h)
{
    for (int i = 0; i < nwins; i++)
        if (wins[i].hwnd == h) return &wins[i];
    return nwins ? &wins[0] : NULL;
}

static Wnd* wnd_exact(uint64_t h)
{
    for (int i = 0; i < nwins; i++)
        if (wins[i].hwnd == h) return &wins[i];
    return NULL;
}

static void post_to(unsigned tid, uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp)
{
    if (qn == QMAX) return;
    queue[qn++] = (Msg){ hwnd, wp, lp, msg, (uint32_t)(host_ticks_ns() / 1000000), tid };
}

/* a window's messages go to the thread that created it */
static void post(uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp)
{
    Wnd* w = wnd_exact(hwnd);
    post_to(w ? w->tid : 0, hwnd, msg, wp, lp);
}

/* the first message for this thread that passes GetMessage/PeekMessage's filters (window: 0 any, -1 thread
   messages only; message range: both 0 = all), or -1 */
static int find_msg(uint64_t hwnd, uint32_t lo, uint32_t hi)
{
    unsigned me = sched_current_id();
    for (int i = 0; i < qn; i++) {
        Msg* m = &queue[i];
        if (m->tid && m->tid != me) continue;
        if ((int64_t)hwnd == -1 || (uint32_t)hwnd == 0xFFFFFFFFu) { if (m->hwnd) continue; }
        else if (hwnd && m->hwnd != hwnd) continue;
        if ((lo || hi) && (m->msg < lo || m->msg > hi)) continue;
        return i;
    }
    return -1;
}

static void take_msg(int i)
{
    memmove(queue + i, queue + i + 1, sizeof queue[0] * (size_t)(qn - i - 1));
    qn--;
}

/* input goes to the window the game last showed or focused (UE makes helper windows first) */
static uint64_t focus_hwnd;
/* for other modules (winmm callbacks): a message to a window, or to the main one */
void user32_post(uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp);
static uint64_t main_hwnd(void) { return focus_hwnd ? focus_hwnd : nwins ? wins[0].hwnd : 0; }

static const uint8_t vk_to_sc[256];
/* a key message's scan code (bits 16-23) and extended-key bit (24): some engines map keys from these, not the vk */
static uint64_t key_lparam(int vk)
{
    vk &= 255;
    int ext = (vk >= 0x21 && vk <= 0x28) || vk == 0x2D || vk == 0x2E || vk == 0x5B || vk == 0x5C || vk == 0x6F || vk == 0x90 || vk == 0xA3 || vk == 0xA5;
    return ((uint64_t)vk_to_sc[vk] << 16) | ((uint64_t)ext << 24);
}

void user32_event(int type, int a, int b, int d1, int d2)
{
    uint64_t h = main_hwnd();
    if (!h) return;
    switch (type) {
    case HOST_EV_KEY_DOWN: IL("key %02x down -> window %llx (thread %u), %d queued", a & 255, (unsigned long long)h, wnd_exact(h) ? wnd_exact(h)->tid : 0, qn);
                           keys[a & 255] = 0x80; post(h, a == 0x12 ? 0x104 : 0x100, (uint64_t)a, 1 | key_lparam(a));
                           if (raw_wanted(6)) { uint64_t l = key_lparam(a); RawEv e = { 0, 1, (uint16_t)(l >> 16 & 255), (uint16_t)(l >> 24 & 1 ? 2 : 0), (uint16_t)(a & 255), a == 0x12 ? 0x104u : 0x100u };
                                                post(h, WM_INPUT, 0, raw_push(e)); }
                           break;
    case HOST_EV_KEY_UP: keys[a & 255] = 0; post(h, a == 0x12 ? 0x105 : 0x101, (uint64_t)a, 0xC0000001ull | key_lparam(a));
                         if (raw_wanted(6)) { uint64_t l = key_lparam(a); RawEv e = { 0, 1, (uint16_t)(l >> 16 & 255), (uint16_t)(1 | (l >> 24 & 1 ? 2 : 0)), (uint16_t)(a & 255), a == 0x12 ? 0x105u : 0x101u };
                                              post(h, WM_INPUT, 0, raw_push(e)); }
                         break;
    case HOST_EV_CHAR: post(h, WM_CHAR, (uint64_t)a, 1); break;
    case HOST_EV_MOUSE_MOVE:
        mouse_x = a; mouse_y = b;
        post(h, 0x200, (uint64_t)raw_buttons, (uint64_t)(uint16_t)a | ((uint64_t)(uint16_t)b << 16));
        if (d1 || d2) { raw_x += d1; raw_y += d2; di_dx += d1; di_dy += d2;
                        if (raw_wanted(2)) { RawEv e = { 0 }; e.dx = d1; e.dy = d2; post(h, WM_INPUT, 0, raw_push(e)); } }
        break;
    case HOST_EV_MOUSE_BUTTON: {
        static const uint32_t down[] = { 0x201, 0x204, 0x207, 0x20B, 0x20B }, up[] = { 0x202, 0x205, 0x208, 0x20C, 0x20C };
        static const int vk[] = { 1, 2, 4, 5, 6 };
        int btn = a < 5 ? a : 0;
        keys[vk[btn]] = b ? 0x80 : 0;
        raw_buttons = b ? raw_buttons | (1 << btn) : raw_buttons & ~(1 << btn);
        uint64_t wp = btn >= 3 ? ((uint64_t)(btn - 2) << 16) : 0;
        post(h, b ? down[btn] : up[btn], wp, (uint64_t)(uint16_t)mouse_x | ((uint64_t)(uint16_t)mouse_y << 16));
        if (raw_wanted(2)) { RawEv e = { 0 }; e.bflags = (uint16_t)(1u << (2 * btn + (b ? 0 : 1))); post(h, WM_INPUT, 0, raw_push(e)); }
        break;
    }
    case HOST_EV_WHEEL: if (raw_wanted(2)) { RawEv e = { 0 }; e.bflags = 0x400; e.bdata = (int16_t)(a * 120); post(h, WM_INPUT, 0, raw_push(e)); }
                        di_dz += a * 120; post(h, 0x20A, (uint64_t)(uint16_t)(int16_t)(a * 120) << 16, (uint64_t)(uint16_t)mouse_x | ((uint64_t)(uint16_t)mouse_y << 16)); break;
    case HOST_EV_RESIZE: {
        Wnd* w = wnd(h);
        w->w = a; w->h = b;
        post(h, WM_SIZE, 0, (uint64_t)(uint16_t)a | ((uint64_t)(uint16_t)b << 16));
        break;
    }
    case HOST_EV_FOCUS: post(h, 0x0006, a ? 1 : 0, 0); post(h, a ? 0x0007 : 0x0008, 0, 0); break;
    case HOST_EV_CLOSE: post(h, 0x0010, 0, 0); break;
    }
}

static uint64_t call_wndproc(CPU* c, Wnd* w, uint32_t msg, uint64_t wp, uint64_t lp)
{
    if (!w || !w->proc) return 0;
    uint64_t a[4] = { w->hwnd, msg, wp, lp };
    return rt_invoke(c, w->proc, 4, a);
}

void hle_CreateWindowExW(CPU*);
static void wcopy_name(uint64_t p, char* out, size_t cap)
{
    if (p < 0x10000) snprintf(out, cap, "#%llu", (unsigned long long)p);
    else wstr_to_utf8(p, out, cap);
}

/* WNDCLASS(EX): the window procedure and class name; 32-bit games use the 4-byte-pointer layout */
static void class_fields(uint64_t p, int ex, uint64_t* proc, uint64_t* name)
{
    if (RT_G32) { *proc = LD32(p + (ex ? 8 : 4)); *name = LD32(p + (ex ? 40 : 36)); }
    else { *proc = LD64(p + 8); *name = LD64(p + 64); }
}
HLE(RegisterClassW)
{
    if (nclasses == 64) { RET(0); return; }
    WClass* k = &classes[nclasses++];
    uint64_t name;
    class_fields(A1, 0, &k->proc, &name);
    wcopy_name(name, k->name, sizeof k->name);
    k->atom = 0xC000 + (uint64_t)nclasses;
    RET(k->atom);
}
HLE(RegisterClassExW)
{
    if (nclasses == 64) { RET(0); return; }
    WClass* k = &classes[nclasses++];
    uint64_t name;
    class_fields(A1, 1, &k->proc, &name);
    wcopy_name(name, k->name, sizeof k->name);
    k->atom = 0xC000 + (uint64_t)nclasses;
    RET(k->atom);
}
static void acopy_name(uint64_t p, char* out, size_t cap)
{
    if (p < 0x10000) { snprintf(out, cap, "#%llu", (unsigned long long)p); return; }
    size_t i = 0;
    for (; i + 1 < cap; i++) { out[i] = (char)LD8(p + i); if (!out[i]) return; }
    out[i] = 0;
}
static void register_class_a(CPU* c)
{
    if (nclasses == 64) { RET(0); return; }
    WClass* k = &classes[nclasses++];
    uint64_t name;
    /* the ANSI entry serves WNDCLASSA and WNDCLASSEXA alike: the Ex form starts with its size */
    class_fields(A1, LD32(A1) == (RT_G32 ? 48u : 80u), &k->proc, &name);
    acopy_name(name, k->name, sizeof k->name);
    k->atom = 0xC000 + (uint64_t)nclasses;
    RET(k->atom);
}
HLE(RegisterClassA) { register_class_a(c); }
HLE(RegisterClassExA) { register_class_a(c); }
STUB(UnregisterClassW, 1)
STUB(UnregisterClassA, 1)
/* the class name and title as wide copies, then the wide version */
HLE(CreateWindowExA)
{
    char cls[128], title[512];
    acopy_name(A2, cls, sizeof cls);
    acopy_name(A3, title, sizeof title);
    uint64_t wc = A2, wt = 0;
    if (A2 >= 0x10000) { wc = g_alloc(2 * strlen(cls) + 2); utf8_to_wstr(cls, wc, strlen(cls) + 1); }
    if (A3) { wt = g_alloc(2 * strlen(title) + 2); utf8_to_wstr(title, wt, strlen(title) + 1); }
    uint64_t oc = A2;
    R(2) = wc;
    R(8) = wt;
    hle_CreateWindowExW(c);
    if (oc >= 0x10000) g_free(wc);
    if (wt) g_free(wt);
}

HLE(CreateWindowExW)
{
    char cls[128];
    wcopy_name(A2, cls, sizeof cls);
    WClass* k = NULL;
    for (int i = 0; i < nclasses; i++)
        if (!strcmp(classes[i].name, cls) || (A2 < 0x10000 && classes[i].atom == A2)) k = &classes[i];
    if (nwins == 64) { RET(0); return; }
    Wnd* w = &wins[nwins];
    memset(w, 0, sizeof *w);
    w->hwnd = HWND_BASE + 0x10ull * (uint64_t)(nwins + 1);
    w->tid = sched_current_id();
    w->proc = k ? k->proc : 0;
    w->style = A4;
    w->exstyle = A1;
    int x = (int)(int32_t)ARG(5), y = (int)(int32_t)ARG(6), cw = (int)(int32_t)ARG(7), ch = (int)(int32_t)ARG(8);
    host_canvas_size(&w->w, &w->h);
    if (cw > 0 && cw != (int)0x80000000 && !w->w) { w->w = cw; w->h = ch; }
    w->x = x == (int)0x80000000 ? 0 : x;
    w->y = y == (int)0x80000000 ? 0 : y;
    IL("window %llx class \"%s\" style %llx ex %llx made by thread %u", (unsigned long long)w->hwnd, cls, (unsigned long long)A4, (unsigned long long)A1, w->tid);
    nwins++;
    /* CREATESTRUCTW: params, instance, menu, parent (pointer-sized), cy, cx, y, x, style, name, class, ex style */
    uint64_t cs = g_calloc(80);
    uint32_t q = GP;
    STP(cs, ARG(12));
    STP(cs + q, ARG(11));
    STP(cs + 2 * q, ARG(10));
    STP(cs + 3 * q, ARG(9));
    ST32(cs + 4 * q, (uint32_t)w->h);
    ST32(cs + 4 * q + 4, (uint32_t)w->w);
    ST32(cs + 4 * q + 8, (uint32_t)w->y);
    ST32(cs + 4 * q + 12, (uint32_t)w->x);
    ST32(cs + 4 * q + 16, (uint32_t)A4);
    STP(cs + (RT_G32 ? 36 : 56), A3);
    STP(cs + (RT_G32 ? 40 : 64), A2);
    ST32(cs + (RT_G32 ? 44 : 72), (uint32_t)A1);    uint64_t hwnd = w->hwnd;
    int idx = nwins - 1;
    call_wndproc(c, &wins[idx], 0x0081, 0, cs);
    call_wndproc(c, &wins[idx], 0x0001, 0, cs);
    call_wndproc(c, &wins[idx], WM_SIZE, 0, (uint64_t)(uint16_t)wins[idx].w | ((uint64_t)(uint16_t)wins[idx].h << 16));
    RET(hwnd);
}

HLE(DestroyWindow) { Wnd* w = wnd(A1); if (w) { call_wndproc(c, w, 0x0002, 0, 0); call_wndproc(c, w, 0x0082, 0, 0); } RET(1); }
HLE(DefWindowProcW)
{
    uint32_t msg = (uint32_t)A2;
    if (msg == 0x0010) { hle_DestroyWindow(c); RET(0); return; }
    if (msg == 0x0081) { RET(1); return; }
    RET(0);
}
HLE(CallWindowProcW) { uint64_t a[4] = { A2, A3, A4, ARG(5) }; RET(rt_invoke(c, A1, 4, a)); }

static int pump(CPU* c, uint64_t hwnd, uint32_t lo, uint32_t hi)
{
    host_poll_events();
    (void)c;
    return find_msg(hwnd, lo, hi);
}

/* MSG: hwnd, message, wParam, lParam (pointer-sized from hwnd on), time, pt */
static void write_msg(uint64_t p, Msg* m)
{
    STP(p, m->hwnd);
    ST32(p + GP, m->msg);
    STP(p + 2 * GP, m->wparam);
    STP(p + 3 * GP, m->lparam);
    ST32(p + 4 * GP, m->time);
    ST32(p + 4 * GP + 4, (uint32_t)mouse_x);
    ST32(p + 4 * GP + 8, (uint32_t)mouse_y);
}

void hle_lan_tick(CPU* c);
HLE(PeekMessageW)
{
    hle_lan_tick(c);
    if (quit_posted == 1) {
        Msg q = { main_hwnd(), 0, 0, 0x12, 0 };
        write_msg(A1, &q);
        if (ARG(5) & 1) quit_posted = 2;
        RET(1);
        return;
    }
    int i = pump(c, A2, (uint32_t)A3, (uint32_t)A4);
    if (i < 0) { RET(0); return; }
    if (IS_KEY(queue[i].msg)) IL("PeekMessage (thread %u, filter %llx) gets %x %llx%s", sched_current_id(), (unsigned long long)A2, queue[i].msg, (unsigned long long)queue[i].wparam, ARG(5) & 1 ? "" : " (left queued)");
    write_msg(A1, &queue[i]);
    if (ARG(5) & 1) take_msg(i);
    RET(1);
}
HLE(PeekMessageA) { hle_PeekMessageW(c); }
HLE(GetMessageW)
{
    uint64_t out = A1, hwnd = A2;
    uint32_t lo = (uint32_t)A3, hi = (uint32_t)A4;
    int i;
    while ((i = pump(c, hwnd, lo, hi)) < 0 && !quit_posted) {
        sched_wait_frame(c);
    }
    if (i < 0) { RET(0); return; }
    if (IS_KEY(queue[i].msg)) IL("GetMessage (thread %u) gets %x %llx", sched_current_id(), queue[i].msg, (unsigned long long)queue[i].wparam);
    write_msg(out, &queue[i]);
    take_msg(i);
    RET(1);
}
HLE(TranslateMessage) { RET(0); }
HLE(DispatchMessageW)
{
    Wnd* w = wnd_exact(LDP(A1));
    if (IS_KEY(LD32(A1 + GP))) IL("DispatchMessage %x to %llx (%s)", LD32(A1 + GP), (unsigned long long)LDP(A1), w && w->proc ? "has a window procedure" : "no window procedure");
    RET(w ? call_wndproc(c, w, (uint32_t)LD32(A1 + GP), LDP(A1 + 2 * GP), LDP(A1 + 3 * GP)) : 0);
}
HLE(DispatchMessageA) { hle_DispatchMessageW(c); }
HLE(PostMessageW) { post(A1 ? A1 : main_hwnd(), (uint32_t)A2, A3, A4); sched_notify(); RET(1); }
HLE(SendMessageW) { RET(call_wndproc(c, wnd(A1), (uint32_t)A2, A3, A4)); }
HLE(PostQuitMessage) { quit_posted = 1; RET(0); }
HLE(PostThreadMessageW) { post_to((unsigned)A1, 0, (uint32_t)A2, A3, A4); sched_notify(); RET(1); }
STUB(WaitMessage, 1)
STUB(GetQueueStatus, 0)

static void rect(uint64_t p, int l, int t, int r, int b) { ST32(p, (uint32_t)l); ST32(p + 4, (uint32_t)t); ST32(p + 8, (uint32_t)r); ST32(p + 12, (uint32_t)b); }

HLE(GetClientRect) { Wnd* w = wnd(A1); rect(A2, 0, 0, w ? w->w : screen_w, w ? w->h : screen_h); RET(1); }
HLE(GetWindowRect) { Wnd* w = wnd(A1); if (w) rect(A2, w->x, w->y, w->x + w->w, w->y + w->h); else rect(A2, 0, 0, screen_w, screen_h); RET(1); }
STUB(AdjustWindowRectEx, 1)
STUB(AdjustWindowRect, 1)
/* the canvas shows the main window's client area: screen = window origin + canvas position */
static void win_origin(uint64_t h, int* x, int* y) { Wnd* w = wnd(h ? h : main_hwnd()); *x = w ? w->x : 0; *y = w ? w->y : 0; }
HLE(ClientToScreen) { int x, y; win_origin(A1, &x, &y); if (A2) { ST32(A2, LD32(A2) + (uint32_t)x); ST32(A2 + 4, LD32(A2 + 4) + (uint32_t)y); } RET(1); }
HLE(ScreenToClient) { int x, y; win_origin(A1, &x, &y); if (A2) { ST32(A2, LD32(A2) - (uint32_t)x); ST32(A2 + 4, LD32(A2 + 4) - (uint32_t)y); } RET(1); }
HLE(SetWindowPos)
{
    Wnd* w = wnd(A1);
    if (w && !(ARG(7) & 1)) {
        int nw = (int)(int32_t)ARG(5), nh = (int)(int32_t)ARG(6);
        int cw, ch;
        host_canvas_size(&cw, &ch);
        if (nw > 0 && nh > 0 && !cw) { w->w = nw; w->h = nh; }
    }
    if (w && !(ARG(7) & 2)) { w->x = (int)(int32_t)A3; w->y = (int)(int32_t)A4; }
    RET(1);
}
HLE(MoveWindow) { RET(1); }
HLE(GetSystemMetrics)
{
    switch ((int)A1) {
    case 0: case 16: case 78: RET(screen_w); return;
    case 1: case 17: case 79: RET(screen_h); return;
    case 76: case 77: RET(0); return;
    case 80: RET(1); return;
    case 32: case 33: RET(4); return;
    case 4: RET(23); return;
    case 11: case 12: RET(32); return;
    case 43: RET(3); return;
    case 19: RET(1); return;
    default: RET(0); return;
    }
}
HLE(MonitorFromWindow) { RET(0x30001); }
HLE(MonitorFromPoint) { RET(0x30001); }
HLE(MonitorFromRect) { RET(0x30001); }
HLE(GetMonitorInfoW)
{
    uint32_t size = (uint32_t)LD32(A2);
    rect(A2 + 4, 0, 0, screen_w, screen_h);
    rect(A2 + 20, 0, 0, screen_w, screen_h);
    ST32(A2 + 36, 1);
    if (size >= 104) utf8_to_wstr("\\\\.\\DISPLAY1", A2 + 40, 32);
    RET(1);
}
HLE(EnumDisplayMonitors)
{
    uint64_t r = g_calloc(16);
    rect(r, 0, 0, screen_w, screen_h);
    uint64_t a[4] = { 0x30001, A1, r, A4 };
    rt_invoke(c, A3, 4, a);
    RET(1);
}
HLE(EnumDisplayDevicesW)
{
    uint32_t i = (uint32_t)A2;
    if (i > 0) { RET(0); return; }
    uint64_t d = A3;
    uint32_t cb = (uint32_t)LD32(d);
    memset(G2H(d + 4), 0, cb - 4);
    utf8_to_wstr(A1 ? "Web Monitor" : "\\\\.\\DISPLAY1", d + 4, 32);
    utf8_to_wstr(A1 ? "Generic Monitor" : "WebGL Display Adapter", d + 68, 128);
    ST32(d + 324, A1 ? 3 : 5);
    utf8_to_wstr("PCI\\VEN_1234&DEV_5678", d + 328, 128);
    RET(1);
}
HLE(EnumDisplayDevicesA)
{
    if ((uint32_t)A2 > 0) { RET(0); return; }
    uint64_t d = A3;
    uint32_t cb = (uint32_t)LD32(d);
    memset(G2H(d + 4), 0, cb - 4);
    snprintf((char*)G2H(d + 4), 32, "%s", A1 ? "Web Monitor" : "\\\\.\\DISPLAY1");
    snprintf((char*)G2H(d + 36), 128, "WebGL Display Adapter");
    ST32(d + 164, 5);
    RET(1);
}
static const int modes[][2] = { { 0, 0 }, { 1280, 720 }, { 1600, 900 }, { 1920, 1080 }, { 1024, 768 }, { 800, 600 } };
HLE(EnumDisplaySettingsW)
{
    int32_t idx = (int32_t)A2;
    int w = screen_w, h = screen_h;
    if (idx >= 1 && idx < 6) { w = modes[idx][0]; h = modes[idx][1]; }
    else if (idx >= 6) { RET(0); return; }
    uint64_t d = A3;
    uint16_t sz = (uint16_t)LD16(d + 68);
    memset(G2H(d), 0, sz ? sz : 220);
    utf8_to_wstr("WebDisplay", d, 32);
    ST16(d + 68, sz ? sz : 220);
    ST32(d + 72, 0x5C0000);
    ST32(d + 168, 32);
    ST32(d + 172, (uint32_t)w);
    ST32(d + 176, (uint32_t)h);
    ST32(d + 184, 60);
    RET(1);
}
HLE(EnumDisplaySettingsExW) { hle_EnumDisplaySettingsW(c); }
STUB(ChangeDisplaySettingsExW, 0)
STUB(ChangeDisplaySettingsW, 0)

HLE(ShowCursor) { cursor_count += A1 ? 1 : -1; host_show_cursor(cursor_count >= 0); RET((uint64_t)(int64_t)cursor_count); }
STUB(SetCursor, 0x50001)
STUB(LoadCursorW, 0x50001)
STUB(LoadCursorFromFileW, 0x50002)
STUB(LoadIconW, 0x50003)
STUB(LoadImageW, 0x50004)
STUB(CreateIconIndirect, 0x50005)
STUB(DestroyCursor, 1)
STUB(DestroyIcon, 1)
HLE(GetCursorPos) { int x, y; win_origin(0, &x, &y); ST32(A1, (uint32_t)(mouse_x + x)); ST32(A1 + 4, (uint32_t)(mouse_y + y)); RET(1); }
HLE(SetCursorPos) { int x, y; win_origin(0, &x, &y); mouse_x = (int)A1 - x; mouse_y = (int)A2 - y; RET(1); }
HLE(ClipCursor) { host_lock_pointer(A1 != 0); RET(1); }
HLE(GetClipCursor) { rect(A1, 0, 0, screen_w, screen_h); RET(1); }
HLE(GetKeyState) { RET((uint64_t)(int64_t)(int16_t)(keys[A1 & 255] ? 0x8000 : 0)); }
HLE(GetAsyncKeyState) { RET((uint64_t)(int64_t)(int16_t)(keys[A1 & 255] ? 0x8000 : 0)); }
HLE(GetKeyboardState) { memcpy(G2H(A1), keys, 256); RET(1); }
static const uint8_t vk_to_sc[256] = {
    [0x1B] = 0x01, ['1'] = 0x02, ['2'] = 0x03, ['3'] = 0x04, ['4'] = 0x05, ['5'] = 0x06, ['6'] = 0x07, ['7'] = 0x08, ['8'] = 0x09, ['9'] = 0x0A, ['0'] = 0x0B,
    [0x08] = 0x0E, [0x09] = 0x0F, ['Q'] = 0x10, ['W'] = 0x11, ['E'] = 0x12, ['R'] = 0x13, ['T'] = 0x14, ['Y'] = 0x15, ['U'] = 0x16, ['I'] = 0x17, ['O'] = 0x18,
    ['P'] = 0x19, [0x0D] = 0x1C, [0x11] = 0x1D, ['A'] = 0x1E, ['S'] = 0x1F, ['D'] = 0x20, ['F'] = 0x21, ['G'] = 0x22, ['H'] = 0x23, ['J'] = 0x24, ['K'] = 0x25,
    ['L'] = 0x26, [0x10] = 0x2A, ['Z'] = 0x2C, ['X'] = 0x2D, ['C'] = 0x2E, ['V'] = 0x2F, ['B'] = 0x30, ['N'] = 0x31, ['M'] = 0x32, [0x12] = 0x38, [0x20] = 0x39,
    [0x14] = 0x3A, [0x70] = 0x3B, [0x71] = 0x3C, [0x72] = 0x3D, [0x73] = 0x3E, [0x74] = 0x3F, [0x75] = 0x40, [0x76] = 0x41, [0x77] = 0x42, [0x78] = 0x43,
    [0x79] = 0x44, [0x7A] = 0x57, [0x7B] = 0x58, [0x26] = 0x48, [0x25] = 0x4B, [0x27] = 0x4D, [0x28] = 0x50, [0x24] = 0x47, [0x23] = 0x4F, [0x21] = 0x49,
    [0x22] = 0x51, [0x2D] = 0x52, [0x2E] = 0x53, [0xA0] = 0x2A, [0xA1] = 0x36, [0xA2] = 0x1D, [0xA4] = 0x38, [0xC0] = 0x29, [0xBD] = 0x0C, [0xBB] = 0x0D,
    [0xDB] = 0x1A, [0xDD] = 0x1B, [0xBA] = 0x27, [0xDE] = 0x28, [0xBC] = 0x33, [0xBE] = 0x34, [0xBF] = 0x35, [0xDC] = 0x2B,
};
HLE(MapVirtualKeyW)
{
    uint32_t code = (uint32_t)A1, type = (uint32_t)A2;
    if (type == 0 || type == 4) { RET(vk_to_sc[code & 255]); return; }
    if (type == 1 || type == 3) { for (int i = 0; i < 256; i++) if (vk_to_sc[i] == code && i) { RET(i); return; } RET(0); return; }
    if (type == 2) {
        /* the unshifted character of a key on a US layout; engines build their key names from this (UE: ` = Tilde) */
        static const uint8_t oem[256] = { [0x08] = 8, [0x09] = 9, [0x0D] = 13, [0x1B] = 27, [0x20] = ' ', [0xC0] = '`', [0xBD] = '-', [0xBB] = '=',
            [0xDB] = '[', [0xDD] = ']', [0xDC] = '\\', [0xBA] = ';', [0xDE] = '\'',[0xBC] = ',', [0xBE] = '.', [0xBF] = '/', [0x6A] = '*', [0x6B] = '+',
            [0x6D] = '-', [0x6E] = '.', [0x6F] = '/' };
        uint32_t k = code & 255;
        RET(k >= 'A' && k <= 'Z' ? k : k >= '0' && k <= '9' ? k : k >= 0x60 && k <= 0x69 ? '0' + (k - 0x60) : oem[k]);
        return;
    }
    RET(0);
}
HLE(MapVirtualKeyA) { hle_MapVirtualKeyW(c); }
STUB(GetKeyboardLayout, 0x04090409)
/* GetKeyNameText(lParam, buffer, chars): the key's name from its scan code (bits 16-23) and extended bit (24) */
static const char* key_name(uint32_t lp)
{
    uint32_t sc = (lp >> 16) & 0xFF, ext = (lp >> 24) & 1;
    static const char* base[0x59] = {
        0, "Esc", "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "-", "=", "Backspace", "Tab", "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P",
        "[", "]", "Enter", "Ctrl", "A", "S", "D", "F", "G", "H", "J", "K", "L", ";", "'", "`", "Shift", "\\", "Z", "X", "C", "V", "B", "N", "M",
        ",", ".", "/", "Right Shift", "Num *", "Alt", "Space", "Caps Lock", "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10",
        "Pause", "Scroll Lock", "Num 7", "Num 8", "Num 9", "Num -", "Num 4", "Num 5", "Num 6", "Num +", "Num 1", "Num 2", "Num 3", "Num 0",
        "Num Del", "Sys Req", 0, 0, "F11", "F12" };
    if (ext) {
        switch (sc) {
        case 0x1C: return "Num Enter"; case 0x1D: return "Right Ctrl"; case 0x35: return "Num /"; case 0x37: return "Prnt Scrn";
        case 0x38: return "Right Alt"; case 0x45: return "Num Lock"; case 0x47: return "Home"; case 0x48: return "Up"; case 0x49: return "Page Up";
        case 0x4B: return "Left"; case 0x4D: return "Right"; case 0x4F: return "End"; case 0x50: return "Down"; case 0x51: return "Page Down";
        case 0x52: return "Insert"; case 0x53: return "Delete"; case 0x5B: return "Left Windows"; case 0x5C: return "Right Windows"; case 0x5D: return "Application";
        }
    }
    return sc < 0x59 ? base[sc] : 0;
}
HLE(GetKeyNameTextW)
{
    const char* n = key_name((uint32_t)A1);
    int cap = (int)A3;
    if (!n || cap < 1) { RET(0); return; }
    int len = (int)strlen(n);
    if (len > cap - 1) len = cap - 1;
    for (int i = 0; i < len; i++) ST16(A2 + 2 * i, (uint8_t)n[i]);
    ST16(A2 + 2 * len, 0);
    RET(len);
}
HLE(GetKeyNameTextA)
{
    const char* n = key_name((uint32_t)A1);
    int cap = (int)A3;
    if (!n || cap < 1) { RET(0); return; }
    int len = (int)strlen(n);
    if (len > cap - 1) len = cap - 1;
    memcpy(G2H(A2), n, (size_t)len);
    ST8(A2 + len, 0);
    RET(len);
}
/* ToUnicode(vk, scan, key state[256], buffer, chars, flags): the US layout, with Shift and Caps Lock from the key state */
static uint32_t us_char(uint32_t vk, uint64_t ks)
{
    int shift = ks && ((LD8(ks + 0x10) | LD8(ks + 0xA0) | LD8(ks + 0xA1)) & 0x80), caps = ks && (LD8(ks + 0x14) & 1);
    int ctrl = ks && ((LD8(ks + 0x11) | LD8(ks + 0xA2)) & 0x80);
    uint32_t ch = 0;
    static const char punct[][3] = { { 0xBA, ';', ':' }, { 0xBB, '=', '+' }, { 0xBC, ',', '<' }, { 0xBD, '-', '_' }, { 0xBE, '.', '>' }, { 0xBF, '/', '?' },
                                     { 0xC0, '`', '~' }, { 0xDB, '[', '{' }, { 0xDC, 92, '|' }, { 0xDD, ']', '}' }, { 0xDE, 39, '"' } };
    static const char shifted_digits[] = ")!@#$%^&*(";
    if (vk >= 'A' && vk <= 'Z') ch = (shift ^ caps) ? vk : vk + 32;
    else if (vk >= '0' && vk <= '9') ch = shift ? (uint8_t)shifted_digits[vk - '0'] : vk;
    else if (vk >= 0x60 && vk <= 0x69) ch = '0' + (vk - 0x60);
    else if (vk == 0x6A) ch = '*'; else if (vk == 0x6B) ch = '+'; else if (vk == 0x6D) ch = '-'; else if (vk == 0x6E) ch = '.'; else if (vk == 0x6F) ch = '/';
    else if (vk == 0x20 || vk == 0x0D || vk == 0x08 || vk == 0x09 || vk == 0x1B) ch = vk;
    else for (size_t i = 0; i < sizeof punct / sizeof punct[0]; i++) if ((uint8_t)punct[i][0] == vk) ch = (uint8_t)punct[i][shift ? 2 : 1];
    if (ctrl && ch >= 'a' && ch <= 'z') ch -= 96;
    else if (ctrl && ch >= 'A' && ch <= 'Z') ch -= 64;
    return ch;
}
HLE(ToUnicode)
{
    uint64_t buf = A4;
    int cap = (int)ARG(5);
    uint32_t ch = ((uint32_t)A2 & 0x8000) ? 0 : us_char((uint32_t)A1 & 0xFF, A3);   /* nothing on key release */
    if (!ch || cap < 1 || !buf) { RET(0); return; }
    ST16(buf, (uint16_t)ch);
    if (cap > 1) ST16(buf + 2, 0);
    RET(1);
}
/* ToAscii(vk, scan, key state, WORD* out, flags) */
HLE(ToAscii)
{
    uint32_t ch = ((uint32_t)A2 & 0x8000) ? 0 : us_char((uint32_t)A1 & 0xFF, A3);
    if (!ch || !A4) { RET(0); return; }
    ST16(A4, (uint16_t)ch);
    RET(1);
}
HLE(VkKeyScanW) { RET(A1 >= 'a' && A1 <= 'z' ? A1 - 32 : A1); }

/* RAWINPUTDEVICE: usage page, usage (16-bit each), flags, target window; registrations are kept so a game that checks
   them (and registers again when missing) sees its own */
void hle_set_error(uint32_t e);
typedef struct { uint16_t page, usage; uint32_t flags; uint64_t hwnd; } RawDev;
static RawDev rawdevs[16];
static int nrawdevs;
HLE(RegisterRawInputDevices)
{
    uint32_t each = (uint32_t)A3 ? (uint32_t)A3 : 8 + GP;
    for (uint32_t i = 0; i < (uint32_t)A2; i++) {
        uint64_t d = A1 + (uint64_t)each * i;
        RawDev r = { LD16(d), LD16(d + 2), LD32(d + 4), LDP(d + 8) };
        int k = 0;
        while (k < nrawdevs && (rawdevs[k].page != r.page || rawdevs[k].usage != r.usage)) k++;
        if (r.flags & 1) { if (k < nrawdevs) rawdevs[k] = rawdevs[--nrawdevs]; IL("raw input removed: page %x usage %x", r.page, r.usage); continue; }
        if (k == nrawdevs && nrawdevs < 16) { nrawdevs++; IL("raw input registered: page %x usage %x flags %x window %llx", r.page, r.usage, r.flags, (unsigned long long)r.hwnd); }
        if (k < 16) rawdevs[k] = r;
    }
    RET(1);
}
HLE(GetRegisteredRawInputDevices)
{
    uint32_t each = (uint32_t)ARG(3) ? (uint32_t)ARG(3) : 8 + GP;
    if (!A1 || LD32(A2) < (uint32_t)nrawdevs) {
        ST32(A2, (uint32_t)nrawdevs);
        if (A1) { hle_set_error(122); RET((uint64_t)(int64_t)-1); return; }
        RET(0);
        return;
    }
    for (int i = 0; i < nrawdevs; i++) {
        uint64_t d = A1 + (uint64_t)each * i;
        ST16(d, rawdevs[i].page); ST16(d + 2, rawdevs[i].usage); ST32(d + 4, rawdevs[i].flags); STP(d + 8, rawdevs[i].hwnd);
    }
    RET((uint64_t)nrawdevs);
}
static int raw_wanted(int usage)
{
    for (int i = 0; i < nrawdevs; i++) if (rawdevs[i].page == 1 && rawdevs[i].usage == usage) return 1;
    return 0;
}
/* GetRawInputData(handle, command, data, size, header size): the record the WM_INPUT carried; RID_HEADER (0x10000005)
   only its 24-byte header */
HLE(GetRawInputData)
{
    uint64_t data = A3, size_p = A4;
    uint32_t q = (uint32_t)A1;
    const RawEv* e = &rawq[q % RAWQ];
    RawEv none = { 0 };
    if (e->seq != q) e = &none;
    uint32_t n = (uint32_t)A2 == 0x10000005u ? 24 : e->kb ? 40 : 48;
    if (!data) { ST32(size_p, n); RET(0); return; }
    if (LD32(size_p) < n) { hle_set_error(122); RET((uint64_t)(int64_t)-1); return; }
    if (n == 24) { ST32(data, e->kb ? 1 : 0); ST32(data + 4, e->kb ? 40 : 48); ST64(data + 8, e->kb ? 0x60002 : 0x60001); ST64(data + 16, 0); RET(24); return; }
    RET(raw_fill(data, e));
}
/* GetRawInputBuffer(data, size, header size): the records not read yet, each padded to 8 bytes; with no buffer the
   size one record needs */
HLE(GetRawInputBuffer)
{
    uint64_t data = A1, size_p = A2;
    uint32_t w = __atomic_load_n(&rawq_w, __ATOMIC_ACQUIRE);
    if (w - rawq_r > RAWQ) rawq_r = w - RAWQ;
    if (!data) { ST32(size_p, rawq_r != w && rawq[rawq_r % RAWQ].kb ? 40 : 48); RET(0); return; }
    uint32_t cap = LD32(size_p), used = 0, n = 0;
    while (rawq_r != w) {
        const RawEv* e = &rawq[rawq_r % RAWQ];
        uint32_t sz = e->kb ? 40 : 48;
        if (used + sz > cap) break;
        if (e->seq == rawq_r) { raw_fill(data + used, e); used += sz; n++; }
        rawq_r++;
    }
    if (!n && rawq_r != w) { ST32(size_p, 48); hle_set_error(122); RET((uint64_t)(int64_t)-1); return; }
    RET(n);
}
HLE(GetRawInputDeviceList) { if (!A1 || LD32(A2) < 2) { ST32(A2, 2); if (A1) { hle_set_error(122); RET((uint64_t)(int64_t)-1); return; } RET(0); return; } ST64(A1, 0x60001); ST32(A1 + 8, 0); ST64(A1 + 16, 0x60002); ST32(A1 + 24, 1); RET(2); }
/* GetRawInputDeviceInfo(device, command, data, size): RIDI_DEVICENAME (0x20000007, characters) and RIDI_DEVICEINFO
   (0x2000000b, RID_DEVICE_INFO bytes) for the two devices of GetRawInputDeviceList: 0x60001 mouse, 0x60002 keyboard */
static void raw_devinfo(CPU* c, int wide)
{
    int kb = A1 == 0x60002;
    uint32_t cmd = (uint32_t)A2;
    uint64_t data = A3, size_p = A4;
    if (cmd == 0x20000007u) {
        const char* name = kb ? "\\\\?\\HID#VID_0000&PID_0002#uewasm#{884b96c3-56ef-11d1-bc8c-00a0c91405dd}"
                              : "\\\\?\\HID#VID_0000&PID_0001#uewasm#{378de44c-56ef-11d1-bc8c-00a0c91405dd}";
        uint32_t n = (uint32_t)strlen(name) + 1;
        if (!data || LD32(size_p) < n) { ST32(size_p, n); if (data) { hle_set_error(122); RET((uint64_t)(int64_t)-1); return; } RET(0); return; }
        for (uint32_t i = 0; i < n; i++) { if (wide) ST16(data + 2ull * i, (uint8_t)name[i]); else ST8(data + i, (uint8_t)name[i]); }
        RET(n - 1);
        return;
    }
    if (cmd == 0x2000000bu) {
        if (!data || LD32(size_p) < 32) { ST32(size_p, 32); if (data) { hle_set_error(122); RET((uint64_t)(int64_t)-1); return; } RET(0); return; }
        memset(G2H(data), 0, 32);
        ST32(data, 32);
        ST32(data + 4, kb ? 1 : 0);
        if (kb) { ST32(data + 8, 0x51); ST32(data + 12, 0); ST32(data + 16, 1); ST32(data + 20, 12); ST32(data + 24, 3); ST32(data + 28, 101); }
        else { ST32(data + 8, 1); ST32(data + 12, 3); ST32(data + 16, 100); ST32(data + 20, 1); }
        RET(32);
        return;
    }
    if (!data) ST32(size_p, 0);
    RET(0);
}
HLE(GetRawInputDeviceInfoA) { raw_devinfo(c, 0); }
HLE(GetRawInputDeviceInfoW) { raw_devinfo(c, 1); }

HLE(GetForegroundWindow) { RET(main_hwnd()); }
HLE(GetActiveWindow) { RET(main_hwnd()); }
HLE(GetFocus) { RET(main_hwnd()); }
/* making a window the active one sends what Windows sends (engines keep their own "focused" flag from these and
   ignore the keyboard without it); the browser's focus changes later come as posted WM_ACTIVATE */
static uint64_t active_hwnd;
static void activate(CPU* c, uint64_t h)
{
    Wnd* w = wnd_exact(h);
    focus_hwnd = h;
    if (!w || h == active_hwnd) return;
    uint64_t old = active_hwnd;
    Wnd* o = wnd_exact(old);
    if (o) { call_wndproc(c, o, 0x0006, 0, h); call_wndproc(c, o, 0x0008, h, 0); }
    else call_wndproc(c, w, 0x001C, 1, 0);
    active_hwnd = h;
    IL("window %llx activated", (unsigned long long)h);
    call_wndproc(c, w, 0x0086, 1, 0);
    call_wndproc(c, w, 0x0006, 1, old);
    call_wndproc(c, w, 0x0007, old, 0);
}
HLE(SetFocus) { uint64_t old = main_hwnd(); if (A1) activate(c, A1); RET(old); }
HLE(SetActiveWindow) { uint64_t old = main_hwnd(); if (A1) activate(c, A1); RET(old); }
HLE(SetForegroundWindow) { if (A1) activate(c, A1); RET(1); }
HLE(GetDesktopWindow) { RET(0x10010); }
HLE(GetTopWindow) { RET(main_hwnd()); }
HLE(WindowFromPoint) { RET(main_hwnd()); }
HLE(GetCapture) { RET(0); }
HLE(SetCapture) { RET(0); }
STUB(ReleaseCapture, 1)
HLE(IsWindow) { RET(A1 >= HWND_BASE && A1 < HWND_BASE + 0x10ull * 65); }
STUB(IsWindowVisible, 1)
STUB(IsWindowEnabled, 1)
STUB(EnableWindow, 0)
STUB(IsIconic, 0)
STUB(IsZoomed, 0)
HLE(ShowWindow) { IL("ShowWindow %llx %d", (unsigned long long)A1, (int)A2); Wnd* w = wnd(A1); if (w) w->visible = A2 != 0; if (A2 && A2 != 7 && A2 != 8 && A2 != 4 && A2 != 6) activate(c, A1); RET(1); }
STUB(UpdateWindow, 1)
STUB(SetWindowTextW, 1)
STUB(SetWindowTextA, 1)
HLE(GetWindowTextW) { if (A3) ST16(A2, 0); RET(0); }
HLE(GetWindowLongW)
{
    Wnd* w = wnd(A1);
    int32_t idx = (int32_t)A2;
    RET(!w ? 0 : idx == -16 ? w->style : idx == -20 ? w->exstyle : idx == -21 ? w->userdata : idx == -4 ? w->proc : 0);
}
HLE(SetWindowLongW)
{
    Wnd* w = wnd(A1);
    int32_t idx = (int32_t)A2;
    uint64_t old = 0;
    if (w) {
        if (idx == -16) { old = w->style; w->style = A3; }
        else if (idx == -20) { old = w->exstyle; w->exstyle = A3; }
        else if (idx == -21) { old = w->userdata; w->userdata = A3; }
        else if (idx == -4) { old = w->proc; w->proc = A3; }
    }
    RET(old);
}
HLE(GetWindowLongPtrW) { hle_GetWindowLongW(c); }
HLE(SetWindowLongPtrW) { hle_SetWindowLongW(c); }
HLE(GetDC) { RET(0x70001); }
STUB(ReleaseDC, 1)
HLE(BeginPaint) { memset(G2H(A2), 0, 72); ST64(A2, 0x70001); RET(0x70001); }
STUB(EndPaint, 1)
STUB(InvalidateRect, 1)
STUB(ValidateRect, 1)
HLE(GetWindowThreadProcessId) { if (A2) ST32(A2, 0x1000); RET(0x1004); }
STUB(SetWindowRgn, 1)
STUB(SetParent, 0)
STUB(GetParent, 0)
STUB(IsChild, 0)
STUB(EnumWindows, 1)
STUB(GetSystemMenu, 0)
STUB(EnableMenuItem, 0)
STUB(DrawStateW, 1)
STUB(SetLayeredWindowAttributes, 1)
HLE(GetWindowInfo)
{
    Wnd* w = wnd(A1);
    memset(G2H(A2 + 4), 0, 56);
    rect(A2 + 4, 0, 0, w ? w->w : screen_w, w ? w->h : screen_h);
    rect(A2 + 20, 0, 0, w ? w->w : screen_w, w ? w->h : screen_h);
    ST32(A2 + 36, w ? (uint32_t)w->style : 0);
    RET(1);
}
HLE(GetWindowPlacement) { Wnd* w = wnd(A1); memset(G2H(A2 + 4), 0, 40); ST32(A2 + 8, 1); rect(A2 + 28, 0, 0, w ? w->w : screen_w, w ? w->h : screen_h); RET(1); }
STUB(SetWindowPlacement, 1)
STUB(RegisterHotKey, 1)
STUB(UnregisterHotKey, 1)
STUB(DisableProcessWindowsGhosting, 0)
STUB(GetProcessWindowStation, 0x80001)
STUB(SendInput, 0)
STUB(GetTouchInputInfo, 0)
STUB(CloseTouchInputHandle, 1)
STUB(RegisterTouchWindow, 1)
STUB(OpenClipboard, 0)
STUB(CloseClipboard, 1)
STUB(EmptyClipboard, 1)
STUB(GetClipboardData, 0)
STUB(SetClipboardData, 0)
STUB(IsClipboardFormatAvailable, 0)
HLE(SetTimer) { RET(A2 ? A2 : 1); }
STUB(KillTimer, 1)
HLE(MessageBoxW) { char t[1024], m[2048]; wstr_to_utf8(A3, t, sizeof t); wstr_to_utf8(A2, m, sizeof m); host_log("[messagebox] %s: %s", t, m); { void rt_ring_dump(void); rt_ring_dump(); } RET(1); }
HLE(MessageBoxA) { host_log("[messagebox] %s: %s", A3 ? GSTR(A3) : "", A2 ? GSTR(A2) : ""); { void rt_ring_dump(void); rt_ring_dump(); } RET(1); }
STUB(DialogBoxParamW, 1)
STUB(EndDialog, 1)
STUB(GetDlgItem, 0)
STUB(SetDlgItemTextW, 1)
HLE(SystemParametersInfoW)
{
    uint32_t action = (uint32_t)A1;
    if (action == 0x30 && A3) { rect(A3, 0, 0, screen_w, screen_h); RET(1); return; }
    if (A3 && action == 0x68) { ST32(A3, 3); RET(1); return; }
    RET(0);
}
STUB(SetProcessDPIAware, 1)
STUB(SetProcessDpiAwareness, 0)
STUB(SetProcessDpiAwarenessContext, 1)
STUB(GetDpiForWindow, 96)
STUB(IsProcessDPIAware, 1)
STUB(GetDoubleClickTime, 500)
STUB(MessageBeep, 1)
STUB(FlashWindowEx, 1)
STUB(TrackMouseEvent, 1)
STUB(BringWindowToTop, 1)
STUB(RedrawWindow, 1)

void user32_post(uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp) { post(hwnd ? hwnd : main_hwnd(), msg, wp, lp); }
