// ssl (nn::ssl::sf: ISslService, ISslContext, ISslConnection): the service the game's HTTPS client goes through before
// it can name a host. This is a TRACE STUB, not TLS: with CTOAD_SSL_TRACE=1 it hands out real-shaped context and
// connection objects, logs every command and every value the game sets on them (host names, options, ALPN protocols,
// certificate hashes), then fails the handshake with SSL_TRACE_NO_CONNECTION. That is enough to see which services,
// commands and hosts the game's online flow uses. Nothing here opens a socket or reads a certificate.
//
// With CTOAD_SSL_TRACE unset (or empty, or "0") every handler is runtime/ipc.c's generic stub, so the service answers
// exactly as it did before this file existed: success, 0x40 zero bytes, the [ipc] STUB line, and never an object.
//
// Command ids, argument layouts and output fields are libnx's nx/source/services/ssl.c / ssl.h (the client side of the
// same interface, ISC): each case below names the libnx function whose request it answers. What we answer is this trace
// stub's own shape, not the console's exact values (e.g. GetNextAlpnProto has nothing negotiated, so it says NoSupport).
//
// No secret goes into the log: Read / Write data is only ever a size, a client PKI's password is only its size, and a
// certificate is only its SHA-256 (64 hex characters at most).
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"
#include "../nxcrypto.h"

// The trace stub's answer to every command that would need a TLS connection: it never opens one. Module 123 is the ssl
// module's result module on the console (Switchbrew's result modules); description 1 is this stub's own and is NOT a
// Nintendo code - do not read it as one. One constant for all five commands keeps the trace unambiguous: any command
// that needs a connection says "the same thing went wrong", and the failure is the point of the trace.
#define SSL_TRACE_NO_CONNECTION MAKE_RESULT(123, 1)

// CTOAD_SSL_TRACE, read once: set = on, unless empty or "0" (a script's exported-but-unset variable is empty). Each
// handler's first act is this one predictable branch.
static bool ssl_trace(void) {
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("CTOAD_SSL_TRACE");
        on = v && v[0] && strcmp(v, "0") != 0;
    }
    return on;
}

// ------------------------------------------------------------------ argument and log helpers
// Request words, 0 when the command carried fewer bytes than the field (a trace never reads past the payload).
static uint32_t arg_u32(IpcReq *req, uint32_t off) {
    return off + 4 <= req->data_size ? IN(uint32_t, off) : 0;
}

static uint64_t arg_u64(IpcReq *req, uint32_t off) {
    return off + 8 <= req->data_size ? IN(uint64_t, off) : 0;
}

// A guest buffer's bytes as printable text for the log: control bytes become '.', so a name can't break the line.
static void text_n(const uint8_t *p, size_t n, char *dst, size_t cap) {
    if (!cap) return;
    size_t k = n < cap - 1 ? n : cap - 1;
    for (size_t i = 0; i < k; i++) dst[i] = p[i] >= 0x20 && p[i] < 0x7f ? (char)p[i] : '.';
    dst[k] = 0;
}

// A string in a guest buffer (host name, OID, ALPN protocol) for the log: up to the NUL, printable, NUL-terminated.
static void text_arg(IpcBuf *b, char *dst, size_t cap) {
    dst[0] = 0;
    if (!b || !b->size) return;
    const char *s = (const char *)(uintptr_t)b->addr;
    text_n((const uint8_t *)s, strnlen(s, (size_t)b->size), dst, cap);
}

// The SHA-256 of a certificate buffer as 64 hex characters - enough to tell two imports apart, never the bytes.
static void hash_hex(IpcBuf *b, char out[65]) {
    static const char hx[] = "0123456789abcdef";
    out[0] = 0;
    if (!b || !b->size) return;
    uint8_t d[32];
    nx_sha256((const void *)(uintptr_t)b->addr, (size_t)b->size, d);
    for (int i = 0; i < 32; i++) {
        out[2 * i] = hx[d[i] >> 4];
        out[2 * i + 1] = hx[d[i] & 15];
    }
    out[64] = 0;
}

// One counter for every object this file hands out, so a log line's #id is unique for the whole run (the console's own
// object ids belong to the domain and say nothing here). Two guest threads could race it; a repeated number in a log
// line is the only consequence, so a lock would cost more than it is worth in a trace.
static uint32_t ssl_object_id(void) {
    static uint32_t n;
    return ++n;
}

// ------------------------------------------------------------------ objects and their state
typedef struct {
    uint32_t id;              // this file's object number, as the log lines show it
    uint32_t connections;     // ISslConnection objects handed out (a trace never takes one back)
    int32_t crl_date_check;   // SetOption(CrlImportDateCheckEnable 1): 1 until the game sets it
    uint64_t next_pki;        // the next Import* / RegisterInternalPki id, per context
} SslContext;

// The contexts alive now, for GetContextCount (a context's close lowers it).
static uint32_t ssl_contexts;

// An in-place reboot drops the session and domain objects without their closes (kernel_reset), so the count starts over:
// the next boot's GetContextCount is its own. (The #ids keep counting, so a log line stays unique in the process.)
RT_ON_RESET(ssl_reset) { ssl_contexts = 0; }

typedef struct {
    uint32_t id;              // this file's object number
    int32_t fd;               // SetSocketDescriptor's guest fd (-1: not set yet)
    uint32_t verify_option;   // SslVerifyOption bitmask (PeerCa | HostName when the context makes it)
    uint32_t io_mode;         // SslIoMode (Blocking when the context makes it)
    uint32_t session_cache;   // SslSessionCacheMode
    uint32_t renegotiation;   // SslRenegotiationMode
    uint32_t io_timeout;      // SetIoTimeout's value [16.0.0+]
    bool option[4];           // SslOptionType 0..3: DoNotCloseSocket, GetServerCertChain, SkipDefaultVerify, EnableAlpn
    char host[0x100];         // SetHostName's string - the point of the trace
    uint8_t alpn[0x100];      // SetNextAlpnProto's {u8 size, bytes} list, as the guest sent it
    uint32_t alpn_size;
} SslConnection;

static void context_handler(Service *s, IpcReq *req, IpcResp *resp);
static void connection_handler(Service *s, IpcReq *req, IpcResp *resp);

// The last session (or domain slot) holding an object is gone: free the state. The Service struct itself is the
// runtime's, as for every other service.
static void context_close(Service *s) {
    SslContext *c = s->state;
    if (!c) return;
    s->state = NULL;
    if (ssl_contexts > 0) ssl_contexts--;
    LOG("[ssl] context#%u closed\n", c->id);
    free(c);
}

static void connection_close(Service *s) {
    SslConnection *k = s->state;
    if (!k) return;
    s->state = NULL;
    LOG("[ssl] connection#%u closed (fd %d)\n", k->id, k->fd);
    free(k);
}

// CreateContext's answer: a context that hands out connections and PKI ids.
static Service *context_new(void) {
    SslContext *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->id = ssl_object_id();
    c->crl_date_check = 1;  // libnx: SslContextOption_CrlImportDateCheckEnable defaults to 1 at CreateContext
    c->next_pki = 1;
    Service *svc = service_new("ISslContext", context_handler, c);
    svc->on_close = context_close;
    ssl_contexts++;
    return svc;
}

// CreateConnection's answer: fd -1, PeerCa|HostName verification and blocking I/O, the SDK's starting values.
static Service *connection_new(void) {
    SslConnection *k = calloc(1, sizeof *k);
    if (!k) return NULL;
    k->id = ssl_object_id();
    k->fd = -1;
    k->verify_option = 3;  // SslVerifyOption_PeerCa | SslVerifyOption_HostName
    k->io_mode = 1;        // SslIoMode_Blocking
    Service *svc = service_new("ISslConnection", connection_handler, k);
    svc->on_close = connection_close;
    return svc;
}

// The ALPN list SetNextAlpnProto sends: {u8 length, bytes} pairs. Logged as the protocols the game offers.
static void log_alpn_list(IpcBuf *b) {
    if (!b || !b->size) {
        LOG("(none)");
        return;
    }
    const uint8_t *p = (const uint8_t *)(uintptr_t)b->addr;
    size_t left = (size_t)b->size;
    int n = 0;
    while (left >= 1) {
        size_t len = p[0];
        p++, left--;
        if (len > left) len = left;  // (a truncated list: log what is there)
        char text[0x100];
        text_n(p, len, text, sizeof text);
        LOG("%s\"%s\"", n ? ", " : "", text);
        p += len, left -= len;
        n++;
    }
    if (!n) LOG("(empty)");
}

// ------------------------------------------------------------------ ISslService
static void service_handler(IpcReq *req, IpcResp *resp) {
    char text[0x100];
    switch (req->cmd) {
    case 0:    // CreateContext: (u32 ssl_version, pad, u64 pid) -> ISslContext  (libnx sslCreateContext)
    case 100: {  // CreateContextForSystem [15.0.0+], the same request
        uint32_t version = arg_u32(req, 0);
        Service *ctx = context_new();
        if (ctx) {
            LOG("[ssl] service#0 %s version %#x -> context#%u\n",
                req->cmd == 100 ? "CreateContextForSystem" : "CreateContext", version,
                ((SslContext *)ctx->state)->id);
            ipc_return_object(resp, ctx);
        } else {
            LOG("[ssl] service#0 %s version %#x -> out of memory\n",
                req->cmd == 100 ? "CreateContextForSystem" : "CreateContext", version);
            resp->result = MAKE_RESULT(1, 2);  // (the runtime's own "out of memory", not an ssl result)
        }
        break;
    }
    case 1:    // GetContextCount -> u32  (libnx sslGetContextCount)
        OUT(uint32_t, 0) = ssl_contexts;
        resp_size(resp, 4);
        LOG("[ssl] service#0 GetContextCount -> %u\n", ssl_contexts);
        break;
    case 2:    // GetCertificates: out buffer, in ca_cert_ids -> u32 total  (libnx sslGetCertificates)
        OUT(uint32_t, 0) = 0;  // "none": this stub has no built-in CA store to hand out
        resp_size(resp, 4);
        LOG("[ssl] service#0 GetCertificates buffer %llu bytes, %llu id(s) -> none\n",
            (unsigned long long)(out_buf(req, 0) ? out_buf(req, 0)->size : 0),
            (unsigned long long)((in_buf(req, 0) ? in_buf(req, 0)->size : 0) / 4));
        break;
    case 3:    // GetCertificateBufSize: in ca_cert_ids -> u32  (libnx sslGetCertificateBufSize)
        OUT(uint32_t, 0) = 0;  // (no certificates: the answer is the array's own size)
        resp_size(resp, 4);
        LOG("[ssl] service#0 GetCertificateBufSize %llu id(s) -> 0\n",
            (unsigned long long)((in_buf(req, 0) ? in_buf(req, 0)->size : 0) / 4));
        break;
    case 5:    // SetInterfaceVersion: (u32 version) -> nothing  (libnx _sslSetInterfaceVersion)
        LOG("[ssl] service#0 SetInterfaceVersion %u\n", arg_u32(req, 0));
        break;
    case 6: {  // FlushSessionCache: (u32 type) with the host string in, -> u32  (libnx sslFlushSessionCache)
        uint32_t type = arg_u32(req, 0);
        text_arg(in_buf(req, 0), text, sizeof text);
        OUT(uint32_t, 0) = 0;
        resp_size(resp, 4);
        LOG("[ssl] service#0 FlushSessionCache type %u host \"%s\" -> 0\n", type, type == 0 ? text : "(all)");
        break;
    }
    case 7:    // SetDebugOption: (u32 type) with an in buffer  (libnx sslSetDebugOption)
        LOG("[ssl] service#0 SetDebugOption type %u, %llu bytes\n", arg_u32(req, 0),
            (unsigned long long)(in_buf(req, 0) ? in_buf(req, 0)->size : 0));
        break;
    case 8: {  // GetDebugOption: (u32 type) with an out buffer  (libnx sslGetDebugOption)
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size) ((uint8_t *)(uintptr_t)b->addr)[0] = 0;  // (the option is off)
        LOG("[ssl] service#0 GetDebugOption type %u -> 0\n", arg_u32(req, 0));
        break;
    }
    case 9:    // ClearTls12FallbackFlag [14.0.0+]  (libnx sslClearTls12FallbackFlag)
        LOG("[ssl] service#0 ClearTls12FallbackFlag\n");
        break;
    case 101:  // SetThreadCoreMask [15.0.0+, ssl:s]  (libnx sslSetThreadCoreMask)
        LOG("[ssl] service#0 SetThreadCoreMask %#llx\n", (unsigned long long)arg_u64(req, 0));
        break;
    case 102:  // GetThreadCoreMask [15.0.0+, ssl:s]
        OUT(uint64_t, 0) = 0;
        resp_size(resp, 8);
        LOG("[ssl] service#0 GetThreadCoreMask -> 0\n");
        break;
    default:
        LOG("[ssl] service cmd %u (unknown)\n", req->cmd);
        resp_size(resp, 0x40);  // (the generic stub's zeroed answer)
        break;
    }
}

// ------------------------------------------------------------------ ISslContext
static void context_handler(Service *s, IpcReq *req, IpcResp *resp) {
    SslContext *c = s->state;
    char text[0x100], hash[65];
    switch (req->cmd) {
    case 0: {  // SetOption: (u32 option, s32 value) -> nothing  (libnx sslContextSetOption)
        uint32_t option = arg_u32(req, 0);
        int32_t value = (int32_t)arg_u32(req, 4);
        if (option == 1) c->crl_date_check = value;  // SslContextOption_CrlImportDateCheckEnable
        LOG("[ssl] context#%u SetOption option %u value %d\n", c->id, option, value);
        break;
    }
    case 1: {  // GetOption: (u32 option) -> s32  (libnx sslContextGetOption)
        uint32_t option = arg_u32(req, 0);
        OUT(int32_t, 0) = option == 1 ? c->crl_date_check : 0;
        resp_size(resp, 4);
        LOG("[ssl] context#%u GetOption option %u -> %d\n", c->id, option, OUT(int32_t, 0));
        break;
    }
    case 2:    // CreateConnection -> ISslConnection  (libnx sslContextCreateConnection)
    case 100: {  // CreateConnectionForSystem [15.0.0+, ssl:s]
        Service *conn = connection_new();
        if (conn) {
            c->connections++;
            LOG("[ssl] context#%u CreateConnection -> connection#%u\n", c->id, ((SslConnection *)conn->state)->id);
            ipc_return_object(resp, conn);
        } else {
            LOG("[ssl] context#%u CreateConnection -> out of memory\n", c->id);
            resp->result = MAKE_RESULT(1, 2);
        }
        break;
    }
    case 3:    // GetConnectionCount -> u32  (libnx sslContextGetConnectionCount)
        OUT(uint32_t, 0) = c->connections;
        resp_size(resp, 4);
        LOG("[ssl] context#%u GetConnectionCount -> %u\n", c->id, c->connections);
        break;
    case 4: {  // ImportServerPki: (u32 format) with the cert in -> u64 id  (libnx sslContextImportServerPki)
        uint32_t format = arg_u32(req, 0);
        IpcBuf *b = in_buf(req, 0);
        uint64_t id = c->next_pki++;
        hash_hex(b, hash);
        OUT(uint64_t, 0) = id;
        resp_size(resp, 8);
        LOG("[ssl] context#%u ImportServerPki format %u (%s), %llu bytes, sha256 %s -> id %llu\n", c->id, format,
            format == 1 ? "PEM" : "DER", (unsigned long long)(b ? b->size : 0), hash[0] ? hash : "(none)",
            (unsigned long long)id);
        break;
    }
    case 5: {  // ImportClientPki: pkcs12 and password in -> u64 id  (libnx sslContextImportClientPki)
        // The password is a secret: its size only, never its bytes.
        IpcBuf *p12 = in_buf(req, 0), *pw = in_buf(req, 1);
        uint64_t id = c->next_pki++;
        OUT(uint64_t, 0) = id;
        resp_size(resp, 8);
        LOG("[ssl] context#%u ImportClientPki %llu bytes, password %llu bytes -> id %llu\n", c->id,
            (unsigned long long)(p12 ? p12->size : 0), (unsigned long long)(pw ? pw->size : 0),
            (unsigned long long)id);
        break;
    }
    case 6:    // RemoveServerPki: (u64 id)  (libnx sslContextRemovePki's first command)
        LOG("[ssl] context#%u RemoveServerPki id %llu\n", c->id, (unsigned long long)arg_u64(req, 0));
        break;
    case 7:    // RemoveClientPki: (u64 id)  (libnx sslContextRemovePki's second command)
        LOG("[ssl] context#%u RemoveClientPki id %llu\n", c->id, (unsigned long long)arg_u64(req, 0));
        break;
    case 8: {  // RegisterInternalPki: (u32 which) -> u64 id  (libnx sslContextRegisterInternalPki)
        uint32_t which = arg_u32(req, 0);
        uint64_t id = c->next_pki++;
        OUT(uint64_t, 0) = id;
        resp_size(resp, 8);
        LOG("[ssl] context#%u RegisterInternalPki %u (%s) -> id %llu\n", c->id, which,
            which == 1 ? "DeviceClientCertDefault" : "?", (unsigned long long)id);
        break;
    }
    case 9:    // AddPolicyOid: the OID string in  (libnx sslContextAddPolicyOid)
        text_arg(in_buf(req, 0), text, sizeof text);
        LOG("[ssl] context#%u AddPolicyOid \"%s\" (%llu bytes)\n", c->id, text,
            (unsigned long long)(in_buf(req, 0) ? in_buf(req, 0)->size : 0));
        break;
    case 10: {  // ImportCrl [3.0.0+]: the DER CRL in -> u64 id  (libnx sslContextImportCrl)
        IpcBuf *b = in_buf(req, 0);
        uint64_t id = c->next_pki++;
        OUT(uint64_t, 0) = id;
        resp_size(resp, 8);
        LOG("[ssl] context#%u ImportCrl %llu bytes -> id %llu\n", c->id, (unsigned long long)(b ? b->size : 0),
            (unsigned long long)id);
        break;
    }
    case 11:  // RemoveCrl [3.0.0+]: (u64 id)  (libnx sslContextRemovePki's third command)
        LOG("[ssl] context#%u RemoveCrl id %llu\n", c->id, (unsigned long long)arg_u64(req, 0));
        break;
    case 12: {  // ImportClientCertKeyPki [16.0.0+]: (u32 format), cert and key in -> u64 id
        uint32_t format = arg_u32(req, 0);
        IpcBuf *cert = in_buf(req, 0), *key = in_buf(req, 1);
        uint64_t id = c->next_pki++;
        hash_hex(cert, hash);
        OUT(uint64_t, 0) = id;
        resp_size(resp, 8);
        LOG("[ssl] context#%u ImportClientCertKeyPki format %u, cert %llu bytes (sha256 %s), key %llu bytes -> id %llu\n",
            c->id, format, (unsigned long long)(cert ? cert->size : 0), hash[0] ? hash : "(none)",
            (unsigned long long)(key ? key->size : 0), (unsigned long long)id);
        break;
    }
    case 13: {  // GeneratePrivateKeyAndCert [16.0.0+]: -> u32 cert size, u32 key size  (nothing generated)
        OUT(uint32_t, 0) = 0;
        OUT(uint32_t, 4) = 0;
        resp_size(resp, 8);
        LOG("[ssl] context#%u GeneratePrivateKeyAndCert cert %llu bytes, key %llu bytes -> 0/0\n", c->id,
            (unsigned long long)(out_buf(req, 0) ? out_buf(req, 0)->size : 0),
            (unsigned long long)(out_buf(req, 1) ? out_buf(req, 1)->size : 0));
        break;
    }
    default:
        LOG("[ssl] context cmd %u (unknown)\n", req->cmd);
        resp_size(resp, 0x40);  // (the generic stub's zeroed answer)
        break;
    }
}

// ------------------------------------------------------------------ ISslConnection
static void connection_handler(Service *s, IpcReq *req, IpcResp *resp) {
    SslConnection *k = s->state;
    char text[0x100];
    switch (req->cmd) {
    case 0: {  // SetSocketDescriptor: (s32 fd) -> s32 fd  (libnx sslConnectionSetSocketDescriptor)
        int32_t fd = (int32_t)arg_u32(req, 0);
        k->fd = fd;
        OUT(int32_t, 0) = fd;  // (the SDK wants its descriptor back; this stub never uses it)
        resp_size(resp, 4);
        LOG("[ssl] connection#%u SetSocketDescriptor fd %d -> %d\n", k->id, fd, fd);
        break;
    }
    case 1:    // SetHostName: the name in  (libnx sslConnectionSetHostName)
        text_arg(in_buf(req, 0), k->host, sizeof k->host);
        LOG("[ssl] connection#%u SetHostName \"%s\"\n", k->id, k->host);
        break;
    case 2:    // SetVerifyOption: (u32 bitmask)  (libnx sslConnectionSetVerifyOption)
        k->verify_option = arg_u32(req, 0);
        LOG("[ssl] connection#%u SetVerifyOption %#x\n", k->id, k->verify_option);
        break;
    case 3:    // SetIoMode: (u32 mode)  (libnx sslConnectionSetIoMode)
        k->io_mode = arg_u32(req, 0);
        LOG("[ssl] connection#%u SetIoMode %u\n", k->id, k->io_mode);
        break;
    case 4:    // GetSocketDescriptor -> s32 fd  (libnx sslConnectionGetSocketDescriptor)
        OUT(int32_t, 0) = k->fd;
        resp_size(resp, 4);
        LOG("[ssl] connection#%u GetSocketDescriptor -> %d\n", k->id, k->fd);
        break;
    case 5: {  // GetHostName: out buffer -> u32 length  (libnx sslConnectionGetHostName)
        IpcBuf *b = out_buf(req, 0);
        uint32_t len = (uint32_t)strlen(k->host) + 1;  // (the string with its NUL, as the SDK's callers expect)
        if (b && b->size) {
            uint32_t n = len < b->size ? len : (uint32_t)b->size;
            memcpy((void *)(uintptr_t)b->addr, k->host, n);
            ((char *)(uintptr_t)b->addr)[n - 1] = 0;
            len = n;
        } else {
            len = 0;
        }
        OUT(uint32_t, 0) = len;
        resp_size(resp, 4);
        LOG("[ssl] connection#%u GetHostName -> \"%s\" (%u bytes)\n", k->id, k->host, len);
        break;
    }
    case 6:    // GetVerifyOption -> u32  (libnx sslConnectionGetVerifyOption)
        OUT(uint32_t, 0) = k->verify_option;
        resp_size(resp, 4);
        LOG("[ssl] connection#%u GetVerifyOption -> %#x\n", k->id, k->verify_option);
        break;
    case 7:    // GetIoMode -> u32  (libnx sslConnectionGetIoMode)
        OUT(uint32_t, 0) = k->io_mode;
        resp_size(resp, 4);
        LOG("[ssl] connection#%u GetIoMode -> %u\n", k->id, k->io_mode);
        break;
    case 8:    // DoHandshake  (libnx sslConnectionDoHandshake)
        LOG("[ssl] connection#%u DoHandshake host \"%s\" -> %#x (trace stub: no connection)\n", k->id, k->host,
            SSL_TRACE_NO_CONNECTION);
        resp->result = SSL_TRACE_NO_CONNECTION;
        break;
    case 9:    // DoHandshakeGetServerCert: -> u32 size, u32 total certs, plus an out buffer
        LOG("[ssl] connection#%u DoHandshakeGetServerCert host \"%s\", buffer %llu bytes -> %#x (trace stub: no "
            "connection)\n",
            k->id, k->host, (unsigned long long)(out_buf(req, 0) ? out_buf(req, 0)->size : 0), SSL_TRACE_NO_CONNECTION);
        resp->result = SSL_TRACE_NO_CONNECTION;
        break;
    case 10:  // Read: an out buffer -> u32 size  (libnx sslConnectionRead). Data is never logged, only its size.
        LOG("[ssl] connection#%u Read %llu bytes -> %#x (trace stub: no connection)\n", k->id,
            (unsigned long long)(out_buf(req, 0) ? out_buf(req, 0)->size : 0), SSL_TRACE_NO_CONNECTION);
        resp->result = SSL_TRACE_NO_CONNECTION;
        break;
    case 11:  // Write: an in buffer -> u32 size  (libnx sslConnectionWrite). Data is never logged, only its size.
        LOG("[ssl] connection#%u Write %llu bytes -> %#x (trace stub: no connection)\n", k->id,
            (unsigned long long)(in_buf(req, 0) ? in_buf(req, 0)->size : 0), SSL_TRACE_NO_CONNECTION);
        resp->result = SSL_TRACE_NO_CONNECTION;
        break;
    case 12:  // Pending -> s32  (libnx sslConnectionPending)
        OUT(int32_t, 0) = 0;
        resp_size(resp, 4);
        LOG("[ssl] connection#%u Pending -> 0\n", k->id);
        break;
    case 13:  // Peek: an out buffer -> u32 size  (libnx sslConnectionPeek). No data, only its size.
        LOG("[ssl] connection#%u Peek %llu bytes -> %#x (trace stub: no connection)\n", k->id,
            (unsigned long long)(out_buf(req, 0) ? out_buf(req, 0)->size : 0), SSL_TRACE_NO_CONNECTION);
        resp->result = SSL_TRACE_NO_CONNECTION;
        break;
    case 14:  // Poll: (u32 events, u32 timeout ms) -> u32 events  (libnx sslConnectionPoll): nothing ever happens
        OUT(uint32_t, 0) = 0;
        resp_size(resp, 4);
        LOG("[ssl] connection#%u Poll events %#x timeout %u ms -> none\n", k->id, arg_u32(req, 0), arg_u32(req, 4));
        break;
    case 15:  // GetVerifyCertError  (libnx sslConnectionGetVerifyCertError): no error to report
        LOG("[ssl] connection#%u GetVerifyCertError -> ok (none)\n", k->id);
        break;
    case 16:  // GetNeededServerCertBufferSize -> u32  (libnx sslConnectionGetNeededServerCertBufferSize)
        OUT(uint32_t, 0) = 0;
        resp_size(resp, 4);
        LOG("[ssl] connection#%u GetNeededServerCertBufferSize -> 0\n", k->id);
        break;
    case 17:  // SetSessionCacheMode: (u32 mode)  (libnx sslConnectionSetSessionCacheMode)
        k->session_cache = arg_u32(req, 0);
        LOG("[ssl] connection#%u SetSessionCacheMode %u\n", k->id, k->session_cache);
        break;
    case 18:  // GetSessionCacheMode -> u32  (libnx sslConnectionGetSessionCacheMode)
        OUT(uint32_t, 0) = k->session_cache;
        resp_size(resp, 4);
        LOG("[ssl] connection#%u GetSessionCacheMode -> %u\n", k->id, k->session_cache);
        break;
    case 19:  // FlushSessionCache  (libnx sslConnectionFlushSessionCache)
        LOG("[ssl] connection#%u FlushSessionCache\n", k->id);
        break;
    case 20:  // SetRenegotiationMode: (u32 mode)  (libnx sslConnectionSetRenegotiationMode)
        k->renegotiation = arg_u32(req, 0);
        LOG("[ssl] connection#%u SetRenegotiationMode %u\n", k->id, k->renegotiation);
        break;
    case 21:  // GetRenegotiationMode -> u32  (libnx sslConnectionGetRenegotiationMode)
        OUT(uint32_t, 0) = k->renegotiation;
        resp_size(resp, 4);
        LOG("[ssl] connection#%u GetRenegotiationMode -> %u\n", k->id, k->renegotiation);
        break;
    case 22: {  // SetOption: (u8 flag, pad, u32 option)  (libnx sslConnectionSetOption)
        uint32_t option = arg_u32(req, 4);
        bool flag = (arg_u32(req, 0) & 1) != 0;
        if (option < 4) k->option[option] = flag;
        LOG("[ssl] connection#%u SetOption option %u flag %d\n", k->id, option, flag);
        break;
    }
    case 23: {  // GetOption: (u32 option) -> u8 flag  (libnx sslConnectionGetOption)
        uint32_t option = arg_u32(req, 0);
        OUT(uint8_t, 0) = option < 4 && k->option[option] ? 1 : 0;
        resp_size(resp, 1);
        LOG("[ssl] connection#%u GetOption option %u -> %u\n", k->id, option, (unsigned)OUT(uint8_t, 0));
        break;
    }
    case 24:  // GetVerifyCertErrors -> u32 count, u32 total (equal: no error)  (libnx sslConnectionGetVerifyCertErrors)
        OUT(uint32_t, 0) = 0;
        OUT(uint32_t, 4) = 0;
        resp_size(resp, 8);
        LOG("[ssl] connection#%u GetVerifyCertErrors -> none (0, 0)\n", k->id);
        break;
    case 25: {  // GetCipherInfo: (u32 1) with a SslCipherInfo out buffer  (libnx sslConnectionGetCipherInfo)
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size) memset((void *)(uintptr_t)b->addr, 0, (size_t)b->size);  // (no cipher: empty strings)
        LOG("[ssl] connection#%u GetCipherInfo -> empty\n", k->id);
        break;
    }
    case 26: {  // SetNextAlpnProto: the {u8 size, bytes} list in  (libnx sslConnectionSetNextAlpnProto)
        IpcBuf *b = in_buf(req, 0);
        uint32_t n = b && b->size ? (uint32_t)(b->size < sizeof k->alpn ? b->size : sizeof k->alpn) : 0;
        if (n) memcpy(k->alpn, (const void *)(uintptr_t)b->addr, n);
        k->alpn_size = n;
        LOG("[ssl] connection#%u SetNextAlpnProto ", k->id);
        log_alpn_list(b);
        LOG("\n");
        break;
    }
    case 27: {  // GetNextAlpnProto -> u32 state, u32 length, plus an out buffer  (nothing negotiated yet)
        IpcBuf *b = out_buf(req, 0);
        OUT(uint32_t, 0) = 0;  // SslAlpnProtoState_NoSupport
        OUT(uint32_t, 4) = 0;
        resp_size(resp, 8);
        if (b && b->size) ((uint8_t *)(uintptr_t)b->addr)[0] = 0;
        LOG("[ssl] connection#%u GetNextAlpnProto -> NoSupport\n", k->id);
        break;
    }
    case 28: {  // SetDtlsSocketDescriptor [16.0.0+]: (s32 fd), a sockaddr in -> s32 fd
        int32_t fd = (int32_t)arg_u32(req, 0);
        OUT(int32_t, 0) = fd;
        resp_size(resp, 4);
        LOG("[ssl] connection#%u SetDtlsSocketDescriptor fd %d, address %llu bytes -> %d\n", k->id, fd,
            (unsigned long long)(in_buf(req, 0) ? in_buf(req, 0)->size : 0), fd);
        break;
    }
    case 29: {  // GetDtlsHandshakeTimeout [16.0.0+]: a u64 out buffer
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size) memset((void *)(uintptr_t)b->addr, 0, (size_t)b->size);
        LOG("[ssl] connection#%u GetDtlsHandshakeTimeout -> 0\n", k->id);
        break;
    }
    case 30:    // SetPrivateOption [16.0.0+]: (u32 option, u32 value)  (17.0.0+: two u32s; before: u8 flag + u32)
        LOG("[ssl] connection#%u SetPrivateOption %u %u\n", k->id, arg_u32(req, 0), arg_u32(req, 4));
        break;
    case 31:    // SetSrtpCiphers [16.0.0+]: a u16 array in  (libnx sslConnectionSetSrtpCiphers)
        LOG("[ssl] connection#%u SetSrtpCiphers %llu entries\n", k->id,
            (unsigned long long)((in_buf(req, 0) ? in_buf(req, 0)->size : 0) / 2));
        break;
    case 32:    // GetSrtpCipher [16.0.0+] -> u16  (libnx sslConnectionGetSrtpCipher)
        OUT(uint16_t, 0) = 0;
        resp_size(resp, 2);
        LOG("[ssl] connection#%u GetSrtpCipher -> 0\n", k->id);
        break;
    case 33: {  // ExportKeyingMaterial [16.0.0+]: a label and context in, an out buffer  (nothing to export)
        IpcBuf *b = out_buf(req, 0);
        text_arg(in_buf(req, 1), text, sizeof text);
        if (b && b->size) memset((void *)(uintptr_t)b->addr, 0, (size_t)b->size);
        LOG("[ssl] connection#%u ExportKeyingMaterial label \"%s\", %llu bytes out, context %llu bytes\n", k->id, text,
            (unsigned long long)(b ? b->size : 0), (unsigned long long)(in_buf(req, 2) ? in_buf(req, 2)->size : 0));
        break;
    }
    case 34:    // SetIoTimeout [16.0.0+]: (u32 timeout)  (libnx sslConnectionSetIoTimeout)
        k->io_timeout = arg_u32(req, 0);
        LOG("[ssl] connection#%u SetIoTimeout %u\n", k->id, k->io_timeout);
        break;
    case 35:    // GetIoTimeout [16.0.0+] -> u32  (libnx sslConnectionGetIoTimeout)
        OUT(uint32_t, 0) = k->io_timeout;
        resp_size(resp, 4);
        LOG("[ssl] connection#%u GetIoTimeout -> %u\n", k->id, k->io_timeout);
        break;
    default:
        LOG("[ssl] connection cmd %u (unknown)\n", req->cmd);
        resp_size(resp, 0x40);  // (the generic stub's zeroed answer)
        break;
    }
}

// ------------------------------------------------------------------ the service
SERVICE("ssl", ssl_handler) {
    if (!ssl_trace()) {  // off: exactly the generic stub's answer and log line
        ipc_stub_handler(s, req, resp);
        return;
    }
    service_handler(req, resp);
}

// tests/ssl_trace_test.c calls the handler directly; the objects it returns carry their own handlers (invoked through
// Service.handler, as the runtime does).
void test_ssl(Service *s, IpcReq *req, IpcResp *resp) { ssl_handler(s, req, resp); }
