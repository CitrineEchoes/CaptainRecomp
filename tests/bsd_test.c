// The BSD (bsd:u / bsd:s) and sfdnsres service handlers, driven directly: IpcReq structs over host memory (guest
// addresses are host addresses) against an in-process TCP echo server and a UDP echo socket on 127.0.0.1; sfdnsres's
// answers are decoded the way the guest's SDK decodes them (libnx's resolver.c, _resolverDeserializeHostent /
// _resolverDeserializeAddrInfo). `make test-bsd`.
//
// The resolver is this file's stand-in (tests/host_netdb.h, sfdnsres.c's BSD_TEST_NO_HOST_NETDB): it knows localhost,
// 127.0.0.1 and "1027", so no name server is needed and the answers are the same on every machine.
//
// No guest thread runs: runtime/kernel.c is linked for g_rt_unwind and kernel_stop_threads (the reboot's step 1, which
// the reboot test drives), and tests/bsd_test_stubs.c stands in for the rest (so the core gate does nothing).
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "host_netdb.h"  // (the test's resolver stand-in: struct addrinfo and the EAI_* codes sfdnsres.c's answers carry)

#include "../runtime/hle.h"
#include "../runtime/ipc.h"

// bsd.c's and sfdnsres.c's handlers, called without a Service (only their names are ever logged).
typedef void (*BsdHandler)(Service *s, IpcReq *req, IpcResp *resp);
void test_bsd_u(Service *s, IpcReq *req, IpcResp *resp);
void test_bsd_s(Service *s, IpcReq *req, IpcResp *resp);
void test_sfdnsres(Service *s, IpcReq *req, IpcResp *resp);
extern volatile int g_rt_unwind;  // (kernel.c)
void kernel_stop_threads(void (*idle)(void));  // (kernel.c: a reboot's step 1, which the reboot test drives)

static int checks, failures;

static void check(int cond, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void check(int cond, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    checks++;
    fprintf(stdout, "%s ", cond ? "ok  " : "FAIL");
    vfprintf(stdout, fmt, ap);
    fputc('\n', stdout);
    if (!cond) failures++;
    va_end(ap);
}

// ------------------------------------------------------------------ one IPC request
// The guest's pollfd {int fd; short events, revents} (Ryujinx PollEventData). Select's timeout is libnx's
// BsdSelectTimeval, built where it is used: FreeBSD's timeval {s64 sec, s64 usec} and is_null.
typedef struct __attribute__((packed)) {
    int32_t fd;
    int16_t events, revents;
} GPoll;

typedef struct {
    uint8_t raw[0x100];  // the command's data
    uint8_t data[0x200]; // the response's data
    IpcReq req;
    IpcResp resp;
} Call;

static void call_init(Call *c, uint32_t cmd) {
    memset(c, 0, sizeof *c);
    c->req.cmd = cmd;
    c->req.data = c->raw;
}

static void in32(Call *c, int32_t v) { memcpy(c->raw + c->req.data_size, &v, 4), c->req.data_size += 4; }

static void in64(Call *c, uint64_t v) { memcpy(c->raw + c->req.data_size, &v, 8), c->req.data_size += 8; }

static void in_bytes(Call *c, const void *p, size_t n) {
    memcpy(c->raw + c->req.data_size, p, n);
    c->req.data_size += (uint32_t)n;
}

// A buffer in host memory: in (a/x: the command's input) or out (b/c: what it answers into).
static void buf(Call *c, void *mem, uint64_t size, bool is_out) {
    if (is_out) {
        IpcBuf *b = &c->req.b[c->req.nb++];
        b->addr = (uint64_t)(uintptr_t)mem, b->size = size;
    } else {
        IpcBuf *a = &c->req.a[c->req.na++];
        a->addr = (uint64_t)(uintptr_t)mem, a->size = size;
    }
}

static void call_run(Call *c, BsdHandler h) {
    memset(&c->resp, 0, sizeof c->resp);
    h(NULL, &c->req, &c->resp);
    memcpy(c->data, c->resp.data, c->resp.data_size < sizeof c->data ? c->resp.data_size : sizeof c->data);
}

static int32_t out_i32(Call *c, int off) {
    int32_t v;
    memcpy(&v, c->data + off, 4);
    return v;
}

static uint32_t out_u32(Call *c, int off) {
    uint32_t v;
    memcpy(&v, c->data + off, 4);
    return v;
}

typedef struct {
    int32_t ret;
    uint32_t errno_;
    uint32_t result;
} Ret;

static Ret run(Call *c, BsdHandler h) {
    call_run(c, h);
    Ret r = {out_i32(c, 0), out_u32(c, 4), c->resp.result};
    return r;
}

// The plain socket commands: (fd) or (fd, v)
static Ret by_fd(BsdHandler h, uint32_t cmd, int32_t fd, int32_t v, bool has_v) {
    Call c;
    call_init(&c, cmd);
    in32(&c, fd);
    if (has_v) in32(&c, v);
    return run(&c, h);
}

// ------------------------------------------------------------------ the guest's numbers (services/bsd.c, sfdnsres.c)
enum {
    AF_INET_G = 2, AF_INET6_G = 28, SOCK_STREAM_G = 1, SOCK_DGRAM_G = 2, SOL_SOCKET_G = 0xFFFF, SO_REUSEADDR_G = 4,
    SO_TYPE_G = 0x1008, SO_ERROR_G = 0x1007, IPPROTO_TCP_G = 6, TCP_NODELAY_G = 1,
};
enum { E_BADF = 9, E_AGAIN = 11, E_OPNOTSUPP = 95, E_AFNOSUPPORT = 97, E_NOTCONN = 107, E_CONNREFUSED = 111, E_INPROGRESS = 115 };
enum { G_POLLIN = 1, G_POLLOUT = 4 };  // (the host's POLLIN / POLLOUT are macros: the guest's numbers here)
enum { F_GETFL = 3, F_SETFL = 4, O_NONBLOCK_G = 0x800 };
enum { FIONREAD_G = 0x4004667F, FIONBIO_G = 0x8004667E };

typedef struct __attribute__((packed)) {  // the guest's sockaddr_in (FreeBSD: sin_len, sin_family, sin_port in network order)
    uint8_t len, family;
    uint16_t port;
    uint8_t addr[4];
    uint8_t zero[8];
} GSockAddr;

// FreeBSD's fd_set: 1024 bits (the shape libnx sends for Select's sets).
#define G_FD_SET_WORDS 32

// The network-order u16 the guest's sin_port holds, as the port number ("ntohs" as the test's own, since port is ours).
static uint16_t port_of_sockaddr(uint16_t net_order) { return (uint16_t)((net_order >> 8) | (net_order << 8)); }

// The guest's sockaddr_in for an address as it reads (0x7F000001 is 127.0.0.1) and a host port number.
static void gsockaddr(GSockAddr *g, uint32_t ipv4, uint16_t port) {
    memset(g, 0, sizeof *g);
    g->len = 16, g->family = AF_INET_G;
    g->port = (uint16_t)((port >> 8) | (port << 8));  // network order, as the SDK stores it
    g->addr[0] = (uint8_t)(ipv4 >> 24), g->addr[1] = (uint8_t)(ipv4 >> 16), g->addr[2] = (uint8_t)(ipv4 >> 8),
    g->addr[3] = (uint8_t)ipv4;
}

// Socket / SocketExempt: (domain, type, protocol)
static Ret sock_new(BsdHandler h, uint32_t cmd, int32_t domain, int32_t type) {
    Call c;
    call_init(&c, cmd);
    in32(&c, domain), in32(&c, type), in32(&c, 0);
    return run(&c, h);
}

// Connect / Bind: (fd) with the address in.
static Ret sock_addr(BsdHandler h, uint32_t cmd, int32_t fd, const GSockAddr *a) {
    Call c;
    call_init(&c, cmd);
    in32(&c, fd);
    buf(&c, (void *)a, sizeof *a, false);
    return run(&c, h);
}

// SetSockOpt: (fd, level, name) with the value in.
static Ret setsockopt_g(BsdHandler h, int32_t fd, int32_t level, int32_t name, int32_t value) {
    Call c;
    call_init(&c, 21);
    in32(&c, fd), in32(&c, level), in32(&c, name);
    buf(&c, &value, 4, false);
    return run(&c, h);
}

// GetSockOpt: (fd, level, name), the value out.
static Ret getsockopt_g(BsdHandler h, int32_t fd, int32_t level, int32_t name, int32_t *value) {
    Call c;
    call_init(&c, 17);
    in32(&c, fd), in32(&c, level), in32(&c, name);
    buf(&c, value, 4, true);
    return run(&c, h);
}

// Send / SendTo / Write: (fd, flags) with the data (and an address for SendTo) in.
static Ret send_g(BsdHandler h, uint32_t cmd, int32_t fd, const void *data, size_t n, const GSockAddr *to) {
    Call c;
    call_init(&c, cmd);
    in32(&c, fd), in32(&c, 0);
    buf(&c, (void *)data, n, false);
    if (to) buf(&c, (void *)to, sizeof *to, false);
    return run(&c, h);
}

// Recv / Read: (fd, flags), the data out.
static Ret recv_g(BsdHandler h, uint32_t cmd, int32_t fd, void *data, size_t n) {
    Call c;
    call_init(&c, cmd);
    in32(&c, fd), in32(&c, 0);
    buf(&c, data, n, true);
    return run(&c, h);
}

// RecvFrom: (fd, flags), the data and the sender's address out -> (ret, errno, addrlen).
typedef struct {
    Ret ret;
    GSockAddr from;
    uint32_t addrlen;
} RecvFromRet;

static RecvFromRet recvfrom_g(BsdHandler h, int32_t fd, void *data, size_t n) {
    Call c;
    call_init(&c, 9);
    in32(&c, fd), in32(&c, 0);
    buf(&c, data, n, true);
    RecvFromRet r;
    memset(&r, 0, sizeof r);
    buf(&c, &r.from, sizeof r.from, true);
    call_run(&c, h);
    r.ret.ret = out_i32(&c, 0), r.ret.errno_ = out_u32(&c, 4), r.addrlen = out_u32(&c, 8), r.ret.result = c.resp.result;
    return r;
}

// Accept: (fd), the peer's address out -> (ret, errno, addrlen).
static RecvFromRet accept_g(BsdHandler h, int32_t fd) {
    Call c;
    call_init(&c, 12);
    in32(&c, fd);
    RecvFromRet r;
    memset(&r, 0, sizeof r);
    buf(&c, &r.from, sizeof r.from, true);
    call_run(&c, h);
    r.ret.ret = out_i32(&c, 0), r.ret.errno_ = out_u32(&c, 4), r.addrlen = out_u32(&c, 8), r.ret.result = c.resp.result;
    return r;
}

// GetSockName / GetPeerName: (fd), the address out -> (ret, errno, addrlen).
static RecvFromRet name_g(BsdHandler h, uint32_t cmd, int32_t fd) {
    Call c;
    call_init(&c, cmd);
    in32(&c, fd);
    RecvFromRet r;
    memset(&r, 0, sizeof r);
    buf(&c, &r.from, sizeof r.from, true);
    call_run(&c, h);
    r.ret.ret = out_i32(&c, 0), r.ret.errno_ = out_u32(&c, 4), r.addrlen = out_u32(&c, 8), r.ret.result = c.resp.result;
    return r;
}

// Poll: (nfds, timeout ms) with the fds in and out (libnx sends the same memory twice).
static Ret poll_g(BsdHandler h, GPoll *fds, int nfds, int timeout_ms) {
    Call c;
    call_init(&c, 6);
    in32(&c, nfds), in32(&c, timeout_ms);
    buf(&c, fds, (uint64_t)nfds * sizeof *fds, false);
    buf(&c, fds, (uint64_t)nfds * sizeof *fds, true);
    return run(&c, h);
}

// Select: (nfds, timeout ms) with one set in and out (libnx's six buffers: three in, the same three out).
static Ret select_g(BsdHandler h, int32_t fd, int32_t timeout_ms) {
    Call c;
    call_init(&c, 5);
    in32(&c, fd + 1);
    int64_t sec = timeout_ms / 1000, usec = (timeout_ms % 1000) * 1000;
    uint8_t tv[17] = {0};
    memcpy(tv, &sec, 8), memcpy(tv + 8, &usec, 8);
    in_bytes(&c, tv, sizeof tv);
    uint32_t set[G_FD_SET_WORDS];
    memset(set, 0, sizeof set);
    set[fd / 32] = 1u << (fd % 32);
    buf(&c, set, sizeof set, false);
    buf(&c, set, sizeof set, true);
    return run(&c, h);
}

// Fcntl: (fd, cmd, arg) -> (ret, errno)
static Ret fcntl_g(BsdHandler h, int32_t fd, int32_t cmd, int32_t arg) {
    Call c;
    call_init(&c, 20);
    in32(&c, fd), in32(&c, cmd), in32(&c, arg);
    return run(&c, h);
}

// Ioctl: (fd, request, bufcount) with the value in or out -> (ret, errno); *value for FIONREAD.
static Ret ioctl_g(BsdHandler h, int32_t fd, uint32_t request, int32_t *value) {
    Call c;
    call_init(&c, 19);
    in32(&c, fd), in32(&c, (int32_t)request), in32(&c, 1);
    if (request == FIONREAD_G) buf(&c, value, 4, true);
    else buf(&c, value, 4, false);
    return run(&c, h);
}

// ------------------------------------------------------------------ the resolver stand-in (tests/host_netdb.h)
// sfdnsres.c is compiled with BSD_TEST_NO_HOST_NETDB for this test: these are what it calls instead of the host's
// resolver. They know localhost (127.0.0.1), 127.0.0.1 and "1027"; everything else doesn't resolve (EAI_NONAME), so the
// test needs no name server and answers the same on every machine.
static struct sockaddr_in g_shim_addr;  // the one address the answers carry (filled in by probe_localhost)

int host_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res) {
    *res = NULL;
    if (hints && hints->ai_family == AF_INET6) return EAI_FAMILY;
    if (!node || strcmp(node, "localhost")) return EAI_NONAME;
    if (service) {
        if (strcmp(service, "1027") && strcmp(service, "http") && strcmp(service, "80")) return EAI_SERVICE;
    }
    struct addrinfo *ai = calloc(1, sizeof *ai);
    struct sockaddr_in *sa = calloc(1, sizeof *sa);
    *sa = g_shim_addr;
    if (service) sa->sin_port = htons((uint16_t)(!strcmp(service, "http") || !strcmp(service, "80") ? 80 : 1027));
    ai->ai_family = AF_INET;
    ai->ai_socktype = hints ? hints->ai_socktype : SOCK_STREAM;
    ai->ai_addr = (struct sockaddr *)sa;
    ai->ai_addrlen = sizeof *sa;
    *res = ai;
    return 0;
}

void host_freeaddrinfo(struct addrinfo *res) {
    while (res) {
        struct addrinfo *next = res->ai_next;
        free(res->ai_addr);
        free(res->ai_canonname);
        free(res);
        res = next;
    }
}

int host_getnameinfo(const struct sockaddr *sa, unsigned salen, char *host, unsigned hostlen, char *serv, unsigned servlen,
                     int flags) {
    (void)salen;
    if (!sa) return EAI_FAIL;
    const struct sockaddr_in *in = (const struct sockaddr_in *)sa;
    if (in->sin_family != AF_INET) return EAI_FAMILY;
    if (flags & NI_NUMERICHOST) {
        if (host && hostlen) snprintf(host, hostlen, "%u.%u.%u.%u", in->sin_addr.s_addr & 0xFF, (in->sin_addr.s_addr >> 8) & 0xFF,
                                      (in->sin_addr.s_addr >> 16) & 0xFF, (in->sin_addr.s_addr >> 24) & 0xFF);
    } else if (host && hostlen) {
        if (in->sin_addr.s_addr != htonl(0x7F000001u)) return EAI_NONAME;  // (NI_NAMEREQD, or no name here)
        snprintf(host, hostlen, "localhost");
    }
    if (serv && servlen) snprintf(serv, servlen, "%u", (unsigned)ntohs(in->sin_port));
    return 0;
}

struct servent *host_getservbyname(const char *name, const char *proto) {
    (void)proto;
    static struct servent se = {"http", NULL, 0, "tcp"};
    if (strcmp(name, "http")) return NULL;
    se.s_port = htons(80);
    return &se;
}

// ------------------------------------------------------------------ host servers
typedef struct {
    int fd;
    struct sockaddr_in addr;
} Server;

static int host_listen(Server *s, int type) {
    s->fd = socket(AF_INET, type, 0);
    if (s->fd < 0) return -1;
    int one = 1;
    setsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&s->addr, 0, sizeof s->addr);
    s->addr.sin_family = AF_INET;
    s->addr.sin_addr.s_addr = htonl(0x7F000001u);
    socklen_t len = sizeof s->addr;
    if (bind(s->fd, (struct sockaddr *)&s->addr, sizeof s->addr) < 0 ||
        getsockname(s->fd, (struct sockaddr *)&s->addr, &len) < 0)
        return -1;
    if (type == SOCK_STREAM && listen(s->fd, 8) < 0) return -1;
    return 0;
}

static uint16_t port_of(const Server *s) { return ntohs(s->addr.sin_port); }

// g_shim_addr: a real socket bound to 127.0.0.1:0 tells what getsockname reports for loopback on this host, which is
// what sfdnsres's hostent / addrinfo answers carry then.
static void probe_localhost(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(0x7F000001u);
    socklen_t len = sizeof a;
    if (fd >= 0 && bind(fd, (struct sockaddr *)&a, sizeof a) == 0 && getsockname(fd, (struct sockaddr *)&a, &len) == 0) {
        g_shim_addr = a;
        close(fd);
        return;
    }
    if (fd >= 0) close(fd);
    memset(&g_shim_addr, 0, sizeof g_shim_addr);
    g_shim_addr.sin_family = AF_INET;
    g_shim_addr.sin_addr.s_addr = htonl(0x7F000001u);
}

typedef struct {
    int listen;       // TCP: the listening socket
    volatile int stop;  // UDP: the thread ends
} Echo;

static void *tcp_echo(void *p) {
    Echo *e = p;
    int c = accept(e->listen, NULL, NULL);
    if (c < 0) return NULL;
    char buf[256];
    ssize_t n;
    while ((n = recv(c, buf, sizeof buf, 0)) > 0)
        if (send(c, buf, (size_t)n, 0) < 0) break;
    close(c);
    return NULL;
}

static void *udp_echo(void *p) {
    Echo *e = p;
    char buf[256];
    struct pollfd f = {e->listen, POLLIN, 0};
    while (!e->stop && poll(&f, 1, 20) >= 0) {
        if (!(f.revents & POLLIN)) continue;
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        ssize_t n = recvfrom(e->listen, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
        if (n > 0) sendto(e->listen, buf, (size_t)n, 0, (struct sockaddr *)&from, fl);
    }
    return NULL;
}

// ------------------------------------------------------------------ tests
static void test_misc(BsdHandler h, bool privileged) {
    // RegisterClient: LibraryConfigData (0x20), pid, transfer memory size, a copy handle and the pid -> 4 bytes.
    Call c;
    call_init(&c, 0);
    uint32_t config[8] = {1, 0x8000, 0x10000, 0x40000, 0x40000, 0x2400, 0xA500, 4};
    in_bytes(&c, config, sizeof config);
    in64(&c, 0);
    in64(&c, 0x98000);
    c.req.pid = 0x1234;
    Ret r = run(&c, h);
    check(r.errno_ == 0 && c.resp.data_size == 4, "RegisterClient: %d/%u, %u bytes", r.ret, r.errno_, c.resp.data_size);

    r = by_fd(h, 1, 0x1234, 0, false);  // StartMonitoring(pid)
    check(r.ret == 0 && r.errno_ == 0, "StartMonitoring: %d/%u", r.ret, r.errno_);

    r = by_fd(h, 99, 0, 0, false);
    check(r.ret == -1 && r.errno_ == E_OPNOTSUPP, "unknown command 99: %d/%u (EOPNOTSUPP 95)", r.ret, r.errno_);

    r = sock_new(h, 2, AF_INET6_G, SOCK_STREAM_G);
    check(r.ret == -1 && r.errno_ == E_AFNOSUPPORT, "Socket(AF_INET6): %d/%u (EAFNOSUPPORT 97)", r.ret, r.errno_);

    r = by_fd(h, 26, 77, 0, false);
    check(r.ret == -1 && r.errno_ == E_BADF, "Close(77): %d/%u (EBADF 9)", r.ret, r.errno_);
    r = by_fd(h, 8, 77, 0, false);
    check(r.ret == -1 && r.errno_ == E_BADF, "Recv(77): %d/%u (EBADF 9)", r.ret, r.errno_);

    // Select with nothing to wait for: (nfds 0, a timeout of 0 - not NULL) -> 0. (Its sets are type 0x22 in and out:
    // the same memory. The timeout is libnx's BsdSelectTimeval: FreeBSD's timeval {s64 sec, s64 usec} and is_null.)
    Call sl;
    call_init(&sl, 5);
    in32(&sl, 0);
    uint8_t tv[17] = {0};  // sec 0, usec 0, is_null 0 (a real 0 timeout)
    in_bytes(&sl, tv, sizeof tv);
    r = run(&sl, h);
    check(r.ret == 0 && r.errno_ == 0, "Select(0, 0s): %d/%u", r.ret, r.errno_);
    tv[16] = 1;  // is_null: no timeout
    Call sl2;
    call_init(&sl2, 5);
    in32(&sl2, 0);
    in_bytes(&sl2, tv, sizeof tv);
    r = run(&sl2, h);
    check(r.ret == 0 && r.errno_ == 0, "Select(0, NULL): %d/%u (nothing to wait for)", r.ret, r.errno_);
    uint8_t tve[17] = {0};
    tve[8] = 5;  // usec 5 with sec 0: a 5 us timeout
    Call sl3;
    call_init(&sl3, 5);
    in32(&sl3, 0);
    in_bytes(&sl3, tve, sizeof tve);
    r = run(&sl3, h);
    check(r.ret == 0 && r.errno_ == 0, "Select(0, 5us): %d/%u", r.ret, r.errno_);

    // DuplicateSocket: bsd:s has it (two fds, one socket), bsd:u answers ENOENT (2)
    r = sock_new(h, 2, AF_INET_G, SOCK_STREAM_G);
    int fd = r.ret;
    Call dup;
    call_init(&dup, 27);
    in32(&dup, fd), in32(&dup, 0);
    in64(&dup, 0);
    r = run(&dup, h);
    if (privileged) {
        int fd2 = r.ret;
        check(fd2 >= 0 && fd2 != fd && r.errno_ == 0, "DuplicateSocket (bsd:s): fd %d from %d", fd2, fd);
        check(by_fd(h, 26, fd, 0, false).ret == 0 && by_fd(h, 26, fd2, 0, false).ret == 0, "close both duplicates");
    } else {
        check(r.ret == -1 && r.errno_ == 2, "DuplicateSocket (bsd:u): %d/%u (ENOENT 2)", r.ret, r.errno_);
        by_fd(h, 26, fd, 0, false);
    }

    // GetSockOpt(SO_TYPE) before connecting; SocketExempt's socket is shut at once
    r = sock_new(h, 3, AF_INET_G, SOCK_DGRAM_G);
    int32_t type = -1;
    Ret g = getsockopt_g(h, r.ret, SOL_SOCKET_G, SO_TYPE_G, &type);
    check(r.ret >= 0 && g.ret == 0 && type == SOCK_DGRAM_G, "SocketExempt + GetSockOpt(SO_TYPE): %d, type %d", r.ret, type);
    by_fd(h, 26, r.ret, 0, false);
}

static void test_tcp(BsdHandler h, Server *srv) {
    Echo echo = {srv->fd, 0};
    pthread_t th;
    pthread_create(&th, NULL, tcp_echo, &echo);

    Ret r = sock_new(h, 2, AF_INET_G, SOCK_STREAM_G);
    int fd = r.ret;
    check(fd >= 0 && r.errno_ == 0, "Socket(AF_INET, SOCK_STREAM, 0): fd %d", fd);

    r = fcntl_g(h, fd, F_GETFL, 0);
    check(r.ret == 0 && r.errno_ == 0, "Fcntl(F_GETFL) of a blocking socket: %d", r.ret);
    r = fcntl_g(h, fd, 99, 0);
    check(r.ret == -1 && r.errno_ == E_OPNOTSUPP, "Fcntl(99): %d/%u (EOPNOTSUPP 95)", r.ret, r.errno_);

    r = setsockopt_g(h, fd, SOL_SOCKET_G, SO_REUSEADDR_G, 1);
    check(r.ret == 0 && r.errno_ == 0, "SetSockOpt(SOL_SOCKET 0xFFFF, SO_REUSEADDR 4): %d/%u", r.ret, r.errno_);
    r = setsockopt_g(h, fd, IPPROTO_TCP_G, TCP_NODELAY_G, 1);
    check(r.ret == 0 && r.errno_ == 0, "SetSockOpt(IPPROTO_TCP, TCP_NODELAY): %d/%u", r.ret, r.errno_);

    GSockAddr a;
    gsockaddr(&a, 0x7F000001u, port_of(srv));
    r = sock_addr(h, 14, fd, &a);
    check(r.ret == 0 && r.errno_ == 0, "Connect 127.0.0.1:%u (blocking): %d/%u", port_of(srv), r.ret, r.errno_);

    RecvFromRet n = name_g(h, 16, fd);
    check(n.ret.ret == 0 && n.addrlen == 16 && n.from.len == 16 && n.from.family == AF_INET_G && port_of_sockaddr(n.from.port) != 0 &&
              !memcmp(n.from.addr, "\x7f\0\0\x01", 4),
          "GetSockName: %d/%u, %u.%u.%u.%u:%u, len %u", n.ret.ret, n.ret.errno_, n.from.addr[0], n.from.addr[1],
          n.from.addr[2], n.from.addr[3], port_of_sockaddr(n.from.port), n.addrlen);
    n = name_g(h, 15, fd);
    check(n.ret.ret == 0 && port_of_sockaddr(n.from.port) == port_of(srv), "GetPeerName: port %u", port_of_sockaddr(n.from.port));

    const char *msg = "hello from the guest";
    r = send_g(h, 10, fd, msg, strlen(msg), NULL);
    check(r.ret == (int32_t)strlen(msg) && r.errno_ == 0, "Send: %d/%u", r.ret, r.errno_);

    // Ioctl(FIONREAD) with the answer on its way, or there: the message's length at most (the echo sends it back whole)
    int32_t avail = -1;
    Ret fr = ioctl_g(h, fd, FIONREAD_G, &avail);
    check(fr.ret == 0 && fr.errno_ == 0 && avail <= (int32_t)strlen(msg),
          "Ioctl(FIONREAD) after Send: %d/%u, %d bytes waiting", fr.ret, fr.errno_, avail);

    // Poll: the echo is on its way, so 0 ms may find nothing (0, revents 0) - or it already there (1, POLLIN)
    GPoll p = {fd, G_POLLIN, 0x7FFF};
    r = poll_g(h, &p, 1, 0);
    check((r.ret == 0 && p.revents == 0) || (r.ret == 1 && p.revents == G_POLLIN),
          "Poll(0 ms) for the echo: %d, revents %#x", r.ret, p.revents);

    char got[64] = {0};
    r = recv_g(h, 8, fd, got, sizeof got);
    check(r.ret == (int32_t)strlen(msg) && !memcmp(got, msg, strlen(msg)) && r.errno_ == 0, "Recv: %d, \"%.*s\"", r.ret,
          r.ret > 0 ? r.ret : 0, got);

    // Select: the write set is ready at once, the read set isn't (nothing was sent since) - and a set bit for an fd
    // that isn't one of the client's is EBADF, as select(2) says
    Call sw;
    call_init(&sw, 5);
    in32(&sw, fd + 1);
    uint8_t tvw[17] = {0};
    in_bytes(&sw, tvw, sizeof tvw);
    uint32_t wset[G_FD_SET_WORDS] = {0};
    wset[fd / 32] = 1u << (fd % 32);
    // Select's sets: an empty read set, then this fd in the write set (libnx sends read, write, except; a NULL set is
    // a zero-sized buffer). A ready write set sets its bit in the write answer.
    buf(&sw, NULL, 0, false);
    buf(&sw, wset, sizeof wset, false);
    buf(&sw, NULL, 0, false);
    buf(&sw, wset, sizeof wset, true);
    r = run(&sw, h);
    check(r.ret == 0 && r.errno_ == 0 && !(wset[fd / 32] & (1u << (fd % 32))), "Select(%d) write set, 0 ms: %d/%u, bit %d", fd,
          r.ret, r.errno_, (wset[fd / 32] >> (fd % 32)) & 1);
    Call se;
    call_init(&se, 5);
    in32(&se, 120);
    uint8_t tv0[17] = {0};
    in_bytes(&se, tv0, sizeof tv0);
    uint32_t sets[G_FD_SET_WORDS] = {0};
    sets[100 / 32] = 1u << (100 % 32);
    buf(&se, sets, sizeof sets, false);
    Ret sr = run(&se, h);
    check(sr.ret == -1 && sr.errno_ == E_BADF, "Select with fd 100 in the read set: %d/%u (EBADF 9)", sr.ret, sr.errno_);
    (void)select_g;  // (the helper above builds the read set form; the two calls here spell their sets out)

    // Write / Read (no flags)
    r = send_g(h, 24, fd, "write", 5, NULL);
    memset(got, 0, sizeof got);
    Ret rd = recv_g(h, 25, fd, got, sizeof got);
    check(r.ret == 5 && rd.ret == 5 && !memcmp(got, "write", 5), "Write / Read: %d / %d, \"%.*s\"", r.ret, rd.ret,
          rd.ret > 0 ? rd.ret : 0, got);

    // Ioctl FIONREAD: nothing waiting now; FIONBIO 0 then 1, which the guest sees through F_GETFL
    avail = -1;
    r = ioctl_g(h, fd, FIONREAD_G, &avail);
    check(r.ret == 0 && r.errno_ == 0 && avail == 0, "Ioctl(FIONREAD) with nothing waiting: %d/%u, %d bytes", r.ret,
          r.errno_, avail);
    int32_t zero = 0;
    r = ioctl_g(h, fd, FIONBIO_G, &zero);
    Ret fl = fcntl_g(h, fd, F_GETFL, 0);
    check(r.ret == 0 && fl.ret == 0, "Ioctl(FIONBIO 0): %d, then F_GETFL %d (0)", r.ret, fl.ret);
    r = ioctl_g(h, fd, 0x1234, &zero);  // (a request the console doesn't have)
    check(r.ret == -1 && r.errno_ == E_OPNOTSUPP, "Ioctl(0x1234): %d/%u (EOPNOTSUPP 95)", r.ret, r.errno_);

    r = by_fd(h, 26, fd, 0, false);
    check(r.ret == 0 && r.errno_ == 0, "Close: %d/%u", r.ret, r.errno_);
    r = by_fd(h, 26, fd, 0, false);
    check(r.ret == -1 && r.errno_ == E_BADF, "Close again: %d/%u (EBADF 9)", r.ret, r.errno_);
    pthread_join(th, NULL);
}

// The peer sends its last bytes and closes: Recv reads them, then the connection's end is 0 (EOF), as on the Switch.
static void test_peer_close(BsdHandler h) {
    Server one;
    host_listen(&one, SOCK_STREAM);
    Ret r = sock_new(h, 2, AF_INET_G, SOCK_STREAM_G);
    int fd = r.ret;
    GSockAddr a;
    gsockaddr(&a, 0x7F000001u, port_of(&one));
    r = sock_addr(h, 14, fd, &a);
    check(r.ret == 0, "Connect to the one-shot server: %d", r.ret);
    int peer = accept(one.fd, NULL, NULL);
    send(peer, "bye", 3, 0);
    close(peer);
    close(one.fd);
    char buf[16];
    r = recv_g(h, 8, fd, buf, sizeof buf);
    check(r.ret == 3 && !memcmp(buf, "bye", 3), "Recv before the close: %d, \"%.*s\"", r.ret, r.ret > 0 ? r.ret : 0, buf);
    r = recv_g(h, 8, fd, buf, sizeof buf);
    check(r.ret == 0 && r.errno_ == 0, "Recv on a closed peer: %d/%u (EOF)", r.ret, r.errno_);
    by_fd(h, 26, fd, 0, false);
}

// A non-blocking connect: EINPROGRESS, Poll says writable, SO_ERROR 0; then a Recv with nothing there is EAGAIN.
static void test_nonblock_connect(BsdHandler h, Server *srv) {
    Echo echo = {srv->fd, 0};
    pthread_t th;
    pthread_create(&th, NULL, tcp_echo, &echo);
    Ret r = sock_new(h, 2, AF_INET_G, SOCK_STREAM_G);
    int fd = r.ret;
    r = fcntl_g(h, fd, F_SETFL, O_NONBLOCK_G);
    check(r.ret == 0 && r.errno_ == 0, "Fcntl(F_SETFL, O_NONBLOCK 0x800): %d/%u", r.ret, r.errno_);
    r = fcntl_g(h, fd, F_GETFL, 0);
    check(r.ret == O_NONBLOCK_G, "Fcntl(F_GETFL): %#x (0x800)", r.ret);
    int32_t type = 0;
    r = getsockopt_g(h, fd, SOL_SOCKET_G, SO_TYPE_G, &type);
    check(r.ret == 0 && type == SOCK_STREAM_G, "GetSockOpt(SO_TYPE): %d", type);

    GSockAddr a;
    gsockaddr(&a, 0x7F000001u, port_of(srv));
    r = sock_addr(h, 14, fd, &a);
    check((r.ret == 0 && r.errno_ == 0) || (r.ret == -1 && r.errno_ == E_INPROGRESS),
          "Connect (non-blocking): %d/%u (0 or EINPROGRESS 115)", r.ret, r.errno_);
    if (r.errno_ == E_INPROGRESS) {
        GPoll p = {fd, G_POLLOUT, 0};
        r = poll_g(h, &p, 1, 2000);
        check(r.ret == 1 && (p.revents & G_POLLOUT), "Poll(writes) until the connect finishes: %d, revents %#x", r.ret,
              p.revents);
        int32_t err = -1;
        r = getsockopt_g(h, fd, SOL_SOCKET_G, SO_ERROR_G, &err);
        check(r.ret == 0 && err == 0, "GetSockOpt(SO_ERROR 0x1007) after it: %d, error %d", r.ret, err);
    }
    char buf[16];
    r = recv_g(h, 8, fd, buf, sizeof buf);
    check(r.ret == -1 && r.errno_ == E_AGAIN, "Recv (non-blocking, nothing there): %d/%u (EAGAIN 11)", r.ret, r.errno_);
    r = send_g(h, 10, fd, "hi", 2, NULL);
    check(r.ret == 2, "Send on it: %d", r.ret);
    GPoll p = {fd, G_POLLIN, 0};
    r = poll_g(h, &p, 1, 2000);
    r = recv_g(h, 8, fd, buf, sizeof buf);
    check(r.ret == 2 && !memcmp(buf, "hi", 2), "Recv of the echo: %d, \"%.*s\"", r.ret, r.ret > 0 ? r.ret : 0, buf);
    by_fd(h, 26, fd, 0, false);
    pthread_join(th, NULL);
}

// A port nobody listens on: the host's RST is the guest's ECONNREFUSED (111).
static void test_refused(BsdHandler h) {
    Server s;
    host_listen(&s, SOCK_STREAM);
    uint16_t port = port_of(&s);
    close(s.fd);  // (the port is free now)
    Ret r = sock_new(h, 2, AF_INET_G, SOCK_STREAM_G);
    int fd = r.ret;
    GSockAddr a;
    gsockaddr(&a, 0x7F000001u, port);
    r = sock_addr(h, 14, fd, &a);
    check(r.ret == -1 && r.errno_ == E_CONNREFUSED, "Connect to a closed port: %d/%u (ECONNREFUSED 111)", r.ret, r.errno_);
    by_fd(h, 26, fd, 0, false);
}

// UDP: Bind, SendTo the echo socket, Poll, RecvFrom with the sender's address.
static void test_udp(BsdHandler h, Server *srv) {
    Echo echo = {srv->fd, 0};
    pthread_t th;
    pthread_create(&th, NULL, udp_echo, &echo);
    Ret r = sock_new(h, 2, AF_INET_G, SOCK_DGRAM_G);
    int fd = r.ret;
    check(fd >= 0, "Socket(AF_INET, SOCK_DGRAM): fd %d", fd);

    char buf[64];
    RecvFromRet rf = recvfrom_g(h, fd, buf, sizeof buf);
    check(rf.ret.ret == -1 && rf.ret.errno_ == E_NOTCONN, "RecvFrom before Bind: %d/%u (ENOTCONN 107)", rf.ret.ret,
          rf.ret.errno_);

    GSockAddr any;
    gsockaddr(&any, 0, 0);
    r = sock_addr(h, 13, fd, &any);
    check(r.ret == 0 && r.errno_ == 0, "Bind 0.0.0.0:0: %d/%u", r.ret, r.errno_);
    RecvFromRet self = name_g(h, 16, fd);
    check(self.ret.ret == 0 && port_of_sockaddr(self.from.port) != 0, "GetSockName: port %u", port_of_sockaddr(self.from.port));

    const char *msg = "udp packet";
    GSockAddr dst;
    gsockaddr(&dst, 0x7F000001u, port_of(srv));
    r = send_g(h, 11, fd, msg, strlen(msg), &dst);
    check(r.ret == (int32_t)strlen(msg) && r.errno_ == 0, "SendTo: %d/%u", r.ret, r.errno_);

    GPoll p = {fd, G_POLLIN, 0};
    r = poll_g(h, &p, 1, 2000);
    check(r.ret == 1 && (p.revents & G_POLLIN), "Poll(reads) for the echo: %d, revents %#x", r.ret, p.revents);

    memset(buf, 0, sizeof buf);
    rf = recvfrom_g(h, fd, buf, sizeof buf);
    check(rf.ret.ret == (int32_t)strlen(msg) && !memcmp(buf, msg, strlen(msg)), "RecvFrom: %d, \"%.*s\"", rf.ret.ret,
          rf.ret.ret > 0 ? rf.ret.ret : 0, buf);
    check(rf.addrlen == 16 && rf.from.family == AF_INET_G && port_of_sockaddr(rf.from.port) == port_of(srv) &&
              !memcmp(rf.from.addr, "\x7f\0\0\x01", 4),
          "RecvFrom's sender: %u.%u.%u.%u:%u, len %u", rf.from.addr[0], rf.from.addr[1], rf.from.addr[2], rf.from.addr[3],
          port_of_sockaddr(rf.from.port), rf.addrlen);
    echo.stop = 1;
    by_fd(h, 26, fd, 0, false);
    pthread_join(th, NULL);
}

// bsd:u and bsd:s: the same command set (the differences: DuplicateSocket, privileges)
static void test_services_agree(void) {
    Ret a = sock_new(test_bsd_u, 2, AF_INET_G, SOCK_STREAM_G);
    Ret b = sock_new(test_bsd_s, 2, AF_INET_G, SOCK_STREAM_G);
    check(a.ret >= 0 && b.ret >= 0 && a.ret != b.ret, "bsd:u fd %d, bsd:s fd %d (one table)", a.ret, b.ret);
    by_fd(test_bsd_u, 26, a.ret, 0, false);
    by_fd(test_bsd_s, 26, b.ret, 0, false);
}

// A reboot while guest threads are blocked in the service's host calls. kernel_stop_threads (the runtime's step 1) sets
// g_rt_unwind, then runs the host-wait hooks - bsd_reboot_stop among them, which this build registered at startup - and
// so shuts and closes every host socket before it waits for the threads. A blocking Recv (the mod's receive thread,
// the hang this came from) and a blocking Accept must then answer with EOF / an error within a moment, not stay in the
// host kernel. The watchdog turns a call that never comes back into a failed run instead of a test that hangs.
typedef struct {
    int fd;
    int32_t ret;
    uint32_t errno_;
    double ms;  // how long the call took: the reboot starts 150 ms into it
} BlockedCall;

static double now_ms(void) { return (double)plat_now_ns() / 1e6; }

static void watchdog_fire(int sig) {  // (a signal handler: write and _Exit, nothing that takes a lock)
    (void)sig;
    static const char msg[] = "FAIL the reboot left a socket call blocked (watchdog)\n";
    (void)!write(1, msg, sizeof msg - 1);
    _Exit(1);
}

static void watchdog_ms(unsigned ms) {  // (SIGALRM: POSIX hosts only, which is all this test builds on)
    signal(SIGALRM, watchdog_fire);
    alarm((ms + 999) / 1000);
}

static void *blocked_recv_thread(void *p) {
    BlockedCall *b = p;
    char buf[64];
    double t0 = now_ms();
    Ret r = recv_g(test_bsd_u, 8, b->fd, buf, sizeof buf);
    b->ret = r.ret, b->errno_ = r.errno_;
    b->ms = now_ms() - t0;
    return NULL;
}

static void *blocked_accept_thread(void *p) {
    BlockedCall *b = p;
    double t0 = now_ms();
    RecvFromRet r = accept_g(test_bsd_s, b->fd);
    b->ret = r.ret.ret, b->errno_ = r.ret.errno_;
    b->ms = now_ms() - t0;
    return NULL;
}

static void test_reboot(Server *srv) {
    // A connected, blocking TCP socket with nothing to read: Recv waits in the host.
    Echo echo = {srv->fd, 0};
    pthread_t srv_th;
    pthread_create(&srv_th, NULL, tcp_echo, &echo);
    Ret r = sock_new(test_bsd_u, 2, AF_INET_G, SOCK_STREAM_G);
    int rfd = r.ret;
    GSockAddr a;
    gsockaddr(&a, 0x7F000001u, port_of(srv));
    r = sock_addr(test_bsd_u, 14, rfd, &a);
    check(rfd >= 0 && r.ret == 0 && r.errno_ == 0, "a connected blocking socket for Recv: fd %d", rfd);

    // A blocking listener with no connection coming: Accept waits in the host.
    Ret l = sock_new(test_bsd_s, 2, AF_INET_G, SOCK_STREAM_G);
    int lfd = l.ret;
    GSockAddr any;
    gsockaddr(&any, 0, 0);
    Ret bnd = sock_addr(test_bsd_s, 13, lfd, &any);
    Ret li = by_fd(test_bsd_s, 18, lfd, 8, true);  // Listen(fd, backlog)
    check(lfd >= 0 && bnd.ret == 0 && li.ret == 0 && li.errno_ == 0, "a blocking listener for Accept: fd %d", lfd);

    BlockedCall recv_call = {rfd, 0, 0, 0}, accept_call = {lfd, 0, 0, 0};
    pthread_t recv_th, accept_th;
    watchdog_ms(5000);
    pthread_create(&recv_th, NULL, blocked_recv_thread, &recv_call);
    pthread_create(&accept_th, NULL, blocked_accept_thread, &accept_call);
    struct timespec ts = {0, 150 * 1000000L};
    nanosleep(&ts, NULL);  // (both are in their host call by now)

    uint64_t t0 = plat_now_ns();
    kernel_stop_threads(NULL);  // the reboot, step 1: g_rt_unwind, then the host waits that registered (bsd_reboot_stop)
    uint64_t stop_ms = (plat_now_ns() - t0) / 1000000ull;
    pthread_join(recv_th, NULL);
    pthread_join(accept_th, NULL);
    alarm(0);

    printf("[test] the reboot's stop took %llu ms; Recv: %d/%u after %.0f ms; Accept: %d/%u after %.0f ms\n",
           (unsigned long long)stop_ms, recv_call.ret, recv_call.errno_, recv_call.ms, accept_call.ret,
           accept_call.errno_, accept_call.ms);
    check(g_rt_unwind == 1, "the reboot set g_rt_unwind: %d", g_rt_unwind);
    check(recv_call.ms < 1000 && (recv_call.ret == 0 || (recv_call.ret < 0 && recv_call.errno_ != 0)),
          "the blocking Recv answered (EOF or an error) %.0f ms in: %d/%u", recv_call.ms, recv_call.ret,
          recv_call.errno_);
    check(accept_call.ms < 1000 && accept_call.ret < 0 && accept_call.errno_ != 0,
          "the blocking Accept answered (an error) %.0f ms in: %d/%u", accept_call.ms, accept_call.ret,
          accept_call.errno_);
    // The sockets are the table's no more: a call made after unwinding started answers at once, as the reboot's guest
    // threads' own calls do (bsd_handler runs bsd_reboot_stop again, then the command finds no fd).
    r = recv_g(test_bsd_u, 8, rfd, NULL, 0);
    check(r.ret == -1 && r.errno_ == E_BADF, "after the reboot the socket is gone: %d/%u (EBADF 9)", r.ret, r.errno_);
    r = sock_new(test_bsd_u, 2, AF_INET_G, SOCK_STREAM_G);
    check(r.ret == -1, "a socket made after unwinding started: %d/%u (refused)", r.ret, r.errno_);
    pthread_join(srv_th, NULL);
}

// ------------------------------------------------------------------ sfdnsres: the guest's decoding, as libnx's resolver.c does it
static uint32_t be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

typedef struct {
    char name[256];
    int naddr;
    uint32_t addr[8];  // as inet_ntop takes them (the SDK: s_addr = ntohl(the 4 bytes as a u32), so they're sent reversed)
} HostEnt;

static bool decode_hostent(const uint8_t *buf, size_t size, HostEnt *he) {
    size_t n = strnlen((const char *)buf, size);
    if (n >= size) return false;
    memcpy(he->name, buf, n + 1);
    const uint8_t *p = buf + n + 1;
    uint32_t nalias = be32(p);
    p += 4;
    for (uint32_t i = 0; i < nalias && (size_t)(p - buf) < size; i++) p += strlen((const char *)p) + 1;
    if ((size_t)(p - buf) + 4 > size) return false;
    uint16_t type = (uint16_t)((p[0] << 8) | p[1]), len = (uint16_t)((p[2] << 8) | p[3]);
    p += 4;
    if (type != AF_INET_G || len != 4 || (size_t)(p - buf) + 4 > size) return false;
    uint32_t count = be32(p);
    p += 4;
    if (count > 8 || (size_t)(p - buf) + 4 * count > size) return false;
    he->naddr = (int)count;
    for (uint32_t i = 0; i < count; i++, p += 4) {  // (sent byte-reversed: the SDK reads it with ntohl; network order here)
        uint8_t *a = (uint8_t *)&he->addr[i];
        a[0] = p[3], a[1] = p[2], a[2] = p[1], a[3] = p[0];
    }
    return true;
}

typedef struct {
    int n;
    uint32_t addr[8];
    uint16_t port[8];
} AddrInfos;

static bool decode_addrinfos(const uint8_t *buf, size_t size, AddrInfos *ai) {
    const uint8_t *p = buf;
    ai->n = 0;
    while ((size_t)(p - buf) + 4 <= size) {
        uint32_t magic = be32(p);
        if (!magic) return true;
        if ((size_t)(p - buf) + 24 > size || magic != 0xBEEFCAFEu) return false;
        uint32_t family = be32(p + 8), addrlen = be32(p + 20);
        p += 24;
        if ((size_t)(p - buf) + addrlen + 1 > size) return false;
        if (family == AF_INET_G && addrlen == 16) {
            uint16_t port;
            memcpy(&port, p + 2, 2);  // (sin_port: ntohs, as libnx reads it)
            if (ai->n < 8) {
                uint8_t *a = (uint8_t *)&ai->addr[ai->n];  // (the address is sent byte-reversed: libnx reads it with ntohl)
                a[0] = p[7], a[1] = p[6], a[2] = p[5], a[3] = p[4];
                ai->port[ai->n] = ntohs(port);
            }
            ai->n++;
        }
        p += addrlen ? addrlen : 4;
        p += strlen((const char *)p) + 1;
    }
    return false;
}

static void test_dns(void) {
    BsdHandler h = test_sfdnsres;
    uint8_t out[0x1000];
    HostEnt he;
    AddrInfos ai;

    // GetAddrInfo("localhost", "1027", no hints) -> (errno, ret, size) and the chain
    const char *node = "localhost", *service = "1027";
    Call c;
    call_init(&c, 6);
    in32(&c, 0), in32(&c, 0);
    in64(&c, 0);
    c.req.pid = 0x1234;
    c.req.a[0].addr = (uint64_t)(uintptr_t)node, c.req.a[0].size = strlen(node) + 1, c.req.na = 2;
    c.req.a[1].addr = (uint64_t)(uintptr_t)service, c.req.a[1].size = strlen(service) + 1;
    c.req.b[0].addr = (uint64_t)(uintptr_t)out, c.req.b[0].size = sizeof out, c.req.nb = 1;
    Ret r = run(&c, h);
    int32_t ret = out_i32(&c, 4);
    uint32_t size = out_u32(&c, 8);
    bool ok = ret == 0 && size && size <= sizeof out && decode_addrinfos(out, size, &ai) && ai.n >= 1;
    check(ok, "GetAddrInfo localhost 1027: errno %u, ret %d, %u bytes, %d entries", r.ret, ret, size, ok ? ai.n : -1);
    if (ok) {
        char ip[32];
        inet_ntop(AF_INET, &ai.addr[0], ip, sizeof ip);
        check(ai.addr[0] == htonl(0x7F000001u) && ai.port[0] == 1027, "  first entry: %s:%u", ip, ai.port[0]);
    }

    // GetHostByName("localhost") -> (h_errno, errno, size) and the hostent
    memset(out, 0, sizeof out);
    Call hn;
    call_init(&hn, 2);
    in32(&hn, 0), in32(&hn, 0);
    in64(&hn, 0);
    hn.req.pid = 0x1234;
    hn.req.a[0].addr = (uint64_t)(uintptr_t)node, hn.req.a[0].size = strlen(node) + 1, hn.req.na = 1;
    hn.req.b[0].addr = (uint64_t)(uintptr_t)out, hn.req.b[0].size = sizeof out, hn.req.nb = 1;
    run(&hn, h);
    int32_t h_errno_ = out_i32(&hn, 0), size2 = (int32_t)out_u32(&hn, 8);
    ok = h_errno_ == 0 && size2 > 0 && decode_hostent(out, (size_t)size2, &he) && he.naddr >= 1;
    check(ok, "GetHostByName localhost: h_errno %d, %d bytes, %d addresses", h_errno_, size2, ok ? he.naddr : -1);
    if (ok) {
        char ip[32];
        inet_ntop(AF_INET, &he.addr[0], ip, sizeof ip);
        check(he.addr[0] == htonl(0x7F000001u) && !strcmp(he.name, "localhost"), "  name \"%s\", %s", he.name, ip);
    }

    // GetHostByAddr(127.0.0.1) -> its name and address
    uint8_t lo[4] = {127, 0, 0, 1};
    memset(out, 0, sizeof out);
    Call ha;
    call_init(&ha, 3);
    in32(&ha, 4), in32(&ha, AF_INET_G), in32(&ha, 0), in32(&ha, 0);
    in64(&ha, 0);
    ha.req.a[0].addr = (uint64_t)(uintptr_t)lo, ha.req.a[0].size = 4, ha.req.na = 1;
    ha.req.b[0].addr = (uint64_t)(uintptr_t)out, ha.req.b[0].size = sizeof out, ha.req.nb = 1;
    run(&ha, h);
    ok = out_i32(&ha, 0) == 0 && decode_hostent(out, out_u32(&ha, 8), &he) && he.naddr >= 1;
    check(ok && he.addr[0] == htonl(0x7F000001u), "GetHostByAddr 127.0.0.1: h_errno %d, \"%s\"", out_i32(&ha, 0),
          ok ? he.name : "");

    // A name that doesn't resolve: HOST_NOT_FOUND (1), no data
    const char *bad = "no-such-host.invalid";
    memset(out, 0, sizeof out);
    Call hb;
    call_init(&hb, 2);
    in32(&hb, 0), in32(&hb, 0);
    in64(&hb, 0);
    hb.req.pid = 0x1234;
    hb.req.a[0].addr = (uint64_t)(uintptr_t)bad, hb.req.a[0].size = strlen(bad) + 1, hb.req.na = 1;
    hb.req.b[0].addr = (uint64_t)(uintptr_t)out, hb.req.b[0].size = sizeof out, hb.req.nb = 1;
    run(&hb, h);
    check(out_i32(&hb, 0) == 1 && out_u32(&hb, 8) == 0, "GetHostByName of an unknown name: h_errno %d, %u bytes",
          out_i32(&hb, 0), out_u32(&hb, 8));

    // The error texts (hstrerror / gai_strerror on the console)
    char text[0x80];
    int32_t one = 1, two = 2;
    Call es;
    call_init(&es, 4);
    in_bytes(&es, &one, 4);
    es.req.b[0].addr = (uint64_t)(uintptr_t)text, es.req.b[0].size = sizeof text, es.req.nb = 1;
    run(&es, h);
    check(!strcmp(text, "Unknown host"), "GetHostStringError(1): \"%s\"", text);
    Call gs;
    call_init(&gs, 5);
    in_bytes(&gs, &two, 4);
    gs.req.b[0].addr = (uint64_t)(uintptr_t)text, gs.req.b[0].size = sizeof text, gs.req.nb = 1;
    run(&gs, h);
    check(!strcmp(text, "Temporary failure in name resolution"), "GetGaiStringError(2): \"%s\"", text);

    // GetCancelHandle, CancelRequest, an unknown command
    Call ch;
    call_init(&ch, 8);
    in64(&ch, 0);
    ch.req.pid = 0x1234;
    run(&ch, h);
    check(ch.resp.data_size == 4 && out_u32(&ch, 0) == 0, "GetCancelHandle: %u", out_u32(&ch, 0));
    Call cr;
    call_init(&cr, 9);
    in32(&cr, 0), in32(&cr, 0);
    in64(&cr, 0);
    r = run(&cr, h);
    check(r.result == 0 && cr.resp.data_size == 0, "CancelRequest: result %x", r.result);
    Call un;
    call_init(&un, 77);
    call_run(&un, h);
    check(un.resp.data_size == 8 && out_i32(&un, 0) == 11 && out_i32(&un, 4) == E_OPNOTSUPP,
          "sfdnsres unknown command 77: (errno, ret) %d/%d", out_i32(&un, 0), out_i32(&un, 4));
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);  // (a send to a closed peer is EPIPE here, as it is EPIPE for the guest: MSG_NOSIGNAL)
#endif
    probe_localhost();
    Server tcp, udp;
    if (host_listen(&tcp, SOCK_STREAM) || host_listen(&udp, SOCK_DGRAM)) {
        perror("listen on 127.0.0.1");
        return 2;
    }
    printf("TCP echo server on 127.0.0.1:%u, UDP on 127.0.0.1:%u\n", port_of(&tcp), port_of(&udp));

    test_misc(test_bsd_u, false);
    test_misc(test_bsd_s, true);
    test_tcp(test_bsd_u, &tcp);
    test_peer_close(test_bsd_u);
    test_nonblock_connect(test_bsd_s, &tcp);
    test_refused(test_bsd_u);
    test_udp(test_bsd_s, &udp);
    test_services_agree();
    test_dns();
    test_reboot(&tcp);  // (last: it stops the guest threads' socket calls for good, as a reboot does)

    close(tcp.fd);
    close(udp.fd);
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
