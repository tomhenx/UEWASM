/* Winsock inside the page: TCP and UDP between sockets of this process over 127.0.0.1 (libraries such as libcurl
   make a loopback socket pair to wake themselves). Other addresses are offline, unless the page carries them: an
   offline stand-in for a service (Module.uewNet backends), or real connections through a WISP server (uew_wisp.js),
   which takes every other host name and address, TCP and UDP. */
#include "host.h"
#include "sched.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { NSOCK = 256, SOCK_BASE = 0x5000, BUFSZ = 1 << 16, QMAX = 16, DQ = 128 };
enum { E_WOULDBLOCK = 10035, E_NOTSOCK = 10038, E_INVAL = 10022, E_NOTCONN = 10057, E_REFUSED = 10061, E_UNREACH = 10051,
       E_AFNOSUPPORT = 10047, E_ADDRINUSE = 10048, E_ISCONN = 10056 };

typedef struct Sock {
    int used, type, family, nonblock, listening, connected, shut_rd, shut_wr, peer_closed;
    uint16_t port;                  /* bound port, host order */
    int peer;                       /* connected stream: the other socket */
    int queue[QMAX], nq;            /* listening: accepted-to-be sockets */
    uint8_t* buf; uint32_t head, len;
    struct { uint16_t from; uint8_t ip[4]; uint32_t n; uint8_t* p; } dgram[DQ]; int nd;   /* ip 0: 127.0.0.1 */
    int bridge;                     /* a connection the page serves (Module.uewNet): its id there */
    uint8_t peer_ip[4];             /* bridged: the address it went to, as the game named it */
    uint16_t peer_port;
    struct { uint8_t ip[4]; uint16_t port; int id; } ub[8]; int nub;   /* bridged UDP: one stream per destination */
    uint64_t iocp, iokey;           /* the completion port it is attached to (?lan=1 only) */
    struct { uint64_t bufs, from, fromlen, flags, ov; uint32_t nbufs; } prq[8]; int npr;   /* overlapped WSARecvFrom waiting */
} Sock;

/* how often a blocked socket call looks again: every millisecond kept some thread always due, so the page never went
   quiet long enough to paint (seconds a frame while an online SDK's network threads waited) */
#define NET_POLL_MS 4

/* The page may serve some host names itself (an offline stand-in for a game's online services): Module.uewNet.claim(name)
   takes a name, getaddrinfo gives it an address 127.1.x.y, and connections there exchange bytes with
   Module.uewNet.open(name, port) -> { send(Uint8Array), close() } which answers through Module.uewNetPush */
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
int net_claim(const char* name);
int net_open(int route, int port, int udp);
int net_recv1(int id, uint8_t* p, int cap);
int net_claim_ip(const char* ip);
void net_send(int id, const uint8_t* p, int n);
int net_avail(int id);
int net_recv(int id, uint8_t* p, int cap);
void net_close(int id);
#else
static int net_claim(const char* name) { (void)name; return 0; }
static int net_open(int route, int port, int udp) { (void)route; (void)port; (void)udp; return 0; }
static int net_recv1(int id, uint8_t* p, int cap) { (void)id; (void)p; (void)cap; return -1; }
static int net_claim_ip(const char* ip) { (void)ip; return 0; }
static void net_send(int id, const uint8_t* p, int n) { (void)id; (void)p; (void)n; }
static int net_avail(int id) { (void)id; return -1; }
static int net_recv(int id, uint8_t* p, int cap) { (void)id; (void)p; (void)cap; return -1; }
static void net_close(int id) { (void)id; }
#endif

void hle_set_error(uint32_t e);
static Sock socks[NSOCK];
static struct { int ev; uint32_t mask, seen; } sel[NSOCK];   /* WSAEventSelect: event + 1, mask, events already reported */
static uint32_t wsa_err;
static uint16_t next_port = 49152;

static int net_dbg = -1;
#define NL(...) do { if (net_dbg < 0) net_dbg = host_query_flag("netdebug"); if (net_dbg) host_log("[net] " __VA_ARGS__); } while (0)
static void err(uint32_t e) { wsa_err = e; NL("error %u", e); }
static Sock* get(uint64_t s) { uint64_t i = s - SOCK_BASE; return s >= SOCK_BASE && i < NSOCK && socks[i].used ? &socks[i] : NULL; }
static int idx(Sock* k) { return (int)(k - socks); }

HLE(WSAStartup)
{
    /* WSADATA differs by bitness: 64-bit puts iMaxSockets, iMaxUdpDg and lpVendorInfo before the strings (408 bytes),
       32-bit after them (400 bytes); writing the 64-bit form overran 32-bit callers' stack buffers */
    if (A2 && RT_G32) {
        memset(G2H(A2), 0, 400);
        ST16(A2, (uint16_t)A1); ST16(A2 + 2, 0x0202);
        memcpy(G2H(A2 + 4), "WinSock 2.0", 12); memcpy(G2H(A2 + 261), "Running", 8);
        ST16(A2 + 390, 32767);
    } else if (A2) { memset(G2H(A2), 0, 408); ST16(A2, (uint16_t)A1); ST16(A2 + 2, 0x0202); ST16(A2 + 4, 32767); memcpy(G2H(A2 + 16), "WinSock 2.0", 12); memcpy(G2H(A2 + 273), "Running", 8); }
    RET(0);
}
STUB(WSACleanup, 0)
HLE(WSAGetLastError) { RET(wsa_err); }
HLE(WSASetLastError) { wsa_err = (uint32_t)A1; RET(0); }

static uint64_t new_sock(uint32_t af, uint32_t type)
{
    if (af != 2 && af != 23) { err(E_AFNOSUPPORT); return (uint64_t)-1; }
    for (int i = 0; i < NSOCK; i++)
        if (!socks[i].used) {
            memset(&socks[i], 0, sizeof socks[i]);
            socks[i].used = 1; socks[i].type = (int)type; socks[i].family = (int)af; socks[i].peer = -1;
            return SOCK_BASE + (uint64_t)i;
        }
    err(10024);
    return (uint64_t)-1;
}
HLE(socket) { NL("socket %llx %llx %llx", (unsigned long long)A1, (unsigned long long)A2, (unsigned long long)A3); RET(new_sock((uint32_t)A1, (uint32_t)A2)); }
HLE(WSASocketW) { NL("WSASocketW %llx %llx %llx", (unsigned long long)A1, (unsigned long long)A2, (unsigned long long)A3); RET(new_sock((uint32_t)A1, (uint32_t)A2)); }
HLE(WSASocketA) { RET(new_sock((uint32_t)A1, (uint32_t)A2)); }

static void lan_cancel(Sock* k);
static void lan_server(Sock* k, int up);
static void free_buf(Sock* k)
{
    free(k->buf); k->buf = NULL; k->len = k->head = 0;
    for (int i = 0; i < k->nd; i++) free(k->dgram[i].p);
    k->nd = 0;
}
HLE(closesocket)
{
    NL("closesocket %llx %llx %llx %llx", (unsigned long long)A1, (unsigned long long)A2, (unsigned long long)A3, (unsigned long long)A4);
    Sock* k = get(A1);
    if (!k) { err(E_NOTSOCK); RET((uint64_t)-1); return; }
    if (k->bridge) net_close(k->bridge);
    for (int i = 0; i < k->nub; i++) net_close(k->ub[i].id);
    if (k->peer >= 0 && socks[k->peer].used) { socks[k->peer].peer_closed = 1; socks[k->peer].peer = -1; }
    for (int i = 0; i < k->nq; i++) { Sock* q = &socks[k->queue[i]]; free_buf(q); q->used = 0; }
    free_buf(k);
    lan_server(k, 0);
    lan_cancel(k);
    sel[idx(k)].ev = 0;
    k->used = 0;
    RET(0);
}

/* sockaddr: family at +0; IPv4 port at +2 (network order), address at +4; IPv6 port at +2, address at +8 */
static int is_loopback(uint64_t sa)
{
    uint16_t fam = (uint16_t)LD16(sa);
    if (fam == 2) { uint8_t a = (uint8_t)LD8(sa + 4); uint32_t v = (uint32_t)LD32(sa + 4); return a == 127 || v == 0; }
    if (fam == 23) { for (int i = 0; i < 15; i++) if (LD8(sa + 8 + i)) return 0; return LD8(sa + 23) <= 1; }
    return 0;
}
static uint16_t sa_port(uint64_t sa) { uint16_t p = (uint16_t)LD16(sa + 2); return (uint16_t)((p >> 8) | (p << 8)); }
static int port_taken(uint16_t p) { for (int i = 0; i < NSOCK; i++) if (socks[i].used && socks[i].port == p) return 1; return 0; }
static uint16_t free_port(void) { while (port_taken(next_port) || next_port < 49152) next_port = (uint16_t)(next_port + 1 ? next_port + 1 : 49152); return next_port++; }

static void put_addr(Sock* k, uint64_t sa, uint64_t lenp, uint16_t port)
{
    if (!sa) return;
    uint32_t cap = lenp ? (uint32_t)LD32(lenp) : 16, n = k->family == 23 ? 28 : 16;
    uint8_t tmp[28] = { 0 };
    tmp[0] = (uint8_t)k->family; tmp[2] = (uint8_t)(port >> 8); tmp[3] = (uint8_t)port;
    if (k->family == 23) tmp[23] = 1; else { tmp[4] = 127; tmp[7] = 1; }
    memcpy(G2H(sa), tmp, cap < n ? cap : n);
    if (lenp) ST32(lenp, n);
}

/* a page route for an IPv4 sockaddr: 127.1.x.y names a host the page claimed; other non-loopback addresses go to the
   page when it carries real connections (WISP); 0 when nothing takes it */
static int route_of(uint64_t sa)
{
    if (LD16(sa) != 2) return 0;
    uint8_t a = (uint8_t)LD8(sa + 4), b = (uint8_t)LD8(sa + 5);
    if (a == 127 && b == 1) return (int)(LD8(sa + 6) << 8 | LD8(sa + 7));
    if (is_loopback(sa)) return 0;
    char ip[20];
    snprintf(ip, sizeof ip, "%u.%u.%u.%u", a, b, (unsigned)LD8(sa + 6), (unsigned)LD8(sa + 7));
    return net_claim_ip(ip);
}
static void put_ip(Sock* k, uint64_t sa, uint64_t lenp, const uint8_t ip[4], uint16_t port)
{
    if (!sa) return;
    uint32_t cap = lenp ? (uint32_t)LD32(lenp) : 16;
    uint8_t tmp[16] = { 2, 0, (uint8_t)(port >> 8), (uint8_t)port, ip[0], ip[1], ip[2], ip[3] };
    (void)k;
    memcpy(G2H(sa), tmp, cap < 16 ? cap : 16);
    if (lenp) ST32(lenp, 16);
}
/* the bridged UDP stream to a destination, opened on first use */
static int udp_stream(Sock* k, uint64_t to)
{
    uint8_t ip[4] = { (uint8_t)LD8(to + 4), (uint8_t)LD8(to + 5), (uint8_t)LD8(to + 6), (uint8_t)LD8(to + 7) };
    uint16_t port = sa_port(to);
    for (int i = 0; i < k->nub; i++) if (!memcmp(k->ub[i].ip, ip, 4) && k->ub[i].port == port) return k->ub[i].id;
    if (k->nub == 8) return 0;
    int route = route_of(to);
    int id = route ? net_open(route, port, 1) : 0;
    if (!id) return 0;
    memcpy(k->ub[k->nub].ip, ip, 4);
    k->ub[k->nub].port = port;
    k->ub[k->nub++].id = id;
    return id;
}

HLE(bind)
{
    NL("bind %llx %llx %llx %llx", (unsigned long long)A1, (unsigned long long)A2, (unsigned long long)A3, (unsigned long long)A4);
    Sock* k = get(A1);
    if (!k) { err(E_NOTSOCK); RET((uint64_t)-1); return; }
    uint16_t p = A2 ? sa_port(A2) : 0;
    NL("bind port %u type %d", (unsigned)p, k->type);
    if (p && port_taken(p)) { err(E_ADDRINUSE); RET((uint64_t)-1); return; }
    k->port = p ? p : free_port();
    lan_server(k, 1);
    RET(0);
}
HLE(getsockname)
{
    NL("getsockname %llx %llx %llx %llx", (unsigned long long)A1, (unsigned long long)A2, (unsigned long long)A3, (unsigned long long)A4);
    Sock* k = get(A1);
    if (!k) { err(E_NOTSOCK); RET((uint64_t)-1); return; }
    if (!k->port) k->port = free_port();
    put_addr(k, A2, A3, k->port);
    RET(0);
}
HLE(getpeername)
{
    Sock* k = get(A1);
    if (k && k->bridge) { put_ip(k, A2, A3, k->peer_ip, k->peer_port); RET(0); return; }
    if (!k || k->peer < 0) { err(k ? E_NOTCONN : E_NOTSOCK); RET((uint64_t)-1); return; }
    put_addr(k, A2, A3, socks[k->peer].port);
    RET(0);
}
HLE(listen)
{
    NL("listen %llx %llx %llx %llx", (unsigned long long)A1, (unsigned long long)A2, (unsigned long long)A3, (unsigned long long)A4);
    Sock* k = get(A1);
    if (!k) { err(E_NOTSOCK); RET((uint64_t)-1); return; }
    if (!k->port) k->port = free_port();
    k->listening = 1;
    RET(0);
}

static int find_listener(uint16_t port, int type)
{
    for (int i = 0; i < NSOCK; i++) if (socks[i].used && socks[i].port == port && socks[i].type == type && (type == 2 || socks[i].listening)) return i;
    return -1;
}

/* ---- a virtual LAN over the play.tomko.dk relay (page switch ?lan=1) ----
   Every page is a node of a relay room (web/relay.mjs); its address is 10.77.<node >> 8>.<node & 255>. UDP to a
   10.77 address becomes a relay frame (type 0x01, body: u16 source port, u16 destination port, the datagram) and
   frames from the room land on the socket bound to their destination port. The frames move through two byte rings
   in this memory, which a Worker of the page (games/<id>/web/net.js) pumps to and from the relay WebSocket, so no
   call here waits for the page thread. Control words (u32): out ptr lo, out size, out write, out read, in ptr lo,
   in size, in write, in read, host node, own node, join request, out ptr hi, in ptr hi, magic, server up (the game
   has a UDP socket on the server port, ?lanport= or 5999: a host in a match). Ring entries:
   u32 length + the frame (u8 type, u8 flags, u16 seq, u32 to, u32 from, body). The worker fills host node and own
   node (it asks the room who hosts); the page sets join to 1 to make a guest connect (hle_lan_tick).
   join: 0 idle; 1 the page asks; runtime: 2 in the host's game (the game's client started), 3 failed (no game, wrong
   build, or 5 rejoins came to nothing: the next match asks again), 4 waiting for a lobby or a beast joined on this PC
   (asked again each second), 5 the game's client was lost or refused or is still winding down: joining again (every
   3 s), 6 the runtime is making the call right now (the page's 0 meanwhile wins over the result). */
enum { LAN_RING = 1 << 20, LAN_MAGIC = 0x4E414C55 };
typedef struct LanCtrl {
    uint32_t out_lo, out_size, out_w, out_r, in_lo, in_size, in_w, in_r;
    uint32_t host_node, node, join, out_hi, in_hi, magic, server;
} LanCtrl;
static LanCtrl* lan;
/* ?netdebug=1 traffic counters, printed every 2 s by hle_lan_tick */
static struct { uint32_t out, outb, outmax, outdrop, in, inb, inmax, nolisten, qdrop, done; } lst;
static int lan_state = -1;
#ifdef __EMSCRIPTEN__
void uew_lan_slot(void* ctrl);
#else
static void uew_lan_slot(void* ctrl) { (void)ctrl; }
#endif
static int lan_on(void)
{
    if (lan_state >= 0) return lan_state;
    lan_state = host_query_flag("lan");
    if (lan_state) {
        lan = calloc(1, sizeof *lan);
        uint8_t* o = calloc(1, LAN_RING);
        uint8_t* i = calloc(1, LAN_RING);
        uint64_t op = (uint64_t)(uintptr_t)o, ip = (uint64_t)(uintptr_t)i;
        lan->out_lo = (uint32_t)op; lan->out_hi = (uint32_t)(op >> 32); lan->out_size = LAN_RING;
        lan->in_lo = (uint32_t)ip; lan->in_hi = (uint32_t)(ip >> 32); lan->in_size = LAN_RING;
        __atomic_store_n(&lan->magic, LAN_MAGIC, __ATOMIC_RELEASE);
        uew_lan_slot(lan);
        host_log("[lan] virtual LAN on (10.77.x.y over the relay)");
    }
    return lan_state;
}
static uint8_t* lan_ring(uint32_t lo, uint32_t hi) { return (uint8_t*)(uintptr_t)((uint64_t)hi << 32 | lo); }
/* 10.77.x.y (a node), 255.255.255.255 or 10.77.255.255 (everyone); 0 when it is not a LAN address or the LAN is off */
static int lan_dest(uint64_t sa, uint32_t* node)
{
    if (LD16(sa) != 2 || !lan_on()) return 0;
    uint8_t a = (uint8_t)LD8(sa + 4), b = (uint8_t)LD8(sa + 5), x = (uint8_t)LD8(sa + 6), y = (uint8_t)LD8(sa + 7);
    if ((a == 255 && b == 255 && x == 255 && y == 255) || (a == 10 && b == 77 && x == 255 && y == 255)) { *node = 0xFFFFFFFF; return 1; }
    if (a != 10 || b != 77) return 0;
    *node = (uint32_t)x << 8 | y;
    return 1;
}
static void lan_udp(uint32_t to, uint16_t sport, uint16_t dport, const uint8_t* p, uint32_t n)
{
    uint8_t* ring = lan_ring(lan->out_lo, lan->out_hi);
    uint32_t size = lan->out_size, w = lan->out_w, r = __atomic_load_n(&lan->out_r, __ATOMIC_ACQUIRE);
    uint32_t len = 12 + 4 + n;
    if (n > 65507 || size - (w - r) < len + 4) { lst.outdrop++; NL("lan out ring full, datagram dropped"); return; }
    uint8_t hdr[16] = { 0x01, 0, 0, 0 };
    uint32_t from = lan->node;
    memcpy(hdr + 4, &to, 4); memcpy(hdr + 8, &from, 4);
    hdr[12] = (uint8_t)sport; hdr[13] = (uint8_t)(sport >> 8); hdr[14] = (uint8_t)dport; hdr[15] = (uint8_t)(dport >> 8);
    uint8_t lb[4]; memcpy(lb, &len, 4);
    for (uint32_t i = 0; i < 4; i++) ring[(w + i) % size] = lb[i];
    for (uint32_t i = 0; i < 16; i++) ring[(w + 4 + i) % size] = hdr[i];
    uint32_t at = (w + 20) % size, first = n < size - at ? n : size - at;
    memcpy(ring + at, p, first);
    if (first < n) memcpy(ring, p + first, n - first);
    __atomic_store_n(&lan->out_w, w + 4 + len, __ATOMIC_RELEASE);
    lst.out++; lst.outb += n; if (n > lst.outmax) lst.outmax = n;
}
static void lan_deliver(Sock* r, uint32_t node, uint16_t sport, const uint8_t* p, uint32_t n)
{
    if (r->nd >= DQ) { lst.qdrop++; return; }   /* nobody reads: lost, as UDP is */
    r->dgram[r->nd].p = malloc(n ? n : 1);
    memcpy(r->dgram[r->nd].p, p, n);
    r->dgram[r->nd].n = n;
    r->dgram[r->nd].from = sport;
    r->dgram[r->nd].ip[0] = 10; r->dgram[r->nd].ip[1] = 77;
    r->dgram[r->nd].ip[2] = (uint8_t)(node >> 8); r->dgram[r->nd].ip[3] = (uint8_t)node;
    r->nd++;
}
/* the relay's frames for us: datagrams onto their sockets */
static void lan_drain(void)
{
    if (!lan) return;
    static uint8_t* f;
    if (!f) f = malloc(65536 + 64);
    uint8_t* ring = lan_ring(lan->in_lo, lan->in_hi);
    uint32_t size = lan->in_size, r = lan->in_r, w = __atomic_load_n(&lan->in_w, __ATOMIC_ACQUIRE);
    while (r != w) {
        uint8_t lb[4];
        for (uint32_t i = 0; i < 4; i++) lb[i] = ring[(r + i) % size];
        uint32_t n; memcpy(&n, lb, 4);
        if (n > w - r - 4 || n > size) { r = w; break; }   /* not a length: skip to the end */
        uint32_t keep = n < 65536 + 64 ? n : 65536 + 64, at = (r + 4) % size, first = keep < size - at ? keep : size - at;
        memcpy(f, ring + at, first);
        if (first < keep) memcpy(f + first, ring, keep - first);
        r += 4 + n;
        if (keep < 16 || f[0] != 0x01) continue;
        uint32_t from; memcpy(&from, f + 8, 4);
        uint16_t sport = (uint16_t)(f[12] | f[13] << 8), dport = (uint16_t)(f[14] | f[15] << 8);
        int d = find_listener(dport, 2);
        lst.in++; lst.inb += keep - 16; if (keep - 16 > lst.inmax) lst.inmax = keep - 16;
        if (d >= 0) lan_deliver(&socks[d], from, sport, f + 16, keep - 16); else { lst.nolisten++; NL("lan datagram for port %u: no socket", dport); }
    }
    __atomic_store_n(&lan->in_r, r, __ATOMIC_RELEASE);
}
/* one waiting datagram of a UDP socket, from any source (LAN, loopback, page streams); 0 when there is none */
static int udp_take(Sock* k, uint8_t* p, uint32_t cap, uint8_t ip[4], uint16_t* port, uint32_t* got)
{
    for (int i = 0; i < k->nub; i++)
        if (net_avail(k->ub[i].id) > 0) {
            int n = net_recv1(k->ub[i].id, p, (int)cap);
            memcpy(ip, k->ub[i].ip, 4); *port = k->ub[i].port; *got = n < 0 ? 0 : (uint32_t)n;
            return 1;
        }
    if (!k->nd) return 0;
    uint32_t n = k->dgram[0].n < cap ? k->dgram[0].n : cap;
    memcpy(p, k->dgram[0].p, n);
    if (k->dgram[0].ip[0]) memcpy(ip, k->dgram[0].ip, 4); else { ip[0] = 127; ip[1] = 0; ip[2] = 0; ip[3] = 1; }
    *port = k->dgram[0].from; *got = n;
    free(k->dgram[0].p);
    memmove(k->dgram, k->dgram + 1, sizeof k->dgram[0] * (size_t)--k->nd);
    return 1;
}
void hle_port_post(uint64_t port, uint32_t bytes, uint64_t key, uint64_t ov);
void hle_event_signal(uint64_t h);
static void ov_finish(Sock* k, uint64_t ov, uint32_t status, uint32_t n)
{
    ST64(ov, status);
    ST64(ov + 8, n);
    if (k->iocp && !(LD64(ov + 24) & 1)) hle_port_post(k->iocp, n, k->iokey, ov);
    else if (LD64(ov + 24) & ~1ull) hle_event_signal(LD64(ov + 24) & ~1ull);
}
/* finishes the overlapped receives that have a datagram now (called while a thread waits on a completion port) */
void hle_net_pump(void)
{
    if (!lan) return;
    lan_drain();
    static uint8_t* tmp;
    if (!tmp) tmp = malloc(65536);
    for (int s = 0; s < NSOCK; s++) {
        Sock* k = &socks[s];
        while (k->used && k->npr) {
            uint8_t ip[4]; uint16_t port; uint32_t n;
            if (!udp_take(k, tmp, 65536, ip, &port, &n)) break;
            uint64_t bufs = k->prq[0].bufs, ov = k->prq[0].ov;
            uint32_t done = 0;
            for (uint32_t b = 0; b < k->prq[0].nbufs && done < n; b++) {
                uint32_t len = (uint32_t)LD32(bufs + 16ull * b), take = n - done < len ? n - done : len;
                memcpy(G2H(LD64(bufs + 16ull * b + 8)), tmp + done, take);
                done += take;
            }
            put_ip(k, k->prq[0].from, k->prq[0].fromlen, ip, port);
            if (k->prq[0].flags) ST32(k->prq[0].flags, 0);
            memmove(k->prq, k->prq + 1, sizeof k->prq[0] * (size_t)--k->npr);
            ov_finish(k, ov, 0, done);
            lst.done++;
        }
    }
}
static void lan_server(Sock* k, int up)
{
    if (!lan || k->type != 2) return;
    int port = host_query_int("lanport");
    if (k->port != (port > 0 ? port : 5999)) return;
    __atomic_store_n(&lan->server, (uint32_t)up, __ATOMIC_RELEASE);
    host_log("[lan] game server %s", up ? "up" : "down");
}
static void lan_cancel(Sock* k)
{
    while (k->npr) { uint64_t ov = k->prq[--k->npr].ov; ov_finish(k, ov, 0xC0000120u, 0); }   /* STATUS_CANCELLED */
    k->iocp = 0;
}
/* CreateIoCompletionPort on a socket: 1 when it is one */
int hle_net_set_port(uint64_t s, uint64_t port, uint64_t key)
{
    Sock* k = get(s);
    if (!k) return 0;
    if (lan_on()) { k->iocp = port; k->iokey = key; }
    return 1;
}
/* WSARecvFrom: overlapped receives wait in the socket and finish from hle_net_pump; without ?lan=1 it stays
   unsupported as before */
HLE(WSARecvFrom)
{
    Sock* k = get(A1);
    if (!k) { err(E_NOTSOCK); RET((uint64_t)-1); return; }
    if (!lan_on() || k->type != 2) { err(10045); RET((uint64_t)-1); return; }
    uint64_t ov = ARG(8);
    if (!k->port) k->port = free_port();
    if (ov) {
        if (k->npr == 8) { err(10055); RET((uint64_t)-1); return; }
        k->prq[k->npr].bufs = A2; k->prq[k->npr].nbufs = (uint32_t)A3; k->prq[k->npr].flags = ARG(5);
        k->prq[k->npr].from = ARG(6); k->prq[k->npr].fromlen = ARG(7); k->prq[k->npr].ov = ov;
        k->npr++;
        ST64(ov, 0x103);   /* STATUS_PENDING */
        hle_net_pump();
        err(997);
        hle_set_error(997);
        RET((uint64_t)-1);
        return;
    }
    static uint8_t* tmp;
    if (!tmp) tmp = malloc(65536);
    for (;;) {
        lan_drain();
        uint8_t ip[4]; uint16_t port; uint32_t n;
        if (udp_take(k, tmp, 65536, ip, &port, &n)) {
            uint32_t done = 0;
            for (uint32_t b = 0; b < (uint32_t)A3 && done < n; b++) {
                uint32_t len = (uint32_t)LD32(A2 + 16ull * b), take = n - done < len ? n - done : len;
                memcpy(G2H(LD64(A2 + 16ull * b + 8)), tmp + done, take);
                done += take;
            }
            put_ip(k, ARG(6), ARG(7), ip, port);
            if (A4) ST32(A4, done);
            if (ARG(5)) ST32(ARG(5), 0);
            RET(0);
            return;
        }
        if (k->nonblock) { err(E_WOULDBLOCK); RET((uint64_t)-1); return; }
        sched_sleep(c, NET_POLL_MS);
        k = get(A1);
        if (!k) { err(E_NOTSOCK); RET((uint64_t)-1); return; }
    }
}
/* WSAIoctl: the UDP reset switches are accepted (no ICMP here); the rest stays unsupported */
HLE(WSAIoctl)
{
    uint32_t code = (uint32_t)A2;
    NL("WSAIoctl %llx %x", (unsigned long long)A1, code);
    if (!get(A1)) { err(E_NOTSOCK); RET((uint64_t)-1); return; }
    if (lan_on() && (code == 0x9800000Cu || code == 0x9800000Fu)) { if (ARG(7)) ST32(ARG(7), 0); RET(0); return; }
    err(10045);
    RET((uint64_t)-1);
}

/* the guest of an online game: once the page asked to join and the relay told us the host node, the game is told to
   connect there. Gang Beasts (Unity 2021.3 IL2CPP, the Steam build) only: CoreNet.NetworkManager.LaunchClient(ip,
   port) on the UNet manager of GB.Core.Global, the call its Direct Connect screen makes (that screen has no IP field
   in the shipped menu). Runs on the game main thread from PeekMessage. */
static uint32_t gb_rva(uint64_t va) { return (uint32_t)(va - 0x180000000ull); }
/* a NUL-terminated guest string equals want */
static int gb_str_is(uint64_t p, const char* want)
{
    if (!p) return 0;
    for (int i = 0;; i++) { uint8_t ch = (uint8_t)LD8(p + i); if (ch != (uint8_t)want[i]) return 0; if (!ch) return 1; }
}
/* a live instance of a game class: the class from a MethodInfo slot of one of its methods (IL2CPP v29 MethodInfo,
   Unity 2021.3: name +0x18, klass +0x20; Il2CppClass name +0x10), il2cpp_class_get_type + il2cpp_type_get_object,
   UnityEngine.Object.FindObjectOfType(Type). 0 when there is none (yet), or the slot is not what this build had. */
static uint64_t gb_find(CPU* c, uint64_t B, uint32_t mslot_rva, const char* method, const char* cls, uint64_t* klass)
{
    uint64_t init = B + gb_rva(0x1802ec240);
    if (!*klass) {
        uint64_t mslot = B + mslot_rva;
        { uint64_t a[1] = { mslot }; rt_invoke(c, init, 1, a); }
        uint64_t mi = LD64(mslot);
        if (!mi || !gb_str_is(LD64(mi + 0x18), method)) return 0;
        uint64_t k = LD64(mi + 0x20);
        if (!k || !gb_str_is(LD64(k + 0x10), cls)) return 0;
        *klass = k;
    }
    uint64_t gt = rt_get_export(B, "il2cpp_class_get_type"), go = rt_get_export(B, "il2cpp_type_get_object");
    if (!gt) gt = B + 0x2adc30;
    if (!go) go = B + 0x2aece0;
    uint64_t a1[1] = { *klass };
    uint64_t ty = rt_invoke(c, gt, 1, a1);
    uint64_t a2[1] = { ty };
    uint64_t tobj = ty ? rt_invoke(c, go, 1, a2) : 0;
    if (!tobj) return 0;
    uint64_t a3[2] = { tobj, 0 };
    return rt_invoke(c, B + gb_rva(0x1821037d0), 2, a3);   /* Object.FindObjectOfType(Type) */
}
/* NetModel.GetItem<NetInt>(key) on the guest's model; key_va is the key's string literal slot */
static uint64_t gb_int_item(CPU* c, uint64_t B, uint64_t model, uint64_t key_va)
{
    uint64_t init = B + gb_rva(0x1802ec240), kslot = B + gb_rva(key_va), gslot = B + gb_rva(0x182d07ba0);   /* Method$GetItem<NetInt> */
    { uint64_t a[1] = { kslot }; rt_invoke(c, init, 1, a); }
    { uint64_t a[1] = { gslot }; rt_invoke(c, init, 1, a); }
    if (!LD64(kslot) || !LD64(gslot)) return 0;
    uint64_t a5[3] = { model, LD64(kslot), LD64(gslot) };
    return rt_invoke(c, B + gb_rva(0x180a05fa0), 3, a5);
}
/* a metadata slot (TypeInfo, MethodInfo, string literal), resolved as the game does on first use (the init returns
   at once when it is done); 0 while it still holds its token (odd) */
static uint64_t gb_slot(CPU* c, uint64_t B, uint64_t va)
{
    uint64_t s = B + gb_rva(va);
    uint64_t a[1] = { s };
    rt_invoke(c, B + gb_rva(0x1802ec240), 1, a);
    uint64_t v = LD64(s);
    return (v & 1) ? 0 : v;
}
/* the GameAssembly.dll every address here comes from: its PE TimeDateStamp and SizeOfImage (no call made before
   they match), then the MethodInfo slot of MonoSingleton<Global>.get_Instance names that method. Decided once */
static int gb_ok(CPU* c, uint64_t B)
{
    static int ok = -1;
    if (ok >= 0) return ok;
    uint64_t pe = B + LD32(B + 0x3c);
    if (LD32(pe + 8) != 0x68e3ba67u || LD32(pe + 24 + 56) != 0x3421000u) ok = 0;
    else {
        uint64_t mi = gb_slot(c, B, 0x182cba888);
        if (!mi) return 0;   /* not resolved yet: asked again next time */
        ok = gb_str_is(LD64(mi + 0x18), "get_Instance");
    }
    if (!ok) host_log("[lan] not the Gang Beasts build this knows: no online glue");
    return ok;
}
/* GameAssembly.dll's base when it is that build, else 0 */
static uint64_t gb_base(CPU* c)
{
    const ModuleInfo* m = rt_find_module("gameassembly.dll");
    return m && gb_ok(c, m->base) ? m->base : 0;
}
/* Femur.Actor._LocalActors.Count: this page's own beasts (Femur.Actor_TypeInfo statics +0xb8, _LocalActors +0x28,
   List._size +0x18; Actor.get_LocalPlayers reads the same); -1 when unknown */
static int gb_local_actors(CPU* c, uint64_t B)
{
    uint64_t k = gb_slot(c, B, 0x182d13090), st = k ? LD64(k + 0xb8) : 0, l = st ? LD64(st + 0x28) : 0;
    return l ? (int)LD32(l + 0x18) : -1;
}
/* Global.UNetManager (CoreNet.NetworkManager), the way the game gets it; 0 before the game has one */
static uint64_t gb_mgr(CPU* c, uint64_t B)
{
    uint64_t mi = gb_slot(c, B, 0x182cba888);
    if (!mi) return 0;
    uint64_t a1[2] = { mi, 0 };
    uint64_t g = rt_invoke(c, B + gb_rva(0x1811312e0), 1, a1);   /* MonoSingleton<Global>.get_Instance */
    if (!g) return 0;
    uint64_t a2[2] = { g, 0 };
    return rt_invoke(c, B + gb_rva(0x1805d3090), 2, a2);          /* Global.get_UNetManager */
}
/* ?netdebug: the UNET config this side uses (NetworkManager m_CustomConfig +0x68, m_MaxConnections +0x6c,
   m_ConnectionConfig +0x70: m_ResendTimeout +0x14, m_DisconnectTimeout +0x18, m_ConnectTimeout +0x1c,
   m_PingTimeout +0x24, m_MaxConnectionAttempt +0x32), once per side. Only logged: nothing is changed */
static void gb_cfg_probe(CPU* c, uint64_t B, const char* who)
{
    static int done[2];
    int k = who[0] == 'h';
    if (done[k]) return;
    uint64_t mgr = gb_mgr(c, B);
    if (!mgr) return;
    done[k] = 1;
    uint64_t cc = LD64(mgr + 0x70);
    host_log("[lan] %s UNET config: custom %d, max connections %d; resend %d ms, disconnect %d ms, connect %d ms, ping %d ms, attempts %d",
             who, (int)LD8(mgr + 0x68), (int)LD32(mgr + 0x6c), cc ? (int)LD32(cc + 0x14) : 0, cc ? (int)LD32(cc + 0x18) : 0,
             cc ? (int)LD32(cc + 0x1c) : 0, cc ? (int)LD32(cc + 0x24) : 0, cc ? (int)LD8(cc + 0x32) : 0);
}
static unsigned gb_join_gen;   /* bumped by every LaunchClient that started a client: gb_resend starts each join fresh */
/* Runs every 2 s on a guest that joined. Two messages of the join can be lost when the guest connects while the host
   is changing scene (both are sent once, and the host drops what comes before it is ready for it):
   - the model catch-up (NetClientCatchUp sends 600 and waits for the host's whole model and 601; until then
     _catchingUp, +0x20, stays set and every model update queues: SERVER_READY, GAME_STATE, so the guest never leaves
     its loading card). Still catching up after 6 s: CatchUpToServerModel asks again.
   - "level loaded" (NetClientSceneManager.TrySendLevelLoaded, which only sends when the active scene is the network
     scene): sent again while the guest has the scene but is not ready (isReadyComplete +0x21, hasLoadedScene +0x20). */
static void gb_resend(CPU* c)
{
    static uint64_t kcu, ksm, kls, kpm, klss;
    /* per join: everything below starts over when gb_join_gen moves */
    static unsigned gen;
    static int catch_wait, catch_sent, sent, lastv, handed, stuck, recatch, upn, step, forced, lkn, llk, lqn;
    static uint64_t lmm, lld;
    if (gen != gb_join_gen) {
        gen = gb_join_gen;
        catch_wait = catch_sent = sent = handed = stuck = recatch = upn = step = forced = lkn = 0;
        lastv = -2; llk = -1; lqn = -2; lmm = lld = 1;
    }
    uint64_t B = gb_base(c);
    if (!B) return;
    /* GBClientPlatformManager.LobbyJoinedEvent (also run on round start / load screen hidden) quits the match when a
       platform lobby was joined since connecting: _wantsToLeave +0x20, then Quit unless _leaving +0x21. The relay
       guest has no real platform lobby, but the Steam layer reports one a few seconds in, and the guest left at the
       first round. _leaving is read only there: set it, and clear the pending leave */
    uint64_t pm = gb_find(c, B, gb_rva(0x182d01660), "LobbyJoinedEvent", "GBClientPlatformManager", &kpm);
    if (pm && (!LD8(pm + 0x21) || LD8(pm + 0x20))) {
        static uint64_t said;
        if (said != pm) { said = pm; host_log("[lan] guest: ignoring platform lobby events (no Steam lobby over the relay)"); }
        ST8(pm + 0x21, 1); ST8(pm + 0x20, 0);
    }
    uint64_t cu = gb_find(c, B, gb_rva(0x182d04b20), "OnCatchUpComplete", "NetClientCatchUp", &kcu);
    if (cu && LD8(cu + 0x20)) {
        if (++catch_wait >= 3) {
            catch_wait = 0;
            if (catch_sent++ < 20) host_log("[lan] still catching up with the host's model: asking again (%d)", catch_sent);
            uint64_t a[2] = { cu, 0 };
            rt_invoke(c, B + gb_rva(0x180440280), 2, a);   /* NetClientCatchUp.CatchUpToServerModel */
        }
        return;
    }
    if (catch_sent) { host_log("[lan] caught up with the host's model"); catch_sent = 0; }
    catch_wait = 0;
    uint64_t obj = gb_find(c, B, gb_rva(0x182d05580), "OnClientsReady", "NetClientSceneManager", &ksm);
    if (!obj) return;
    uint64_t model = LD64(obj + 0x18);   /* NetComponent's NetModel */
    if (!model) return;
    uint64_t srv = gb_int_item(c, B, model, 0x182cd3fe0);   /* "SERVER_READY" */
    int ready = srv && LD32(srv + 0x10);
    if (!ready) {
        if (LD8(obj + 0x21) || !LD8(obj + 0x20)) return;   /* ready, or still loading the scene (the game sends it then) */
        if (sent++ < 30) host_log("[lan] resending level loaded (%d)", sent);
        uint64_t a4[2] = { obj, 0 };
        rt_invoke(c, B + gb_rva(0x180442c80), 2, a4);   /* NetClientSceneManager.TrySendLevelLoaded */
        /* the host's SERVER_READY change went out while it did not yet send model updates to this guest, after the
           catch-up had copied the old value: every third time, catch up with the whole model again (3 per level) */
        if (cu && sent % 3 == 0 && sent <= 9) {
            host_log("[lan] no SERVER_READY yet: catching up with the host's model again");
            uint64_t a[2] = { cu, 0 };
            rt_invoke(c, B + gb_rva(0x180440280), 2, a);   /* NetClientCatchUp.CatchUpToServerModel */
        }
        return;
    }
    if (sent) { host_log("[lan] the host has this guest's scene after %d resend%s", sent, sent == 1 ? "" : "s"); sent = 0; }
    /* the loading card follows GAME_SHOW_LOADING (GBClientLoadScreen.OnLoadingChanged: 1 shows it, 0 hides it), but a
       level's card is also shown by the level load itself (OnPreLevelLoad -> OnNewLevelLoad -> ShowLoadingScreen) and
       only the model's change to 0 hides it. A guest whose model stops following the host keeps it up (gb-mp30/33/34:
       from the second level on the model logged no change, SERVER_READY was still 1 from the round before). */
    uint64_t ld = gb_int_item(c, B, model, 0x182d295a8);   /* "GAME_SHOW_LOADING" */
    int v = ld ? (int)LD32(ld + 0x10) : -1;
    if (v != lastv) { host_log("[lan] guest model: GAME_SHOW_LOADING %d", v); lastv = v; handed = 0; }
    /* the model itself: NetModel._Locked (+0x18) is set by every catch-up and cleared only by NetModel.Unlock (from
       NetClientCatchUp.OnCatchUpComplete); while set, updates wait in _PropagationQueue (+0x30, Queue._size +0x20) or
       are dropped. No catch-up runs here (that case returned above), so a lock still set 4 s on is left over: unlock
       it (Unlock applies the held updates in order). Logged on change, with whether NetMessenger._Model is this model
       and whether the GAME_SHOW_LOADING item object was replaced, so the next stale level shows its cause. */
    {
        uint64_t mt = gb_slot(c, B, 0x182d2cb10), ms = mt ? LD64(mt + 0xb8) : 0, mm = ms ? LD64(ms) : 0;   /* NetMessenger statics +0 = _Model */
        uint64_t pq = LD64(model + 0x30);
        int lk = (int)LD8(model + 0x18), qn = pq ? (int)LD32(pq + 0x20) : -1;
        if (lk != llk || qn != lqn || mm != lmm || ld != lld) {
            host_log("[lan] guest model: locked %d, %d held, messenger model %s, GAME_SHOW_LOADING item %s", lk, qn,
                     mm == model ? "same" : "OTHER", ld == lld ? "same" : "new");
            llk = lk; lqn = qn; lmm = mm; lld = ld;
        }
        if (lk && cu && ++lkn >= 2) {
            lkn = 0;
            host_log("[lan] guest model locked with no catch-up running (%d held): unlocking it", qn);
            uint64_t a[2] = { model, 0 };
            rt_invoke(c, B + gb_rva(0x1804479d0), 2, a);   /* NetModel.Unlock */
        } else if (!lk) lkn = 0;
    }
    /* still 1 for 10 s after this guest's scene is ready (isReadyComplete +0x21): the host's change to 0 (StartGame /
       the countdown) did not reach it; a fresh catch-up brings the current value. Counted only while ready: ready -> 0
       takes 2-4 s in good runs, and a count from the first 1 fired in normal loads (gb-mp39 243 s). */
    if (v == 1 && LD8(obj + 0x21)) {
        if (++stuck >= 5 && recatch < 10 && cu) {
            stuck = 0; recatch++;
            host_log("[lan] loading card still on in the guest's model: catching up again (%d)", recatch);
            uint64_t a[2] = { cu, 0 };
            rt_invoke(c, B + gb_rva(0x180440280), 2, a);   /* NetClientCatchUp.CatchUpToServerModel */
        }
    } else stuck = 0;
    /* hand the model's 0 to the card once per change */
    uint64_t ls = 0;
    if (v == 0 && !handed) {
        handed = 1;
        ls = gb_find(c, B, gb_rva(0x182d00f38), "OnLoadingChanged", "GBClientLoadScreen", &kls);
        if (ls) { uint64_t a5[3] = { ls, ld, 0 }; rt_invoke(c, B + gb_rva(0x180634e40), 3, a5); host_log("[lan] loading card: model says off"); }
    }
    /* fallback: the model does not say 1, this guest's scene is ready, it has beasts of its own (so its round is on;
       or 16 s passed) and its card is still up or fading (LoadScreenSystem loadScreenActive +0x48, HideFadeActive
       +0x30, ShowFadeActive +0x31) for 4 s: hand the card the model's value again; still up 4 s later: hide it forced
       (HideLoadingScreen(onComplete null, LoadScreenFadeTime +0x18, forceOverride 1) clears ShowFadeActive and fades
       out even when a fade flag hung, where the normal hide only queues or merges behind it). At most 5 per level. */
    uint64_t lss = gb_find(c, B, gb_rva(0x182cd9748), "PrepareLoadScreen", "LoadScreenSystem", &klss);
    int up = lss && (LD8(lss + 0x48) || LD8(lss + 0x30) || LD8(lss + 0x31));
    if (up && v != 1 && LD8(obj + 0x21)) upn++; else upn = step = forced = 0;
    int nloc = upn >= 2 ? gb_local_actors(c, B) : -1;
    if (upn >= 2 && (nloc > 0 || upn >= 8)) {
        if (!step) {
            step = 1;
            host_log("[lan] loading card up while this guest plays (model %d, active %d, fades %d/%d, %d own beasts): handing it the model's value",
                     v, (int)LD8(lss + 0x48), (int)LD8(lss + 0x30), (int)LD8(lss + 0x31), nloc);
            if (!ls) ls = gb_find(c, B, gb_rva(0x182d00f38), "OnLoadingChanged", "GBClientLoadScreen", &kls);
            if (ls && ld && v == 0) { uint64_t a5[3] = { ls, ld, 0 }; rt_invoke(c, B + gb_rva(0x180634e40), 3, a5); }
        } else if (++step >= 3 && forced < 5) {
            step = 1; forced++;
            host_log("[lan] loading card still up (fades %d/%d): hiding it forced (%d)", (int)LD8(lss + 0x30), (int)LD8(lss + 0x31), forced);
            uint64_t a6[4] = { lss, 0, (uint64_t)LD32(lss + 0x18), 1 };   /* the float fade time as its bits (rt_invoke copies a[2] to xmm2 too) */
            rt_invoke(c, B + gb_rva(0x180602100), 4, a6);   /* LoadScreenSystem.HideLoadingScreen */
        }
    }
}
/* 1 the game's client started, 2 no lobby or no beast joined yet (asked again), 5 the game refused to start a client
   (one still runs), 6 the game's last client is still winding down, 0 failed for good */
static int gb_join(CPU* c, uint32_t host)
{
    const ModuleInfo* m = rt_find_module("gameassembly.dll");
    if (!m) { host_log("[lan] no GameAssembly.dll: no join"); return 0; }
    uint64_t B = m->base;
    uint64_t launch = B + gb_rva(0x18042ea60), init = B + gb_rva(0x1802ec240);
    /* the build we know: LaunchClient begins with these bytes (mov [rsp+8],rbx etc.), and gb_ok's checks */
    static const uint8_t want[] = { 0x48, 0x89, 0x5c, 0x24 };
    for (int i = 0; i < 4; i++) if ((uint8_t)LD8(launch + i) != want[i]) { host_log("[lan] not the Gang Beasts build this knows: no join"); return 0; }
    if (!gb_ok(c, B)) return 0;
    uint64_t snew = rt_get_export(B, "il2cpp_string_new");
    if (!snew) snew = B + 0x2aeab0;   /* its export RVA in this build */
    { static int once; if (!once++) host_log("[lan] join: GameAssembly at %llx, il2cpp_string_new %llx", (unsigned long long)B, (unsigned long long)snew); }
    uint64_t mgr = gb_mgr(c, B);
    if (!mgr) { host_log("[lan] no Global or network manager yet"); return 0; }
    /* LaunchClient returns at once unless CoreNet's _clientConnectionCompleted (+0xf8) is 1 and neither
       NetworkClient.s_IsActive (statics +8) nor NetworkServer.s_Active is set. +0xf8 goes back to 1 only in
       OnClientConnect, so after a connect that never got through every later LaunchClient did nothing while join said
       2. With no client left (NetworkManager.client +0xd8), clear it the way OnClientConnect would. */
    if (!LD8(mgr + 0xf8)) {
        uint64_t nck = gb_slot(c, B, 0x182d2db50), ncs = nck ? LD64(nck + 0xb8) : 0;   /* NetworkClient_TypeInfo statics */
        if ((ncs && LD8(ncs + 8)) || LD64(mgr + 0xd8)) { host_log("[lan] join: the game's last client is still winding down: asking again shortly"); return 6; }
        host_log("[lan] join: the last connect never got through: clearing the game's connect-pending flag");
        ST8(mgr + 0xf8, 1);
    }
    /* the players this PC brings: the beasts joined on its character screen go into NetMemberContext, which the
       auth message counts (without them the host takes the guest as a spectator with 0 players). As the game's
       DevelopmentTestServer.OnStartDCClient: LobbyManager._instance, its LobbyState (+0x88) to Playing, then
       LocalBeastSetupTracker (+0x70).SetupNetMemberContext(lobby: false). None joined yet: 2, asked again later. */
    uint64_t lmslot = B + gb_rva(0x182d17c68);
    { uint64_t a[1] = { lmslot }; rt_invoke(c, init, 1, a); }
    uint64_t lmk = LD64(lmslot), lm = lmk ? LD64(LD64(lmk + 0xb8)) : 0;
    uint64_t tracker = lm ? LD64(lm + 0x70) : 0, lstate = lm ? LD64(lm + 0x88) : 0;
    if (!tracker || !lstate) { host_log("[lan] no lobby yet"); return 2; }
    uint64_t a5[3] = { tracker, 0, 0 };   /* lobby: false, the beasts joined on this PC (true counts online-lobby members) */
    rt_invoke(c, B + gb_rva(0x18050b990), 3, a5);
    uint64_t a7[1] = { 0 };
    int beasts = (int)rt_invoke(c, B + gb_rva(0x1804438c0), 1, a7);   /* NetMemberContext.PlayerCount */
    if (beasts <= 0) { static int said; if (!said++) host_log("[lan] no beast joined on this PC yet: waiting"); return 2; }
    host_log("[lan] bringing %d beast%s", beasts, beasts == 1 ? "" : "s");
    uint64_t a6[3] = { lstate, 3, 0 };
    rt_invoke(c, B + gb_rva(0x180505180), 3, a6);   /* LobbyState.set_CurrentState(Playing) */
    char ip[32];
    snprintf(ip, sizeof ip, "10.77.%u.%u", (unsigned)(host >> 8 & 255), (unsigned)(host & 255));
    uint64_t gs = g_calloc(32);
    memcpy(G2H(gs), ip, strlen(ip) + 1);
    uint64_t a3[1] = { gs };
    uint64_t str = rt_invoke(c, snew, 1, a3);
    int port = host_query_int("lanport");
    if (port <= 0) port = 5999;
    host_log("[lan] joining the host at %s:%d", ip, port);
    uint64_t a4[4] = { mgr, str, (uint64_t)port, 0 };
    rt_invoke(c, launch, 4, a4);
    /* it clears +0xf8 when it really starts the client: still 1 means it refused (a client or server still running) */
    if (LD8(mgr + 0xf8)) { host_log("[lan] join: the game did not start its client: asking again shortly"); return 5; }
    gb_join_gen++;
    return 1;
}
/* ?lan=1, both sides, every 2 s (logged on change): the beasts' state syncs. SyncManager.Instance (static field 0 of
   the class) -> m_BaseSyncRouters +0x28 (List: _items +0x10, _size +0x18). A router is a NetworkBehaviour
   (m_SyncVarDirtyBits +0x18) whose SyncVar _Syncing +0x65 the server sets while the object moves. */
static void gb_sync_probe(CPU* c, const char* who)
{
    uint64_t B = gb_base(c);
    if (!B) return;
    uint64_t a0[1] = { 0 };
    uint64_t sm = rt_invoke(c, B + gb_rva(0x180455da0), 1, a0);
    if (!sm) return;
    uint64_t list = LD64(sm + 0x28);
    if (!list) return;
    uint64_t items = LD64(list + 0x10);
    int n = (int)LD32(list + 0x18), syncing = 0, dirty = 0, sumx = 0;
    for (int i = 0; i < n && items; i++) {
        uint64_t r = LD64(items + 0x20 + 8 * (uint64_t)i);
        if (!r) continue;
        if (LD8(r + 0x65)) syncing++;
        if (LD32(r + 0x18)) dirty++;
        sumx += (int16_t)LD16(r + 0x68);
    }
    /* every 10 s: per router class, how many sync, have a sync object, received states (TransformSync +0x6C) */
    static double nextc[2];
    int kk = who[0] == 'h';
    double tnow = emscripten_get_now();
    if (n && tnow >= nextc[kk]) {
        nextc[kk] = tnow + 10000;
        struct { uint64_t kl; int n, sy, has, rec, st; } h[16];
        int nh = 0;
        for (int i = 0; i < n && items; i++) {
            uint64_t r = LD64(items + 0x20 + 8 * (uint64_t)i);
            if (!r) continue;
            uint64_t kl = LD64(r);
            int j = 0;
            while (j < nh && h[j].kl != kl) j++;
            if (j == nh) { if (nh == 16) continue; h[nh].kl = kl; h[nh].n = h[nh].sy = h[nh].has = h[nh].rec = h[nh].st = 0; nh++; }
            h[j].n++;
            if (LD8(r + 0x65)) h[j].sy++;
            uint64_t sy = LD64(r + 0x48);
            if (sy) { h[j].has++; if (LD8(sy + 0x6c)) h[j].rec++; h[j].st += (int)LD32(sy + 0x30); }
        }
        /* per root object (transform.root.name) of the RigidbodySyncRouters: count, syncing, received, x sum */
        {
            struct { char nm[40]; int n, sy, rec, xs; } rt[12];
            int nr = 0, shown = 0;
            for (int i = 0; i < n && items; i++) {
                uint64_t r = LD64(items + 0x20 + 8 * (uint64_t)i);
                if (!r) continue;
                uint64_t a1[1] = { r };
                uint64_t tr = rt_invoke(c, B + gb_rva(0x1820fb980), 1, a1);
                if (!tr) continue;
                a1[0] = tr;
                uint64_t root = rt_invoke(c, B + gb_rva(0x1821110f0), 1, a1);
                if (!root) continue;
                a1[0] = root;
                uint64_t ns = rt_invoke(c, B + gb_rva(0x182104f30), 1, a1);
                char nm[40]; int q = 0;
                if (ns) { int len = (int)LD32(ns + 0x10); for (; q < len && q < 39; q++) nm[q] = (char)LD16(ns + 0x14 + 2 * q); }
                nm[q] = 0;
                int j = 0;
                while (j < nr && strcmp(rt[j].nm, nm)) j++;
                if (j == nr) { if (nr == 12) continue; memcpy(rt[nr].nm, nm, 40); rt[nr].n = rt[nr].sy = rt[nr].rec = rt[nr].xs = 0; nr++; }
                rt[j].n++;
                if (LD8(r + 0x65)) rt[j].sy++;
                uint64_t sy = LD64(r + 0x48);
                if (sy && LD8(sy + 0x6c)) rt[j].rec++;
                rt[j].xs += (int16_t)LD16(r + 0x68);
                /* the first 6 routers of a beast: class, lazy, lock, syncing, last check, the 9 shorts */
                if (nm[0] == 'A' && shown < 6) {
                    char cn[40]; uint64_t np = LD64(LD64(r) + 0x10); int z = 0;
                    while (np && z < 39 && (cn[z] = (char)LD8(np + z))) z++;
                    cn[z] = 0;
                    float lc; uint32_t lcb = LD32(r + 0x60); memcpy(&lc, &lcb, 4);
                    host_log("[lan] %s beast router %s lazy %d lock %d syncing %d valid %d last %.2f p %d %d %d r %d %d %d", who, cn, (int)LD8(r + 0x30), (int)LD8(r + 0x64), (int)LD8(r + 0x65), (int)LD8(r + 0x50), (double)lc,
                             (int)(int16_t)LD16(r + 0x68), (int)(int16_t)LD16(r + 0x6a), (int)(int16_t)LD16(r + 0x6c), (int)(int16_t)LD16(r + 0x6e), (int)(int16_t)LD16(r + 0x70), (int)(int16_t)LD16(r + 0x72));
                    shown++;
                    /* where the beast part really is: its sync's transform.position, the sync clock and newest state time */
                    if (sy) {
                        static uint64_t vb;
                        if (!vb) vb = g_calloc(32);
                        uint64_t a1[1] = { sy };
                        uint64_t tr = rt_invoke(c, B + gb_rva(0x1820fb980), 1, a1);
                        float v[3] = { 0, 0, 0 };
                        if (tr && vb) { uint64_t a2[2] = { tr, vb }; rt_invoke(c, B + gb_rva(0x182113f50), 2, a2); memcpy(v, G2H(vb), 12); }
                        float ck, st0 = -1; uint32_t cb = LD32(sy + 0x1c); memcpy(&ck, &cb, 4);
                        uint64_t buf = LD64(sy + 0x40), s0 = buf && LD32(buf + 0x18) ? LD64(buf + 0x20) : 0;
                        if (s0) { uint32_t tb2 = LD32(s0 + 0x10); memcpy(&st0, &tb2, 4); }
                        host_log("[lan] %s   at %.2f %.2f %.2f, clock %.2f, newest state %.2f, %d states, kin-on-client %d", who, (double)v[0], (double)v[1], (double)v[2], (double)ck, (double)st0, (int)LD32(sy + 0x30), (int)LD8(sy + 0x89));
                    }
                }
            }
            if (kk) {   /* host: which syncing routers stopped being checked (last check over 1 s old) */
                uint64_t gt = LD64(B + gb_rva(0x182ce19a0)), gs = gt ? LD64(gt + 0xb8) : 0;
                uint32_t tb = gs ? LD32(gs + 0x14) : 0; float tf; memcpy(&tf, &tb, 4);
                int stale = 0, fresh = 0, first = -1;
                for (int i = 0; i < n && items; i++) {
                    uint64_t r = LD64(items + 0x20 + 8 * (uint64_t)i);
                    if (!r || !LD8(r + 0x65) || LD8(r + 0x64)) continue;
                    uint32_t lb = LD32(r + 0x60); float lf; memcpy(&lf, &lb, 4);
                    if (lf < tf - 1.0f) { stale++; if (first < 0) first = i; } else fresh++;
                }
                host_log("[lan] host clock %.2f: %d syncing routers checked lately, %d stale, first stale #%d of %d", (double)tf, fresh, stale, first, n);
                for (int i = first - 2; first >= 0 && i <= first; i++) {
                    if (i < 0) continue;
                    uint64_t r = LD64(items + 0x20 + 8 * (uint64_t)i);
                    if (!r) { host_log("[lan] host   #%d null", i); continue; }
                    char cn[40]; uint64_t np = LD64(LD64(r) + 0x10); int z = 0;
                    while (np && z < 39 && (cn[z] = (char)LD8(np + z))) z++;
                    cn[z] = 0;
                    uint32_t lb = LD32(r + 0x60); float lf; memcpy(&lf, &lb, 4);
                    uint64_t a1[1] = { r };
                    uint64_t ns = rt_invoke(c, B + gb_rva(0x182104f30), 1, a1);
                    char on[40]; int q = 0;
                    if (ns) { int len = (int)LD32(ns + 0x10); for (; q < len && q < 39; q++) on[q] = (char)LD16(ns + 0x14 + 2 * q); }
                    on[q] = 0;
                    host_log("[lan] host   #%d %s '%s' syncing %d lock %d valid %d last %.2f sync %llx", i, cn, on, (int)LD8(r + 0x65), (int)LD8(r + 0x64), (int)LD8(r + 0x50), (double)lf, (unsigned long long)LD64(r + 0x48));
                }
            }
            for (int j = 0; j < nr; j++)
                host_log("[lan] %s root '%s': %d routers, %d syncing, %d received, x sum %d", who, rt[j].nm, rt[j].n, rt[j].sy, rt[j].rec, rt[j].xs);
        }
        for (int j = 0; j < nh; j++) {
            char nm[48]; uint64_t np = LD64(h[j].kl + 0x10); int q = 0;
            while (np && q < 47 && (nm[q] = (char)LD8(np + q))) q++;
            nm[q] = 0;
            host_log("[lan] %s routers %s: %d, %d syncing, %d with a sync, %d received, states %d", who, nm, h[j].n, h[j].sy, h[j].has, h[j].rec, h[j].st);
        }
    }
    static int last[2][4];
    int k = kk;
    if (last[k][0] != n || last[k][1] != syncing || last[k][2] != dirty || last[k][3] != sumx) {
        last[k][0] = n; last[k][1] = syncing; last[k][2] = dirty; last[k][3] = sumx;
        host_log("[lan] %s syncs: %d routers, %d syncing, %d dirty, x sum %d", who, n, syncing, dirty, sumx);
    }
}

/* the host's lobby: LobbyManager._instance._lobbyStates (+0x88), or 0 */
static uint64_t gb_lobby_state(CPU* c, uint64_t B)
{
    uint64_t lt = gb_slot(c, B, 0x182d17c68), ls = lt ? LD64(lt + 0xb8) : 0, lm = ls ? LD64(ls) : 0;   /* LobbyManager_TypeInfo statics */
    return lm ? LD64(lm + 0x88) : 0;
}
/* GameManagerNew.OnRestart (the pause menu's restart), only while a round is set up or on. It raises a
   NullReferenceException when NetRoundOrganiser.Instance is null, and Unity raises one for a destroyed manager; an
   exception from a call made here is never caught (the unwind stops at rt_invoke's return address) and ends the game.
   So: the live manager (GameManagerNew.get_Instance, m_CachedPtr +0x10), internalCurrentState +0x28 GameSetup (4),
   PreStartCountdown (8) or Active (16), no end-game coroutine (+0xa8: OnRestart refuses then), not paused
   (PauseManager statics paused +0x18), a live NetRoundOrganiser. 1 restarted, 0 not now (asked again at the next
   tick), -1 the round ends (PostGame and later, or the end-game coroutine): the next round brings everyone in.
   *st gets the state, -1 without a manager. */
static int gb_try_restart(CPU* c, uint64_t B, int* st)
{
    uint64_t a0[1] = { 0 };
    uint64_t gm = rt_invoke(c, B + gb_rva(0x18052fe60), 1, a0);   /* GameManagerNew.get_Instance */
    *st = -1;
    if (!gm || !LD64(gm + 0x10)) return 0;
    *st = (int)LD32(gm + 0x28);
    if (*st >= 32 || LD64(gm + 0xa8)) return -1;
    if (*st != 4 && *st != 8 && *st != 16) return 0;
    uint64_t pk = gb_slot(c, B, 0x182cb1db0), ps = pk ? LD64(pk + 0xb8) : 0;   /* PauseManager_TypeInfo statics */
    if (ps && LD8(ps + 0x18)) return 0;
    uint64_t nro = rt_invoke(c, B + gb_rva(0x180447fb0), 1, a0);  /* NetRoundOrganiser.get_Instance */
    if (!nro || !LD64(nro + 0x10)) return 0;
    uint64_t a2[2] = { gm, 0 };
    rt_invoke(c, B + gb_rva(0x18052d7e0), 2, a2);                 /* GameManagerNew.OnRestart */
    return 1;
}
/* per guest connection id (UNET transport slots, reused from match to match; can pass 7 while a reconnect overlaps
   the old connection): the connection last seen there, its visible-object count, its ready ticks in a row (-1: done,
   it is in a restarted round or came in as a round ended) and when it was first seen */
#define GB_MAXCONN 32
static uint64_t gbw_seen[GB_MAXCONN];
static int gbw_lastvis[GB_MAXCONN], gbw_wait[GB_MAXCONN], gbw_wireless, gbw_inited, gbw_lastst;
static double gbw_since[GB_MAXCONN], gbw_last_restart;
static void gb_host_reset(void)
{
    memset(gbw_seen, 0, sizeof gbw_seen);
    memset(gbw_wait, 0, sizeof gbw_wait);
    for (int i = 0; i < GB_MAXCONN; i++) { gbw_lastvis[i] = -1; gbw_since[i] = 0; }
    gbw_last_restart = -1e9;
    gbw_lastst = -2;
    gbw_inited = 1;
}
/* the host's server went down (back in the menus): the next match's connections are all new (the GC reuses
   addresses and UNET reuses ids, so they could compare equal), and the lobby goes back to Local if this made it
   Wireless (Wireless in the menus kept the host from starting a match) */
static void gb_host_down(CPU* c)
{
    gb_host_reset();
    if (!gbw_wireless) return;
    gbw_wireless = 0;
    uint64_t B = gb_base(c);
    uint64_t lobby = B ? gb_lobby_state(c, B) : 0;
    if (lobby && LD32(lobby + 0x80) == 4) { ST32(lobby + 0x80, 2); host_log("[lan] host: back in the menus, lobby Wireless -> Local"); }
}
/* Host, every 2 s while its server runs. NetworkServer.instance -> m_SimpleServerSimple +0x38 -> m_Connections +0x48;
   NetworkConnection: m_VisList +0x28 (HashSet, _count +0x20), connectionId +0x60, isReady +0x64, m_Disposed +0x80;
   the host's own client is m_LocalConnection +0x20. It switches the lobby to Wireless once a guest is ready (so the
   beasts' state goes out), logs what each guest sees, and restarts the round once for guests that came in late. */
static void gb_host_watch(CPU* c, double now)
{
    uint64_t B = gb_base(c);
    if (!B) return;
    uint64_t a0[1] = { 0 };
    /* The state syncs (SyncManager.Update) skip a host that also runs a client unless NetUtils.IsLocalServerGame():
       LobbyManager._instance._lobbyStates (+0x88) _selfState (+0x80) == Wireless (4), the game's own host-and-play
       mode. Our host started as Local (2), so it never sent the beasts' bodies: guests saw them frozen. */
    uint64_t lobby = gb_lobby_state(c, B);
    uint64_t inst = rt_invoke(c, B + gb_rva(0x1807b8b80), 1, a0);   /* NetworkServer.get_instance */
    if (!inst) return;
    uint64_t local = LD64(inst + 0x20), simple = LD64(inst + 0x38);
    uint64_t lv = local ? LD64(local + 0x28) : 0;
    int lvis = lv ? (int)LD32(lv + 0x20) : 0;
    uint64_t list = simple ? LD64(simple + 0x48) : 0;
    if (!list) return;
    /* ?netdebug: who the host's model updates go to. NetMessenger.SendAsServer sends them to the model's
       CLIENT_CONNECTIONS collection (GetCollection<NetConnection>; NetConnection +0x10 = UNET connection, +0x60 its
       id). A guest on a stale level whose bit is missing here: the host stopped sending it model updates */
    if (net_dbg > 0) {
        uint64_t mt = gb_slot(c, B, 0x182d2cb10), ms = mt ? LD64(mt + 0xb8) : 0, mm = ms ? LD64(ms) : 0;   /* NetMessenger statics +0 = _Model */
        uint64_t key = gb_slot(c, B, 0x182cb0d58), gcm = gb_slot(c, B, 0x182d076d8), cl = 0;   /* "CLIENT_CONNECTIONS", Method$GetCollection<NetConnection> */
        if (mm && key && gcm) { uint64_t a[3] = { mm, key, gcm }; cl = rt_invoke(c, B + gb_rva(0x180a05ce0), 3, a); }
        int cn = cl ? (int)LD32(cl + 0x18) : -1;
        uint64_t ci = cl ? LD64(cl + 0x10) : 0;
        unsigned mask = 0;
        for (int j = 0; j < cn && j < 32 && ci; j++) {
            uint64_t nc = LD64(ci + 0x20 + 8 * (uint64_t)j), uc = nc ? LD64(nc + 0x10) : 0;
            int cid = uc ? (int)LD32(uc + 0x60) : -1;
            if (cid >= 0 && cid < 32) mask |= 1u << cid;
        }
        static unsigned lmask = ~0u;
        static int lcn = -2;
        if (mask != lmask || cn != lcn) { host_log("[lan] host model sends to connections mask 0x%x (%d entries)", mask, cn); lmask = mask; lcn = cn; }
    }
    uint64_t items = LD64(list + 0x10);
    int n = (int)LD32(list + 0x18);
    if (!gbw_inited) gb_host_reset();
    uint32_t present = 0, due = 0;
    int settling = 0;
    for (int i = 0; i < n && i < 64 && items; i++) {
        uint64_t conn = LD64(items + 0x20 + 8 * (uint64_t)i);
        if (!conn || LD8(conn + 0x80)) continue;   /* m_Disposed */
        int id = (int)LD32(conn + 0x60);
        if (id <= 0 || id >= GB_MAXCONN) continue;
        present |= 1u << id;
        int ready = LD8(conn + 0x64);
        /* only once the level runs (the guest is ready): set in the menu, it kept the host from starting the match */
        if (ready && lobby && LD32(lobby + 0x80) == 2) { ST32(lobby + 0x80, 4); gbw_wireless = 1; host_log("[lan] host: lobby Local -> Wireless, so the beasts' state goes to the guests"); }
        uint64_t vl = LD64(conn + 0x28);
        int vis = vl ? (int)LD32(vl + 0x20) : 0;
        if (vis != gbw_lastvis[id]) { host_log("[lan] host: guest connection %d ready %d, sees %d objects (host's own client %d)", id, ready, vis, lvis); gbw_lastvis[id] = vis; }
        /* A guest connects after the host's round began (in every test run during the host's ServerChangingScene).
           From the lobby switch above until the next round the host's own client has no beast (its camera logs
           "Switch 'late joiner' to spectating" every frame; gb-mp41, without a restart, watched the whole round) and
           the guest may have none either. So the host restarts the round as its pause menu does (OnRestart: the round
           restarts, scores reset, everyone spawns) once a new connection was ready 2 ticks in a row (2-4 s; a
           not-ready tick, a scene change, counts from the start), only while the round is set up or on, and never
           while another new connection still loads (under 20 s old): guests that join close together cost one
           restart, not one each. Then 12 s without another. */
        if (conn != gbw_seen[id]) { gbw_seen[id] = conn; gbw_wait[id] = ready ? 1 : 0; gbw_since[id] = now; }
        else if (gbw_wait[id] < 0) continue;      /* done for this connection */
        else if (!ready) gbw_wait[id] = 0;        /* loading again: count from the start; due after 3 ready checks (~4-6 s): sooner and a guest still catching up gets DISCONNECT_PLAYER_LOADING_TIMEOUT */
        else if (gbw_wait[id] < 3) gbw_wait[id]++;
        if (gbw_wait[id] >= 3) due |= 1u << id;
        else if (now - gbw_since[id] < 20000) settling++;
    }
    /* a connection id that is gone: its next connection is new even at the same address */
    for (int id = 1; id < GB_MAXCONN; id++)
        if (!(present >> id & 1) && gbw_seen[id]) { gbw_seen[id] = 0; gbw_wait[id] = 0; gbw_lastvis[id] = -1; }
    if (!due) { gbw_lastst = -2; return; }
    if (settling || now - gbw_last_restart <= 12000) return;
    int st, own = gb_local_actors(c, B);
    int r = gb_try_restart(c, B, &st);
    if (r > 0) {
        host_log("[lan] host: guests 0x%x are in: restarted the round once so their beasts play (state %d, host's own beasts %d)", (unsigned)due, st, own);
        gbw_last_restart = now;
    } else if (r < 0) host_log("[lan] host: guests 0x%x are in as the round ends (state %d): the next round brings their beasts", (unsigned)due, st);
    else {
        if (st != gbw_lastst) host_log("[lan] host: guests 0x%x are in, the round is not running yet (state %d): the restart waits", (unsigned)due, st);
        gbw_lastst = st;
        return;
    }
    gbw_lastst = -2;
    for (int k = 1; k < GB_MAXCONN; k++) if (due >> k & 1) gbw_wait[k] = -1;
}

/* guest: rejoins without a connection in between (more than 5: state 3, the next match asks again), checks in a row
   with the game's client gone, winding-down answers in a row, and when the last LaunchClient really started a client */
static int lost_tries, gone_ticks, wind_tries;
static double join_at;
void hle_lan_tick(CPU* c)
{
    if (!lan && (lan_state == 0 || !lan_on())) return;   /* the guest needs the LAN before its first socket */
#ifdef __EMSCRIPTEN__
    static double last;
    double now = emscripten_get_now();
    if (now - last > 2000) {
        last = now;
        if (lst.out || lst.in) {
            int pend = 0, queued = 0;
            for (int i = 0; i < NSOCK; i++) if (socks[i].used) { pend += socks[i].npr; queued += socks[i].nd; }
            NL("lan 2s: out %u (%u B, max %u, drop %u) in %u (%u B, max %u, no socket %u, queue drop %u) done %u; waiting receives %d, queued %d",
               lst.out, lst.outb, lst.outmax, lst.outdrop, lst.in, lst.inb, lst.inmax, lst.nolisten, lst.qdrop, lst.done, pend, queued);
        }
        memset(&lst, 0, sizeof lst);
    }
#endif
    /* the join glue calls Unity (FindObjectOfType, coroutines, OnRestart, LaunchClient), which raises off the main
       thread, and an exception from here is fatal */
    if (!sched_is_main()) {
        static int said;
        if (!said++) host_log("[lan] PeekMessage on thread %d, not the main thread: the online glue waits for the main thread", (int)sched_current_id());
        return;
    }
    uint32_t j = __atomic_load_n(&lan->join, __ATOMIC_ACQUIRE), h = __atomic_load_n(&lan->host_node, __ATOMIC_ACQUIRE);
    if (j == 2 && h && h != lan->node) {
#ifdef __EMSCRIPTEN__
        static double rs;
        double t = emscripten_get_now();
        if (t >= rs) {
            rs = t + 2000;
            /* the game's client went away mid-match (a link silent past UNET's disconnect timeout, a full server, a
               connect that timed out): StopClient cleared NetworkManager.client (+0xd8) and isNetworkActive (+0xd1).
               Three times in a row (6 s), 8 s or more after the call: join again (5), as the page would at the next match */
            uint64_t B = gb_base(c);
            uint64_t mgr = B && t - join_at > 8000 ? gb_mgr(c, B) : 0;
            if (mgr && (!LD8(mgr + 0xd1) || !LD64(mgr + 0xd8))) {
                if (++gone_ticks >= 3) {
                    gone_ticks = 0;
                    uint32_t two = 2, res = ++lost_tries > 5 ? 3 : 5;
                    if (res == 5) host_log("[lan] guest: the game's client is gone (lost the host's match): joining again (%d)", lost_tries);
                    else host_log("[lan] guest: the game's client is gone again after 5 rejoins: waiting for the next match");
                    __atomic_compare_exchange_n(&lan->join, &two, res, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                    return;
                }
            } else {
                gone_ticks = 0;
                if (mgr && LD8(mgr + 0xf8)) lost_tries = 0;   /* OnClientConnect ran: connected, a fresh rejoin budget */
            }
            gb_resend(c);
            if (net_dbg < 0) net_dbg = host_query_flag("netdebug");
            if (net_dbg) { gb_sync_probe(c, "guest"); if (B) gb_cfg_probe(c, B, "guest"); }
        }
#endif
        return;
    }
    if (h && h == lan->node) {
#ifdef __EMSCRIPTEN__
        static double hw;
        static int was_up;
        double t = emscripten_get_now();
        int up = __atomic_load_n(&lan->server, __ATOMIC_ACQUIRE) != 0;
        if (was_up && !up) gb_host_down(c);
        was_up = up;
        if (up && t >= hw) {
            hw = t + 2000;
            if (net_dbg < 0) net_dbg = host_query_flag("netdebug");
            gb_host_watch(c, t);
            if (net_dbg) { gb_sync_probe(c, "host"); uint64_t B = gb_base(c); if (B) gb_cfg_probe(c, B, "host"); }
        }
#endif
        return;
    }
    if ((j != 1 && j != 4 && j != 5) || !h) return;
    if (j != 1) {
#ifdef __EMSCRIPTEN__
        static double retry;
        double t = emscripten_get_now();
        if (t < retry) return;
        retry = t + (j == 5 ? 3000 : 1000);   /* 5: the game's old client may still be winding down */
#endif
    }
    /* 6 while the game runs the join (game code runs with the lock released, and the worker may clear join
       meanwhile: the host's match ended). Its 0 wins, as the page sets 1 again only on a change of the host's state:
       an overwritten 0 would lose the next match. A 4 -> 6 -> 4 retry never shows "in the game" */
    uint32_t want = j;
    if (!__atomic_compare_exchange_n(&lan->join, &want, 6, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    if (j == 1) lost_tries = wind_tries = 0;   /* a new ask from the page (a new match) */
    int r = gb_join(c, h);
    if (r == 6) { if (++wind_tries >= 10) { wind_tries = 0; lost_tries++; } }   /* 30 s winding down counts as a try */
    else wind_tries = 0;
    if (r == 5) lost_tries++;
    uint32_t res = r == 1 ? 2 : r == 2 ? 4 : (r == 5 || r == 6) && lost_tries <= 5 ? 5 : 3;
    if (res == 3 && (r == 5 || r == 6)) host_log("[lan] join: the game would not start its client after 5 tries: waiting for the next match");
#ifdef __EMSCRIPTEN__
    if (res == 2) { join_at = emscripten_get_now(); gone_ticks = 0; }
#endif
    uint32_t busy = 6;
    __atomic_compare_exchange_n(&lan->join, &busy, res, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

HLE(connect)
{
    NL("connect %llx %llx %llx %llx", (unsigned long long)A1, (unsigned long long)A2, (unsigned long long)A3, (unsigned long long)A4);
    Sock* k = get(A1);
    if (!k) { err(E_NOTSOCK); RET((uint64_t)-1); return; }
    if (!A2) { err(E_INVAL); RET((uint64_t)-1); return; }
    if (k->connected) { err(E_ISCONN); RET((uint64_t)-1); return; }
    uint16_t port = sa_port(A2);
    int route = route_of(A2);
    if (route) {
        k->bridge = net_open(route, port, k->type == 2);
        if (!k->bridge) { err(E_REFUSED); RET((uint64_t)-1); return; }
        for (int i = 0; i < 4; i++) k->peer_ip[i] = (uint8_t)LD8(A2 + 4 + i);
        k->peer_port = port;
        if (!k->port) k->port = free_port();
        k->connected = 1;
        RET(0);
        return;
    }
    if (!is_loopback(A2)) { err(E_UNREACH); RET((uint64_t)-1); return; }
    if (!k->port) k->port = free_port();
    if (k->type == 2) { k->peer = find_listener(port, 2); k->connected = k->peer >= 0; RET(0); return; }
    int l = find_listener(port, 1);
    if (l < 0 || socks[l].nq >= QMAX) { err(E_REFUSED); RET((uint64_t)-1); return; }
    uint64_t sh = new_sock((uint32_t)socks[l].family, 1);
    if (sh == (uint64_t)-1) { RET((uint64_t)-1); return; }
    Sock* s = get(sh);
    s->port = socks[l].port; s->peer = idx(k); s->connected = 1;
    k->peer = idx(s); k->connected = 1;
    socks[l].queue[socks[l].nq++] = idx(s);
    RET(0);
}

/* bridged sockets: what the page sent so far moves into the socket's own buffer (so peeks and FIONREAD work) */
static void pull(Sock* k)
{
    if (!k->buf) k->buf = malloc(BUFSZ);
    while (k->len < BUFSZ) {
        uint32_t tail = (k->head + k->len) % BUFSZ, room = BUFSZ - k->len, run = tail + room > BUFSZ ? BUFSZ - tail : room;
        int r = net_recv(k->bridge, k->buf + tail, (int)run);
        if (r <= 0) break;
        k->len += (uint32_t)r;
    }
}

static int readable(Sock* k)
{
    lan_drain();
    for (int i = 0; i < k->nub; i++) if (net_avail(k->ub[i].id) > 0) return 1;
    if (k->bridge && k->type == 2) return net_avail(k->bridge) > 0 || k->nd > 0;
    if (k->bridge) return k->len > 0 || net_avail(k->bridge) != 0;
    if (k->listening) return k->nq > 0;
    if (k->type == 2) return k->nd > 0;
    return k->len > 0 || k->peer_closed || k->shut_rd;
}

HLE(accept)
{
    NL("accept %llx %llx %llx %llx", (unsigned long long)A1, (unsigned long long)A2, (unsigned long long)A3, (unsigned long long)A4);
    Sock* k = get(A1);
    if (!k || !k->listening) { err(k ? E_INVAL : E_NOTSOCK); RET((uint64_t)-1); return; }
    while (!k->nq) {
        if (k->nonblock) { err(E_WOULDBLOCK); RET((uint64_t)-1); return; }
        sched_sleep(c, NET_POLL_MS);
        k = get(A1);
        if (!k) { err(E_NOTSOCK); RET((uint64_t)-1); return; }
    }
    int s = k->queue[0];
    memmove(k->queue, k->queue + 1, sizeof(int) * (size_t)--k->nq);
    if (socks[s].peer >= 0) put_addr(&socks[s], A2, A3, socks[socks[s].peer].port);
    RET(SOCK_BASE + (uint64_t)s);
}

static int64_t do_send(CPU* c, Sock* k, const uint8_t* p, uint32_t n)
{
    if (k->shut_wr) { err(10058); return -1; }
    if (k->bridge) { net_send(k->bridge, p, (int)n); return n; }
    if (k->peer < 0 || !socks[k->peer].used) { err(k->connected ? 10054 : E_NOTCONN); return -1; }
    Sock* d = &socks[k->peer];
    if (!d->buf) d->buf = malloc(BUFSZ);
    uint32_t done = 0;
    while (done < n) {
        uint32_t room = BUFSZ - d->len;
        if (!room) {
            if (done || k->nonblock) break;
            sched_sleep(c, NET_POLL_MS);
            continue;
        }
        uint32_t m = n - done < room ? n - done : room;
        for (uint32_t i = 0; i < m; i++) d->buf[(d->head + d->len + i) % BUFSZ] = p[done + i];
        d->len += m;
        done += m;
    }
    if (!done && n) { err(E_WOULDBLOCK); return -1; }
    return done;
}
static int64_t do_recv(CPU* c, uint64_t s, uint8_t* p, uint32_t n, int peek)
{
    Sock* k = get(s);
    if (!k) { err(E_NOTSOCK); return -1; }
    if (k->bridge) pull(k);
    while (!k->len) {
        if (k->bridge) {
            if (net_avail(k->bridge) < 0) return 0;
            if (k->nonblock) { err(E_WOULDBLOCK); return -1; }
            sched_sleep(c, NET_POLL_MS);
            k = get(s);
            if (!k) { err(E_NOTSOCK); return -1; }
            pull(k);
            continue;
        }
        if (k->peer_closed || k->shut_rd) return 0;
        if (k->peer < 0) { err(E_NOTCONN); return -1; }
        if (k->nonblock) { err(E_WOULDBLOCK); return -1; }
        sched_sleep(c, NET_POLL_MS);
        k = get(s);
        if (!k) { err(E_NOTSOCK); return -1; }
    }
    uint32_t m = n < k->len ? n : k->len;
    for (uint32_t i = 0; i < m; i++) p[i] = k->buf[(k->head + i) % BUFSZ];
    if (!peek) { k->head = (k->head + m) % BUFSZ; k->len -= m; }
    return m;
}

HLE(send)
{
    NL("send %llx %llx %llx %llx", (unsigned long long)A1, (unsigned long long)A2, (unsigned long long)A3, (unsigned long long)A4);
    Sock* k = get(A1);
    if (!k) { err(E_NOTSOCK); RET((uint64_t)-1); return; }
    if (k->type == 2 && k->bridge) { net_send(k->bridge, G2H(A2), (int)A3); RET(A3); return; }
    if (k->type == 2 && k->peer < 0) { err(E_NOTCONN); RET((uint64_t)-1); return; }
    if (k->type == 2) {
        Sock* d = &socks[k->peer];
        if (d->used && d->nd < QMAX) {
            d->dgram[d->nd].p = malloc(A3 ? A3 : 1);
            memcpy(d->dgram[d->nd].p, G2H(A2), (size_t)A3);
            d->dgram[d->nd].n = (uint32_t)A3;
            d->dgram[d->nd].from = k->port;
            d->nd++;
        }
        RET(A3);
        return;
    }
    RET((uint64_t)do_send(c, k, G2H(A2), (uint32_t)A3));
}
HLE(recv)
{
    NL("recv %llx %llx %llx", (unsigned long long)A1, (unsigned long long)A2, (unsigned long long)A3);
    Sock* k = get(A1);
    if (k && k->type == 2 && k->bridge) {
        while (net_avail(k->bridge) <= 0) {
            if (k->nonblock) { err(E_WOULDBLOCK); RET((uint64_t)-1); return; }
            sched_sleep(c, NET_POLL_MS);
            if (!(k = get(A1))) { err(E_NOTSOCK); RET((uint64_t)-1); return; }
        }
        RET((uint64_t)net_recv1(k->bridge, G2H(A2), (int)A3));
        return;
    }
    RET((uint64_t)do_recv(c, A1, G2H(A2), (uint32_t)A3, (A4 & 2) != 0));
}

HLE(sendto)
{
    Sock* k = get(A1);
    if (!k) { err(E_NOTSOCK); RET((uint64_t)-1); return; }
    if (k->type != 2) { RET((uint64_t)do_send(c, k, G2H(A2), (uint32_t)A3)); return; }
    uint64_t to = ARG(5);
    if (!to && k->bridge) { net_send(k->bridge, G2H(A2), (int)A3); RET(A3); return; }
    uint32_t lnode;
    if (to && lan_dest(to, &lnode)) {
        if (!k->port) k->port = free_port();
        if (lnode != lan->node) { lan_udp(lnode, k->port, sa_port(to), G2H(A2), (uint32_t)A3); RET(A3); return; }
        int d = find_listener(sa_port(to), 2);   /* our own LAN address: delivered here */
        if (d >= 0) lan_deliver(&socks[d], lnode, k->port, G2H(A2), (uint32_t)A3);
        RET(A3);
        return;
    }
    if (to && !is_loopback(to)) {
        int id = udp_stream(k, to);
        if (!id) { err(E_UNREACH); RET((uint64_t)-1); return; }
        if (!k->port) k->port = free_port();
        net_send(id, G2H(A2), (int)A3);
        RET(A3);
        return;
    }
    int d = to ? find_listener(sa_port(to), 2) : k->peer;
    if (d == -2) { err(E_UNREACH); RET((uint64_t)-1); return; }
    if (!k->port) k->port = free_port();
    /* to a closed port UDP is just lost */
    if (d >= 0 && socks[d].nd < DQ) {
        Sock* r = &socks[d];
        memset(r->dgram[r->nd].ip, 0, 4);
        r->dgram[r->nd].p = malloc(A3 ? A3 : 1);
        memcpy(r->dgram[r->nd].p, G2H(A2), (size_t)A3);
        r->dgram[r->nd].n = (uint32_t)A3;
        r->dgram[r->nd].from = k->port;
        r->nd++;

    }
    RET(A3);
}
HLE(recvfrom)
{
    Sock* k = get(A1);
    if (!k) { err(E_NOTSOCK); RET((uint64_t)-1); return; }
    if (k->type != 2) { RET((uint64_t)do_recv(c, A1, G2H(A2), (uint32_t)A3, (A4 & 2) != 0)); return; }
    for (;;) {
        lan_drain();
        /* datagrams that came back on bridged streams: one per call, from the address it was sent to */
        for (int i = 0; i < k->nub; i++)
            if (net_avail(k->ub[i].id) > 0) {
                int n = net_recv1(k->ub[i].id, G2H(A2), (int)A3);
                put_ip(k, ARG(5), ARG(6), k->ub[i].ip, k->ub[i].port);
                RET((uint64_t)(n < 0 ? 0 : n));
                return;
            }
        if (k->bridge && net_avail(k->bridge) > 0) {
            int n = net_recv1(k->bridge, G2H(A2), (int)A3);
            put_ip(k, ARG(5), ARG(6), k->peer_ip, k->peer_port);
            RET((uint64_t)(n < 0 ? 0 : n));
            return;
        }
        if (k->nd) break;
        if (k->nonblock) { err(E_WOULDBLOCK); RET((uint64_t)-1); return; }
        sched_sleep(c, NET_POLL_MS);
        k = get(A1);
        if (!k) { err(E_NOTSOCK); RET((uint64_t)-1); return; }
    }
    uint32_t n = k->dgram[0].n < (uint32_t)A3 ? k->dgram[0].n : (uint32_t)A3;
    memcpy(G2H(A2), k->dgram[0].p, n);
    if (k->dgram[0].ip[0]) put_ip(k, ARG(5), ARG(6), k->dgram[0].ip, k->dgram[0].from); else put_addr(k, ARG(5), ARG(6), k->dgram[0].from);
    if (!(A4 & 2)) { free(k->dgram[0].p); memmove(k->dgram, k->dgram + 1, sizeof k->dgram[0] * (size_t)--k->nd); }
    RET(n);
}

HLE(shutdown)
{
    NL("shutdown %llx %llx %llx %llx", (unsigned long long)A1, (unsigned long long)A2, (unsigned long long)A3, (unsigned long long)A4);
    Sock* k = get(A1);
    if (!k) { err(E_NOTSOCK); RET((uint64_t)-1); return; }
    uint32_t how = (uint32_t)A2;
    if (how == 0 || how == 2) k->shut_rd = 1;
    if (how == 1 || how == 2) { k->shut_wr = 1; if (k->peer >= 0) socks[k->peer].peer_closed = 1; }
    RET(0);
}

HLE(ioctlsocket)
{
    NL("ioctlsocket %llx %llx %llx %llx", (unsigned long long)A1, (unsigned long long)A2, (unsigned long long)A3, (unsigned long long)A4);
    Sock* k = get(A1);
    if (!k) { err(E_NOTSOCK); RET((uint64_t)-1); return; }
    uint32_t cmd = (uint32_t)A2;
    if (cmd == 0x8004667E) k->nonblock = A3 && LD32(A3) != 0;                                     /* FIONBIO */
    else if (cmd == 0x4004667F && A3) ST32(A3, k->bridge ? (pull(k), k->len) : k->type == 2 ? (k->nd ? k->dgram[0].n : 0) : k->len); /* FIONREAD */
    RET(0);
}

HLE(setsockopt) { NL("setsockopt %llx %llx %llx", (unsigned long long)A1, (unsigned long long)A2, (unsigned long long)A3); if (!get(A1)) { err(E_NOTSOCK); RET((uint64_t)-1); return; } RET(0); }
HLE(getsockopt)
{
    NL("getsockopt %llx %llx %llx %llx", (unsigned long long)A1, (unsigned long long)A2, (unsigned long long)A3, (unsigned long long)A4);
    Sock* k = get(A1);
    if (!k) { err(E_NOTSOCK); RET((uint64_t)-1); return; }
    uint64_t val = A4, lenp = ARG(5);
    uint32_t v = 0;
    if ((uint32_t)A2 == 0xFFFF && (uint32_t)A3 == 0x1008) v = (uint32_t)k->type;   /* SO_TYPE */
    else if ((uint32_t)A2 == 0xFFFF && ((uint32_t)A3 == 0x1001 || (uint32_t)A3 == 0x1002)) v = BUFSZ;
    if (val) { uint32_t cap = lenp ? (uint32_t)LD32(lenp) : 4; if (cap >= 4) ST32(val, v); else if (cap) ST8(val, (uint8_t)v); }
    if (lenp) ST32(lenp, 4);
    RET(0);
}

/* fd_set: u_int count, then SOCKETs from +8 */
static int set_has(uint64_t set, uint64_t s) { if (!set) return 0; uint32_t n = (uint32_t)LD32(set); for (uint32_t i = 0; i < n && i < 64; i++) if (LD64(set + 8 + 8ull * i) == s) return 1; return 0; }
HLE(__WSAFDIsSet) { RET(set_has(A2, A1)); }

static int filter(uint64_t set, int want)
{
    if (!set) return 0;
    uint32_t n = (uint32_t)LD32(set), o = 0;
    for (uint32_t i = 0; i < n && i < 64; i++) {
        uint64_t s = LD64(set + 8 + 8ull * i);
        Sock* k = get(s);
        int ok = k && (want == 0 ? readable(k) : want == 1 ? (k->connected || k->type == 2) && !k->shut_wr : 0);
        if (ok) ST64(set + 8 + 8ull * o++, s);
    }
    ST32(set, o);
    return (int)o;
}
static int ready(uint64_t set, int want)
{
    if (!set) return 0;
    uint32_t n = (uint32_t)LD32(set);
    for (uint32_t i = 0; i < n && i < 64; i++) {
        Sock* k = get(LD64(set + 8 + 8ull * i));
        if (k && (want == 0 ? readable(k) : (k->connected || k->type == 2) && !k->shut_wr)) return 1;
    }
    return 0;
}
HLE(select)
{
    NL("select %llx %llx %llx %llx", (unsigned long long)A1, (unsigned long long)A2, (unsigned long long)A3, (unsigned long long)A4);
    uint64_t rd = A2, wr = A3, ex = A4, tv = ARG(5);
    uint64_t limit = tv ? (uint64_t)LD32(tv) * 1000000000ull + (uint64_t)LD32(tv + 4) * 1000ull : ~0ull, t0 = host_ticks_ns();
    while (!ready(rd, 0) && !ready(wr, 1)) {
        if (host_ticks_ns() - t0 >= limit) { if (rd) ST32(rd, 0); if (wr) ST32(wr, 0); if (ex) ST32(ex, 0); RET(0); return; }
        sched_sleep(c, NET_POLL_MS);
    }
    int n = filter(rd, 0) + filter(wr, 1);
    if (ex) ST32(ex, 0);
    RET((uint64_t)n);
}

/* WSAPOLLFD: SOCKET fd, short events, short revents (16 bytes) */
HLE(WSAPoll)
{
    NL("WSAPoll %llx %llx %llx %llx", (unsigned long long)A1, (unsigned long long)A2, (unsigned long long)A3, (unsigned long long)A4);
    uint64_t fds = A1;
    uint32_t n = (uint32_t)A2;
    int32_t timeout = (int32_t)A3;
    uint64_t t0 = host_ticks_ns();
    for (;;) {
        int hits = 0;
        for (uint32_t i = 0; i < n; i++) {
            uint64_t e = fds + 16ull * i;
            Sock* k = get(LD64(e));
            uint16_t want = (uint16_t)LD16(e + 8), got = 0;
            if (!k) got = 0x4;                                                          /* POLLNVAL */
            else {
                if ((want & 0x300) && readable(k)) got |= (uint16_t)(want & 0x300);
                if ((want & 0x10) && (k->connected || k->type == 2) && !k->shut_wr) got |= 0x10;
                if (k->peer_closed && k->type == 1 && !k->listening) got |= 0x2;      /* POLLHUP */
            }
            ST16(e + 10, got);
            hits += got != 0;
        }
        if (hits || timeout == 0 || (timeout > 0 && host_ticks_ns() - t0 >= (uint64_t)timeout * 1000000ull)) { RET((uint64_t)hits); return; }
        sched_sleep(c, NET_POLL_MS);
    }
}

/* ---- names and addresses: numbers and localhost resolve; other names only when the page takes them ---- */

HLE(htons) { RET((uint16_t)(((A1 & 0xFF) << 8) | ((A1 >> 8) & 0xFF))); }
HLE(ntohs) { hle_htons(c); }
HLE(htonl) { RET(BSWAP32(A1)); }
HLE(ntohl) { RET(BSWAP32(A1)); }

static int parse_v4(const char* s, uint8_t out[4])
{
    unsigned a, b, cc, d;
    char tail;
    if (sscanf(s, "%u.%u.%u.%u%c", &a, &b, &cc, &d, &tail) != 4 || a > 255 || b > 255 || cc > 255 || d > 255) return 0;
    out[0] = (uint8_t)a; out[1] = (uint8_t)b; out[2] = (uint8_t)cc; out[3] = (uint8_t)d;
    return 1;
}
static void read_a(uint64_t p, char* out, size_t cap) { size_t i = 0; for (; p && i + 1 < cap; i++) { out[i] = (char)LD8(p + i); if (!out[i]) return; } out[i] = 0; }
static void read_w(uint64_t p, char* out, size_t cap) { size_t i = 0; for (; p && i + 1 < cap; i++) { uint16_t ch = (uint16_t)LD16(p + 2 * i); out[i] = (char)(ch < 128 ? ch : '?'); if (!ch) return; } out[i] = 0; }

HLE(inet_addr)
{
    char s[64]; uint8_t a[4];
    read_a(A1, s, sizeof s);
    if (!parse_v4(s, a)) { RET(0xFFFFFFFF); return; }
    uint32_t v; memcpy(&v, a, 4);
    RET(v);
}
static int pton(uint32_t af, const char* s, uint64_t dst)
{
    if (af == 2) { uint8_t a[4]; if (!parse_v4(s, a)) return 0; memcpy(G2H(dst), a, 4); return 1; }
    if (af == 23 && (!strcmp(s, "::1") || !strcmp(s, "::"))) { memset(G2H(dst), 0, 16); if (s[2] == '1') ST8(dst + 15, 1); return 1; }
    return 0;
}
HLE(inet_pton) { char s[64]; read_a(A2, s, sizeof s); RET((uint64_t)pton((uint32_t)A1, s, A3)); }
HLE(InetPtonW) { char s[64]; read_w(A2, s, sizeof s); RET((uint64_t)pton((uint32_t)A1, s, A3)); }
static int ntop(uint32_t af, uint64_t src, char* out, size_t cap)
{
    if (af == 2) { snprintf(out, cap, "%u.%u.%u.%u", (unsigned)LD8(src), (unsigned)LD8(src + 1), (unsigned)LD8(src + 2), (unsigned)LD8(src + 3)); return 1; }
    if (af == 23) { snprintf(out, cap, LD8(src + 15) == 1 ? "::1" : "::"); return 1; }
    return 0;
}
HLE(inet_ntop)
{
    char s[64];
    if (!ntop((uint32_t)A1, A2, s, sizeof s) || strlen(s) + 1 > A4) { err(E_INVAL); RET(0); return; }
    memcpy(G2H(A3), s, strlen(s) + 1);
    RET(A3);
}
HLE(InetNtopW)
{
    char s[64];
    if (!ntop((uint32_t)A1, A2, s, sizeof s) || strlen(s) + 1 > A4) { err(E_INVAL); RET(0); return; }
    for (size_t i = 0; i <= strlen(s); i++) ST16(A3 + 2 * i, (uint8_t)s[i]);
    RET(A3);
}
static uint64_t ntoa_buf;
HLE(inet_ntoa)
{
    if (!ntoa_buf) ntoa_buf = g_alloc(32);
    uint32_t v = (uint32_t)A1;
    snprintf((char*)G2H(ntoa_buf), 32, "%u.%u.%u.%u", v & 255, (v >> 8) & 255, (v >> 16) & 255, v >> 24);
    RET(ntoa_buf);
}
HLE(gethostname) { snprintf((char*)G2H(A1), (size_t)A2, "localhost"); RET(0); }

/* ADDRINFO (both widths): flags, family, socktype, protocol, addrlen (8), canonname, addr, next: 48 bytes */
static uint32_t resolve(const char* node, const char* svc, uint64_t hints, uint64_t res)
{
    uint8_t a[4] = { 127, 0, 0, 1 };
    int fam = hints ? (int)LD32(hints + 4) : 0, st = hints ? (int)LD32(hints + 8) : 0, pr = hints ? (int)LD32(hints + 12) : 0;
    int flags = hints ? (int)LD32(hints) : 0;
    if (node && *node) {
        int route = parse_v4(node, a) || !strcmp(node, "localhost") || !strcmp(node, "::1") ? 0 : net_claim(node);
        if (route) { a[0] = 127; a[1] = 1; a[2] = (uint8_t)(route >> 8); a[3] = (uint8_t)route; }
        else if (!parse_v4(node, a) && strcmp(node, "localhost") && strcmp(node, "::1")) return 11001;   /* WSAHOST_NOT_FOUND */
    } else if (flags & 1) memset(a, 0, 4);                                                        /* AI_PASSIVE */
    if (fam == 23) return 11001;
    unsigned port = svc && *svc ? (unsigned)strtoul(svc, NULL, 10) : 0;
    uint64_t ai = g_calloc(48 + 16);
    uint64_t sa = ai + 48;
    ST32(ai + 4, 2); ST32(ai + 8, (uint32_t)st); ST32(ai + 12, (uint32_t)pr); ST64(ai + 16, 16); ST64(ai + 32, sa);
    ST16(sa, 2); ST8(sa + 2, (uint8_t)(port >> 8)); ST8(sa + 3, (uint8_t)port); memcpy(G2H(sa + 4), a, 4);
    ST64(res, ai);
    return 0;
}
HLE(getaddrinfo)
{
    char node[256], svc[64];
    read_a(A1, node, sizeof node); read_a(A2, svc, sizeof svc);
    if (!A4) { RET(E_INVAL); return; }
    ST64(A4, 0);
    uint32_t r = resolve(A1 ? node : NULL, A2 ? svc : NULL, A3, A4);
    err(r);
    RET(r);
}
HLE(GetAddrInfoW)
{
    char node[256], svc[64];
    read_w(A1, node, sizeof node); read_w(A2, svc, sizeof svc);
    if (!A4) { RET(E_INVAL); return; }
    ST64(A4, 0);
    uint32_t r = resolve(A1 ? node : NULL, A2 ? svc : NULL, A3, A4);
    err(r);
    RET(r);
}
static void free_ai(uint64_t ai) { while (ai) { uint64_t n = LD64(ai + 40); g_free(ai); ai = n; } }
HLE(freeaddrinfo) { free_ai(A1); RET(0); }
HLE(FreeAddrInfoW) { free_ai(A1); RET(0); }
HLE(getnameinfo)
{
    if (A3 && A4) snprintf((char*)G2H(A3), (size_t)A4, "%u.%u.%u.%u", (unsigned)LD8(A1 + 4), (unsigned)LD8(A1 + 5), (unsigned)LD8(A1 + 6), (unsigned)LD8(A1 + 7));
    if (ARG(5) && ARG(6)) snprintf((char*)G2H(ARG(5)), (size_t)ARG(6), "%u", (unsigned)sa_port(A1));
    RET(0);
}
STUB(gethostbyname, 0)
STUB(gethostbyaddr, 0)
STUB(getservbyname, 0)
/* Winsock protoent (x64): p_name, p_aliases, short p_proto; libwebsockets (EOS SDK) asks for "tcp" before connecting */
HLE(getprotobyname)
{
    static uint64_t ent[3];
    static const char *names[3] = { "ip", "tcp", "udp" };
    static const int nums[3] = { 0, 6, 17 };
    char want[32] = { 0 };
    if (A1) read_a(A1, want, sizeof want);
    for (char *q = want; *q; q++) if (*q >= 'A' && *q <= 'Z') *q += 32;   /* Winsock matches case-insensitively ("TCP") */
    for (int i = 0; i < 3; i++) {
        if (strcmp(want, names[i])) continue;
        if (!ent[i]) {
            uint64_t p = g_alloc(48);
            ST64(p + 0, p + 24); ST64(p + 8, p + 40); ST64(p + 16, 0); ST16(p + 16, (uint16_t)nums[i]);
            memcpy(G2H(p + 24), names[i], strlen(names[i]) + 1);
            ST64(p + 40, 0);
            ent[i] = p;
        }
        RET(ent[i]);
        return;
    }
    RET(0);
}

/* WSA events: their own objects, signalled by WSASetEvent or by a socket selected onto them becoming ready */
enum { NEV = 64, EV_BASE = 0x6000 };
static struct { int used, set; } evs[NEV];

static int ev_of(uint64_t h) { uint64_t i = h - EV_BASE; return h >= EV_BASE && i < NEV && evs[i].used ? (int)i : -1; }
HLE(WSACreateEvent)
{
    for (int i = 0; i < NEV; i++) if (!evs[i].used) { evs[i].used = 1; evs[i].set = 0; RET(EV_BASE + (uint64_t)i); return; }
    err(10024);
    RET(0);
}
HLE(WSACloseEvent) { int e = ev_of(A1); if (e < 0) { RET(0); return; } evs[e].used = 0; for (int i = 0; i < NSOCK; i++) if (sel[i].ev == e + 1) sel[i].ev = 0; RET(1); }
HLE(WSASetEvent) { int e = ev_of(A1); if (e >= 0) evs[e].set = 1; RET(e >= 0); }
HLE(WSAResetEvent) { int e = ev_of(A1); if (e >= 0) evs[e].set = 0; RET(e >= 0); }

/* FD_READ 1, FD_WRITE 2, FD_ACCEPT 8, FD_CONNECT 0x10, FD_CLOSE 0x20 */
static uint32_t net_events(Sock* k)
{
    uint32_t m = 0;
    if (k->listening) return k->nq ? 8 : 0;
    if (k->type == 2) return (readable(k) ? 1 : 0) | 2;
    /* WISP sockets keep incoming data in the bridge, not k->len: without this FD_READ never fires and anything waiting
       on WSAEventSelect (libwebsockets in the EOS SDK: the Stomp/Lobby TLS handshake) stalls until the server hangs up */
    if (readable(k)) m |= 1;
    if (k->connected && !k->shut_wr) m |= 2 | 0x10;
    if (k->peer_closed || (k->bridge && !k->len && net_avail(k->bridge) < 0)) m |= 0x20;
    return m;
}
static int ev_ready(int e)
{
    if (evs[e].set) return 1;
    for (int i = 0; i < NSOCK; i++)
        if (sel[i].ev == e + 1 && socks[i].used) {
            /* write and connect are edge events: reported once until something changes */
            uint32_t now = net_events(&socks[i]) & sel[i].mask, fresh = now & ~(sel[i].seen & (2 | 0x10));
            if (fresh) return 1;
        }
    return 0;
}
HLE(WSAEventSelect)
{
    Sock* k = get(A1);
    if (!k) { err(E_NOTSOCK); RET((uint64_t)-1); return; }
    int i = idx(k), e = ev_of(A2);
    sel[i].ev = e + 1; sel[i].mask = (uint32_t)A3; sel[i].seen = 0;
    k->nonblock = 1;
    RET(0);
}
HLE(WSAEnumNetworkEvents)
{
    Sock* k = get(A1);
    if (!k) { err(E_NOTSOCK); RET((uint64_t)-1); return; }
    int i = idx(k), e = ev_of(A2);
    uint32_t now = net_events(k) & sel[i].mask, out = now & ~(sel[i].seen & (2 | 0x10));
    sel[i].seen = now;
    if (A3) { memset(G2H(A3), 0, 44); ST32(A3, out); }
    if (e >= 0) evs[e].set = 0;
    RET(0);
}
HLE(WSAWaitForMultipleEvents)
{
    uint32_t n = (uint32_t)A1, all = (uint32_t)A3, ms = (uint32_t)A4;
    uint64_t t0 = host_ticks_ns();
    for (;;) {
        uint32_t hit = 0xFFFFFFFF, count = 0;
        for (uint32_t i = 0; i < n; i++) {
            int e = ev_of(LD64(A2 + 8ull * i));
            if (e >= 0 && ev_ready(e)) { count++; if (hit == 0xFFFFFFFF) hit = i; }
        }
        if (all ? count == n : count > 0) { RET(hit); return; }
        if (ms != 0xFFFFFFFF && host_ticks_ns() - t0 >= (uint64_t)ms * 1000000ull) { RET(0x102); return; }
        sched_sleep(c, NET_POLL_MS);
    }
}

STUB(WSAAddressToStringW, 0xFFFFFFFF)
STUB(WSAStringToAddressW, 0xFFFFFFFF)
