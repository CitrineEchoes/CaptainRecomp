// The reboot while guest socket calls are blocked, on Windows: a blocking Recv and a blocking Accept sitting in the
// host must return within a moment when a reboot starts, not stay there for good. kernel_stop_threads (runtime/kernel.c,
// the reboot's step 1) sets g_rt_unwind and runs the host-wait hooks, bsd.c's bsd_reboot_stop among them, which shuts
// and closes every host socket: the connections answer EOF or an error and the threads reach the reboot's safe point.
// Without that, the reboot waits on those threads forever (the hang commit 0f74aa3 fixed on Linux).
//
// Windows-only on purpose: the host's sockets are Winsock's (SOCKET, closesocket, WSAStartup), and a blocked call is
// ended by the shutdown/close just as a Linux one is. `make test-win-native` builds and runs it on Windows natively
// (MSYS2 UCRT64 clang, the CI's windows-2022 runner) or, cross-built by MinGW, under Wine on a Linux host.
//
// The same runtime files as tests/bsd_test.c's rule (bsd.c, sfdnsres.c, kernel.c, tests/bsd_test_stubs.c), the same
// way: the service handlers are called directly with IpcReq structs over host memory (guest addresses are host
// addresses), and no guest thread ever runs - kernel.c is linked for g_rt_unwind and kernel_stop_threads. Only
// 127.0.0.1 is used, and the watchdog turns a call that never comes back into a failed run instead of a hung one.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/hle.h"
#include "../runtime/ipc.h"

// bsd.c's handlers, called without a Service (only their names are ever logged).
typedef void (*BsdHandler)(Service *s, IpcReq *req, IpcResp *resp);
void test_bsd_u(Service *s, IpcReq *req, IpcResp *resp);
void test_bsd_s(Service *s, IpcReq *req, IpcResp *resp);
extern volatile int g_rt_unwind;  // (kernel.c)
void kernel_stop_threads(void (*idle)(void));  // (kernel.c: a reboot's step 1, which this test drives)

static int checks, failures;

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
// The guest's pollfd {int fd; short events, revents} (Ryujinx PollEventData) is not needed here.
typedef struct __attribute__((packed)) {
    uint8_t len, family;
    uint16_t port;
    uint8_t addr[4];
    uint8_t zero[8];
} GSockAddr;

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

// A buffer in host memory: in (a: the command's input) or out (b: what it answers into).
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
} Ret;

static Ret run(Call *c, BsdHandler h) {
    call_run(c, h);
    Ret r = {out_i32(c, 0), out_u32(c, 4)};
    return r;
}

// The guest's numbers (services/bsd.c, sfdnsres.c)
enum { AF_INET_G = 2, SOCK_STREAM_G = 1 };
enum { E_BADF = 9 };

// The guest's sockaddr_in (FreeBSD: sin_len, sin_family, sin_port in network order)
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

// Recv / Read: (fd, flags), the data out.
static Ret recv_g(BsdHandler h, uint32_t cmd, int32_t fd, void *data, size_t n) {
    Call c;
    call_init(&c, cmd);
    in32(&c, fd), in32(&c, 0);
    buf(&c, data, n, true);
    return run(&c, h);
}

// Accept: (fd), the peer's address out -> (ret, errno, addrlen).
static Ret accept_g(BsdHandler h, int32_t fd) {
    Call c;
    call_init(&c, 12);
    in32(&c, fd);
    GSockAddr from;
    memset(&from, 0, sizeof from);
    buf(&c, &from, sizeof from, true);
    return run(&c, h);
}

// ------------------------------------------------------------------ host sockets (127.0.0.1 only)
typedef struct {
    SOCKET fd;
    struct sockaddr_in addr;
} Server;

static int host_listen(Server *s, int type) {
    s->fd = socket(AF_INET, type, 0);
    if (s->fd == INVALID_SOCKET) return -1;
    BOOL one = TRUE;
    setsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
    memset(&s->addr, 0, sizeof s->addr);
    s->addr.sin_family = AF_INET;
    s->addr.sin_addr.s_addr = htonl(0x7F000001u);
    int len = sizeof s->addr;
    if (bind(s->fd, (struct sockaddr *)&s->addr, sizeof s->addr) == SOCKET_ERROR ||
        getsockname(s->fd, (struct sockaddr *)&s->addr, &len) == SOCKET_ERROR)
        return -1;
    if (type == SOCK_STREAM && listen(s->fd, 8) == SOCKET_ERROR) return -1;
    return 0;
}

static uint16_t port_of(const Server *s) { return ntohs(s->addr.sin_port); }

// The TCP echo peer the blocked Recv's connection is made to: it accepts once and echoes until the guest's socket goes.
static DWORD WINAPI tcp_echo(void *p) {
    Server *s = p;
    SOCKET c = accept(s->fd, NULL, NULL);
    if (c == INVALID_SOCKET) return 0;
    char buf[256];
    int n;
    while ((n = recv(c, buf, sizeof buf, 0)) > 0)
        if (send(c, buf, n, 0) == SOCKET_ERROR) break;
    closesocket(c);
    return 0;
}

static double now_ms(void) {
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

// A thread that never comes back is a failed run, not a hung one: the join waits 5 s, then says so and exits 1.
static void wait_thread(HANDLE th, const char *what) {
    DWORD w = WaitForSingleObject(th, 5000);
    if (w == WAIT_OBJECT_0) return;
    printf("FAIL  the reboot left a socket call blocked (%s; watchdog after 5 s)\n", what);
    fflush(stdout);
    ExitProcess(1);
}

// ------------------------------------------------------------------ the reboot
typedef struct {
    int32_t fd;
    int32_t ret;
    uint32_t errno_;
    double ms;  // how long the call took: the reboot starts 150 ms into it
} BlockedCall;

static DWORD WINAPI blocked_recv_thread(void *p) {
    BlockedCall *b = p;
    char buf[64];
    double t0 = now_ms();
    Ret r = recv_g(test_bsd_u, 8, b->fd, buf, sizeof buf);
    b->ret = r.ret, b->errno_ = r.errno_;
    b->ms = now_ms() - t0;
    return 0;
}

static DWORD WINAPI blocked_accept_thread(void *p) {
    BlockedCall *b = p;
    double t0 = now_ms();
    Ret r = accept_g(test_bsd_s, b->fd);
    b->ret = r.ret, b->errno_ = r.errno_;
    b->ms = now_ms() - t0;
    return 0;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        printf("FAIL  WSAStartup\n");
        return 2;
    }
    Server srv;
    if (host_listen(&srv, SOCK_STREAM)) {
        printf("FAIL  listen on 127.0.0.1 (Winsock error %d)\n", WSAGetLastError());
        return 2;
    }
    printf("TCP echo server on 127.0.0.1:%u\n", port_of(&srv));

    // A connected, blocking TCP socket with nothing to read: Recv waits in the host.
    HANDLE srv_th = CreateThread(NULL, 0, tcp_echo, &srv, 0, NULL);
    Ret r = sock_new(test_bsd_u, 2, AF_INET_G, SOCK_STREAM_G);
    int32_t rfd = r.ret;
    GSockAddr a;
    gsockaddr(&a, 0x7F000001u, port_of(&srv));
    r = sock_addr(test_bsd_u, 14, rfd, &a);
    check(rfd >= 0 && r.ret == 0 && r.errno_ == 0, "a connected blocking socket for Recv: fd %d", rfd);

    // A blocking listener with no connection coming: Accept waits in the host.
    Ret l = sock_new(test_bsd_s, 2, AF_INET_G, SOCK_STREAM_G);
    int32_t lfd = l.ret;
    GSockAddr any;
    gsockaddr(&any, 0, 0);
    Ret bnd = sock_addr(test_bsd_s, 13, lfd, &any);
    Call li;
    call_init(&li, 18);  // Listen(fd, backlog)
    in32(&li, lfd), in32(&li, 8);
    Ret lr = run(&li, test_bsd_s);
    check(lfd >= 0 && bnd.ret == 0 && lr.ret == 0 && lr.errno_ == 0, "a blocking listener for Accept: fd %d", lfd);

    BlockedCall recv_call = {rfd, 0, 0, 0}, accept_call = {lfd, 0, 0, 0};
    HANDLE recv_th = CreateThread(NULL, 0, blocked_recv_thread, &recv_call, 0, NULL);
    HANDLE accept_th = CreateThread(NULL, 0, blocked_accept_thread, &accept_call, 0, NULL);
    Sleep(150);  // (both are in their host call by now)

    double t0 = now_ms();
    kernel_stop_threads(NULL);  // the reboot, step 1: g_rt_unwind, then the host waits that registered (bsd_reboot_stop)
    double stop_ms = now_ms() - t0;
    wait_thread(recv_th, "Recv");
    wait_thread(accept_th, "Accept");

    printf("[test] the reboot's stop took %.0f ms; Recv: %d/%u after %.0f ms; Accept: %d/%u after %.0f ms\n", stop_ms,
           recv_call.ret, recv_call.errno_, recv_call.ms, accept_call.ret, accept_call.errno_, accept_call.ms);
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

    WaitForSingleObject(srv_th, 5000);
    closesocket(srv.fd);
    WSACleanup();
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
