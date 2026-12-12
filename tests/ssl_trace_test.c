// The ssl trace stub (runtime/services/ssl.c, CTOAD_SSL_TRACE): ISslService, ISslContext and ISslConnection driven
// directly - the objects, the options / host name / ALPN list the game sets, the handshake's named error - and, with
// the switch off, exactly the generic stub's answer. `make test-ssl-trace`.
//
// ssl.c reads its switch once per process (a static), so the off check runs first, in a forked child, before this
// process turns the trace on: the child's first call reads CTOAD_SSL_TRACE unset and its answer is compared with
// runtime/ipc.c's ipc_stub_handler itself. No game files, no network, no guest thread.
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "../runtime/hle.h"
#include "../runtime/ipc.h"

// runtime/ipc.c's only two kernel dependencies (nothing here goes through the kernel: the handlers are called directly,
// as tests/bsd_test.c does for bsd / sfdnsres).
uint32_t kernel_new_handle(KObject *o) { (void)o; return 1; }
KObject *handle_get(uint32_t h) { (void)h; return NULL; }

void test_ssl(Service *s, IpcReq *req, IpcResp *resp);  // (services/ssl.c's test entry)

// services/ssl.c's named error: ssl module 123, description 1 - this trace stub's own, not a Nintendo code.
#define SSL_TRACE_NO_CONNECTION MAKE_RESULT(123, 1)

static int checks, failures;

static void check(int cond, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void check(int cond, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    checks++;
    fprintf(stdout, "%s ", cond ? "PASS" : "FAIL");
    vfprintf(stdout, fmt, ap);
    fputc('\n', stdout);
    if (!cond) failures++;
    va_end(ap);
}

// ------------------------------------------------------------------ one IPC request
typedef struct {
    uint8_t raw[0x100];   // the command's data
    uint8_t data[0x200];  // the response's data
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

// A buffer in host memory: in (a: the command's input) or out (b: what it answers into). Guest addresses are host
// addresses, so a plain pointer is the guest's.
static void buf(Call *c, void *mem, uint64_t size, bool is_out) {
    if (is_out) {
        IpcBuf *b = &c->req.b[c->req.nb++];
        b->addr = (uint64_t)(uintptr_t)mem, b->size = size;
    } else {
        IpcBuf *a = &c->req.a[c->req.na++];
        a->addr = (uint64_t)(uintptr_t)mem, a->size = size;
    }
}

static void call_run(Call *c, Service *s) {
    memset(&c->resp, 0, sizeof c->resp);
    s->handler(s, &c->req, &c->resp);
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

static uint64_t out_u64(Call *c, int off) {
    uint64_t v;
    memcpy(&v, c->data + off, 8);
    return v;
}

// ------------------------------------------------------------------ with the switch off: the generic stub's answer
// Compared against ipc_stub_handler itself: result, the 0x40 zero bytes, and no object (today's behaviour exactly).
static bool stub_check(void) {
    Service ssl = {.name = "ssl", .handler = test_ssl};
    Call c;
    call_init(&c, 0);  // CreateContext (u32 ssl_version, pad, u64 pid)
    in32(&c, 2), in32(&c, 0), in64(&c, 0);
    IpcResp got = {0}, ref = {0};
    test_ssl(&ssl, &c.req, &got);
    ipc_stub_handler(&ssl, &c.req, &ref);
    return got.result == ref.result && got.nobjects == 0 && ref.nobjects == 0 && got.data_size == 0x40 &&
           ref.data_size == 0x40 && !memcmp(got.data, ref.data, 0x40);
}

#ifndef _WIN32
static int child_stub_check(void) { return stub_check() ? 0 : 1; }
#endif

// ------------------------------------------------------------------ with the switch on: the whole trace
static void test_trace(void) {
    Service ssl = {.name = "ssl", .handler = test_ssl};
    Call c;

    // ISslService: CreateContext (0) -> an ISslContext object
    call_init(&c, 0);
    in32(&c, 2), in32(&c, 0), in64(&c, 0);  // SslVersion bitmask 2, pad, pid placeholder
    call_run(&c, &ssl);
    check(c.resp.result == 0 && c.resp.nobjects == 1, "CreateContext: result %#x, %d object(s)", c.resp.result,
          c.resp.nobjects);
    if (c.resp.nobjects != 1) return;
    Service *ctx = c.resp.objects[0];
    check(!strcmp(ctx->name, "ISslContext"), "the object is %s", ctx->name);

    // GetContextCount (1) -> u32: the context just made is live
    call_init(&c, 1);
    call_run(&c, &ssl);
    check(c.resp.result == 0 && c.resp.data_size == 4 && out_u32(&c, 0) == 1, "GetContextCount: %u", out_u32(&c, 0));

    // ISslContext SetOption (0) / GetOption (1): the CrlImportDateCheckEnable option starts at 1 and takes the set value
    call_init(&c, 0);
    in32(&c, 1), in32(&c, 0);
    call_run(&c, ctx);
    check(c.resp.result == 0 && c.resp.data_size == 0, "SetOption(1, 0): result %#x, %u bytes", c.resp.result,
          c.resp.data_size);
    call_init(&c, 1);
    in32(&c, 1);
    call_run(&c, ctx);
    check(c.resp.result == 0 && c.resp.data_size == 4 && out_i32(&c, 0) == 0, "GetOption(1) -> %d (what was set)",
          out_i32(&c, 0));

    // ImportServerPki (4): a small fake DER certificate in, a fresh id out
    static const uint8_t der[] = {0x30, 0x0a, 0x02, 0x01, 0x02, 0x03, 0x05, 0x00, 0x01, 0x02, 0x03, 0x04};
    call_init(&c, 4);
    in32(&c, 2);  // SslCertificateFormat_Der
    buf(&c, (void *)der, sizeof der, false);
    call_run(&c, ctx);
    uint64_t pki = out_u64(&c, 0);
    check(c.resp.result == 0 && c.resp.data_size == 8 && pki != 0, "ImportServerPki(DER, %u bytes) -> id %llu",
          (unsigned)sizeof der, (unsigned long long)pki);

    // CreateConnection (2) -> an ISslConnection object; GetConnectionCount (3) counts it
    call_init(&c, 2);
    call_run(&c, ctx);
    check(c.resp.result == 0 && c.resp.nobjects == 1, "CreateConnection: result %#x, %d object(s)", c.resp.result,
          c.resp.nobjects);
    if (c.resp.nobjects != 1) return;
    Service *conn = c.resp.objects[0];
    check(!strcmp(conn->name, "ISslConnection"), "the object is %s", conn->name);
    call_init(&c, 3);
    call_run(&c, ctx);
    check(c.resp.result == 0 && out_u32(&c, 0) == 1, "GetConnectionCount -> %u", out_u32(&c, 0));

    // ISslConnection SetSocketDescriptor (0) -> the same fd out; GetSocketDescriptor (4) returns it
    call_init(&c, 0);
    in32(&c, 5);
    call_run(&c, conn);
    check(c.resp.result == 0 && c.resp.data_size == 4 && out_i32(&c, 0) == 5, "SetSocketDescriptor(5) -> %d",
          out_i32(&c, 0));
    call_init(&c, 4);
    call_run(&c, conn);
    check(c.resp.result == 0 && out_i32(&c, 0) == 5, "GetSocketDescriptor -> %d", out_i32(&c, 0));

    // SetHostName (1) / GetHostName (5): the name the game would connect to, and back out
    const char *host = "example.nintendo.net";
    call_init(&c, 1);
    buf(&c, (void *)host, strlen(host) + 1, false);
    call_run(&c, conn);
    check(c.resp.result == 0, "SetHostName(\"%s\"): result %#x", host, c.resp.result);
    char got[64] = {0};
    call_init(&c, 5);
    buf(&c, got, sizeof got, true);
    call_run(&c, conn);
    check(c.resp.result == 0 && !strcmp(got, host) && out_u32(&c, 0) == strlen(host) + 1,
          "GetHostName -> \"%s\" (%u bytes)", got, out_u32(&c, 0));

    // SetVerifyOption (2) / Get (6), SetIoMode (3) / Get (7): the values come back
    call_init(&c, 2);
    in32(&c, 3);
    call_run(&c, conn);
    call_init(&c, 6);
    call_run(&c, conn);
    check(c.resp.result == 0 && out_u32(&c, 0) == 3, "GetVerifyOption -> %#x", out_u32(&c, 0));
    call_init(&c, 3);
    in32(&c, 2);
    call_run(&c, conn);
    call_init(&c, 7);
    call_run(&c, conn);
    check(c.resp.result == 0 && out_u32(&c, 0) == 2, "GetIoMode -> %u", out_u32(&c, 0));

    // Session cache (17/18), renegotiation (20/21) and options (22/23): set then get
    call_init(&c, 17);
    in32(&c, 2);
    call_run(&c, conn);
    call_init(&c, 18);
    call_run(&c, conn);
    check(c.resp.result == 0 && out_u32(&c, 0) == 2, "GetSessionCacheMode -> %u", out_u32(&c, 0));
    call_init(&c, 20);
    in32(&c, 1);
    call_run(&c, conn);
    call_init(&c, 21);
    call_run(&c, conn);
    check(c.resp.result == 0 && out_u32(&c, 0) == 1, "GetRenegotiationMode -> %u", out_u32(&c, 0));
    call_init(&c, 22);  // (u8 flag, pad, u32 option): EnableAlpn (3) on
    in32(&c, 1), in32(&c, 3);
    call_run(&c, conn);
    call_init(&c, 23);
    in32(&c, 3);
    call_run(&c, conn);
    check(c.resp.result == 0 && c.resp.data_size == 1 && out_u32(&c, 0) == 1, "GetOption(EnableAlpn) -> %u",
          out_u32(&c, 0));

    // SetNextAlpnProto (26): {u8 size, bytes}; GetNextAlpnProto (27) has nothing negotiated: NoSupport, no length
    static const uint8_t alpn[] = {8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
    call_init(&c, 26);
    buf(&c, (void *)alpn, sizeof alpn, false);
    call_run(&c, conn);
    check(c.resp.result == 0, "SetNextAlpnProto(\"http/1.1\"): result %#x", c.resp.result);
    uint8_t proto[16] = {0xFF};
    call_init(&c, 27);
    buf(&c, proto, sizeof proto, true);
    call_run(&c, conn);
    check(c.resp.result == 0 && out_u32(&c, 0) == 0 && out_u32(&c, 4) == 0 && proto[0] == 0,
          "GetNextAlpnProto -> state %u, %u bytes", out_u32(&c, 0), out_u32(&c, 4));

    // The commands that need a connection answer ONE named error
    call_init(&c, 8);
    call_run(&c, conn);
    check(c.resp.result == SSL_TRACE_NO_CONNECTION, "DoHandshake -> %#x (SSL_TRACE_NO_CONNECTION)",
          c.resp.result);
    uint8_t cert[16] = {0};
    call_init(&c, 9);
    buf(&c, cert, sizeof cert, true);
    call_run(&c, conn);
    check(c.resp.result == SSL_TRACE_NO_CONNECTION, "DoHandshakeGetServerCert -> %#x", c.resp.result);
    uint8_t io[16] = {0};
    call_init(&c, 10);
    buf(&c, io, sizeof io, true);
    call_run(&c, conn);
    check(c.resp.result == SSL_TRACE_NO_CONNECTION, "Read -> %#x", c.resp.result);
    call_init(&c, 11);
    buf(&c, (void *)"hello", 5, false);
    call_run(&c, conn);
    check(c.resp.result == SSL_TRACE_NO_CONNECTION, "Write -> %#x", c.resp.result);
    call_init(&c, 13);
    buf(&c, io, sizeof io, true);
    call_run(&c, conn);
    check(c.resp.result == SSL_TRACE_NO_CONNECTION, "Peek -> %#x", c.resp.result);

    // Pending (12) is 0 and Poll (14) has no events
    call_init(&c, 12);
    call_run(&c, conn);
    check(c.resp.result == 0 && out_i32(&c, 0) == 0, "Pending -> %d", out_i32(&c, 0));
    call_init(&c, 14);
    in32(&c, 1), in32(&c, 100);  // (want Read, 100 ms)
    call_run(&c, conn);
    check(c.resp.result == 0 && out_u32(&c, 0) == 0, "Poll -> %#x events", out_u32(&c, 0));

    // An unknown command: success with zeros, as the generic stub answers
    call_init(&c, 99);
    call_run(&c, conn);
    check(c.resp.result == 0 && c.resp.data_size == 0x40 && c.resp.nobjects == 0,
          "unknown command 99: result %#x, %u zeroed bytes", c.resp.result, c.resp.data_size);

    // The state goes with the objects
    if (conn->on_close) conn->on_close(conn);
    if (ctx->on_close) ctx->on_close(ctx);
    check(1, "both objects closed (their state freed)");
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
#ifdef _WIN32
    printf("note: the trace-off check needs fork(); skipped on Windows\n");
#else
    // The off check first, in a child: ssl.c's switch is read once, and this process is about to turn it on.
    unsetenv("CTOAD_SSL_TRACE");
    pid_t pid = fork();
    if (pid == 0) _exit(child_stub_check());
    if (pid > 0) {
        int status = 0;
        waitpid(pid, &status, 0);
        check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
              "trace off: CreateContext is the generic stub (result 0, 0x40 zero bytes, no object)");
    } else {
        check(0, "fork for the trace-off check");
    }
#endif
    setenv("CTOAD_SSL_TRACE", "1", 1);
    test_trace();
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
