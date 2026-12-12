// sfdnsres (nn::socket::resolver::IResolver): the name lookups behind the guest's gethostbyname / getaddrinfo. Before this the service fell to runtime/ipc.c's stub, which answered
// every command with success and zero bytes.
//
// Request ids and the raw inputs are libnx's nx/source/services/sfdnsres.c (the client side of each command: its
// in-struct and buffer attributes) and Ryujinx's Ryujinx.HLE/HOS/Services/Sockets/Sfdnsres/IResolver.cs; the answers'
// formats are that file's serializers and libnx's resolver.c deserializers (_resolverDeserializeHostent /
// _resolverDeserializeAddrInfo), which is how the game's own SDK reads them back:
//
// Hostent (GetHostByNameRequest / GetHostByAddrRequest, [and their WithOptions forms]):
//   h_name with its NUL, the alias count (u32 BE), the aliases (each with its NUL), h_addrtype (u16 BE: 2),
//   h_length (u16 BE: 4), the address count (u32 BE), then the addresses: 4 bytes each, byte-reversed - the SDK reads
//   each as a u32 and byte-swaps it (ntohl) into the in_addr (seen live: sent as stored, a smoo.it server's address was
//   dialled reversed).
// Addrinfo chain (GetAddrInfoRequest / GetAddrInfoRequestWithOptions):
//   per entry the 0xBEEFCAFE magic, ai_flags, ai_family, ai_socktype, ai_protocol, ai_addrlen (u32 BE each), then
//   ai_addr (its ai_addrlen bytes; sockaddr_in for IPv4: sin_len, sin_family, sin_port, addr[4], 8 zeroes - Nintendo
//   swaps the sockaddr_in's fields recursively too, and libnx un-swaps them: sin_port = ntohs(field), s_addr =
//   ntohl(field), so the address goes out byte-reversed), then ai_canonname with its NUL; a u32 zero ends the list.
// Responses: (h_errno u32, errno u32, serialized size u32) for the hostent commands (Ryujinx: NetDbError, GaiError,
//   size), (errno u32, ret s32, serialized size u32) for getaddrinfo's. The errno field holds a GaiError (Ryujinx's
//   IResolver writes its GaiError enum there: NO_DATA for an unknown name, TRY_AGAIN for a timeout), which is what
//   gai_strerror is asked about - not one of the SDK's own errno values.
//
// The lookups run on the host's resolver (getaddrinfo / getnameinfo), off the guest cores (kernel_ungated_begin).
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"

#ifndef _WIN32
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#else
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

// ------------------------------------------------------------------ the test build
// `make test-bsd` defines BSD_TEST_NO_HOST_NETDB: the host resolver is replaced by tests/host_netdb.h's stand-ins (the
// test file's own definitions: localhost and 127.0.0.1 only), so sfdnsres's code below is compiled and driven exactly
// as in the runtime while the test needs no name server and answers the same on every machine.
#ifdef BSD_TEST_NO_HOST_NETDB
#include "host_netdb.h"
#define TEST_SHIM 1
#else
#define TEST_SHIM 0
#define HOST_GETADDRINFO getaddrinfo
#define HOST_FREEADDRINFO freeaddrinfo
#define HOST_GETNAMEINFO getnameinfo
#define HOST_GETSERVBYNAME getservbyname
#endif
#ifndef AI_PASSIVE
#define AI_PASSIVE 1
#endif
#ifndef NI_NAMEREQD
#define NI_NAMEREQD 8
#endif
#ifndef NI_NUMERICHOST
#define NI_NUMERICHOST 1
#endif
#ifndef NI_NUMERICSERV
#define NI_NUMERICSERV 2
#endif
#ifndef EAI_NODATA
#define EAI_NODATA (-1)
#endif
#ifndef EAI_NONAME
#define EAI_NONAME (-2)
#endif
#ifndef EAI_AGAIN
#define EAI_AGAIN (-3)
#endif
#ifndef EAI_FAIL
#define EAI_FAIL (-4)
#endif
#ifndef EAI_FAMILY
#define EAI_FAMILY (-6)
#endif
#ifndef EAI_MEMORY
#define EAI_MEMORY (-10)
#endif
#ifndef EAI_SYSTEM
#define EAI_SYSTEM (-11)
#endif
#ifndef EAI_SERVICE
#define EAI_SERVICE (-8)
#endif
#ifndef EAI_SOCKTYPE
#define EAI_SOCKTYPE (-7)
#endif

enum {
    H_SUCCESS = 0, H_HOST_NOT_FOUND = 1, H_TRY_AGAIN = 2, H_NO_RECOVERY = 3, H_NO_DATA = 4, H_NETDB_INTERNAL = -1,
};

// The SDK's gai error codes: the GaiError enum of Ryujinx's IResolver (its GetGaiStringErrorRequest switch) - the errno
// field of every resolver answer carries one of these, and gai_strerror is asked about it.
enum {
    GAI_OK = 0, GAI_ADDRESS_FAMILY = 1, GAI_AGAIN = 2, GAI_BADFLAGS = 3, GAI_FAIL = 4, GAI_FAMILY = 5, GAI_MEMORY = 6,
    GAI_NODATA = 7, GAI_NONAME = 8, GAI_SERVICE = 9, GAI_SOCKTYPE = 10, GAI_SYSTEM = 11, GAI_BADHINTS = 12,
    GAI_PROTOCOL = 13, GAI_OVERFLOW = 14,
};

static void put_be32(uint8_t **p, uint32_t v) {
    (*p)[0] = (uint8_t)(v >> 24), (*p)[1] = (uint8_t)(v >> 16), (*p)[2] = (uint8_t)(v >> 8), (*p)[3] = (uint8_t)v;
    *p += 4;
}

static void put_be16(uint8_t **p, uint16_t v) {
    (*p)[0] = (uint8_t)(v >> 8), (*p)[1] = (uint8_t)v;
    *p += 2;
}

// The guest's string in an input buffer ("" when empty or absent).
static void read_string(IpcBuf *b, char *dst, size_t cap) {
    dst[0] = 0;
    if (!b || !b->size) return;
    const char *s = (const char *)(uintptr_t)b->addr;
    size_t n = strnlen(s, b->size < cap - 1 ? b->size : cap - 1);
    memcpy(dst, s, n);
    dst[n] = 0;
}

// One lookup: the guest's name (or the one found for an address) and what the host said.
#define N_ADDR 8
typedef struct {
    char name[256];  // the guest's name (or the one the address resolved to)
    char canon[256]; // the host's canonical name, when it gave one (the answers' h_name / ai_canonname)
    uint8_t addr[N_ADDR][4];  // network order, as transmitted
    int naddr;
} Lookup;

// The host's answers, IPv4 only (the guest's resolver takes nothing else).
static void lookup_fill(Lookup *l, const struct addrinfo *ai) {
    l->naddr = 0;
    for (const struct addrinfo *a = ai; a && l->naddr < N_ADDR; a = a->ai_next) {
        if (a->ai_family != AF_INET || !a->ai_addr || a->ai_addrlen < (size_t)sizeof(struct sockaddr_in)) continue;
        memcpy(l->addr[l->naddr++], &((const struct sockaddr_in *)(const void *)a->ai_addr)->sin_addr.s_addr, 4);
    }
    if (ai && ai->ai_canonname && ai->ai_canonname[0]) {
        snprintf(l->canon, sizeof l->canon, "%s", ai->ai_canonname);
    }
}

// The hostent's h_name: the host's canonical name when it gave one, else the name the guest asked for.
static const char *lookup_name(const Lookup *l) { return l->canon[0] ? l->canon : l->name; }

// The hostent into `out` (room in bytes). Returns its size, or -1 when it doesn't fit.
static long serialize_hostent(uint8_t *out, size_t room, const Lookup *l) {
    const char *name = lookup_name(l);
    size_t namelen = strlen(name) + 1;
    size_t need = namelen + 4 + 2 + 2 + 4 + (size_t)l->naddr * 4;
    if (!out || need > room) return -1;
    uint8_t *p = out;
    memcpy(p, name, namelen), p += namelen;
    put_be32(&p, 0);  // h_aliases: none
    put_be16(&p, 2);  // h_addrtype: AF_INET
    put_be16(&p, 4);  // h_length
    put_be32(&p, (uint32_t)l->naddr);
    // (byte-reversed, as in the addrinfo chain below: the SDK reads each address as a big-endian u32 and stores it with
    // ntohl, so bytes sent as stored came out reversed - piplup.smoo.it 87.106.63.108 was dialled as 108.63.106.87)
    for (int i = 0; i < l->naddr; i++, p += 4)
        for (int k = 0; k < 4; k++) p[k] = l->addr[i][3 - k];
    return (long)(p - out);
}

// The serialized addrinfo chain's size (the entries and the sentinel), for the buffer check.
static size_t addr_infos_size(const Lookup *l, int port, bool canon) {
    size_t canonlen = canon ? strlen(lookup_name(l)) + 1 : 1;
    return (size_t)l->naddr * (24 + 16 + canonlen) + 4;
}

// The guest's addrinfo chain into `out`, as above. Returns its size, or -1 when it doesn't fit.
static long serialize_addr_infos(uint8_t *out, size_t room, const Lookup *l, int port, bool canon) {
    size_t need = addr_infos_size(l, port, canon);
    if (!out || need > room) return -1;
    uint8_t *p = out;
    for (int i = 0; i < l->naddr; i++) {
        put_be32(&p, 0xBEEFCAFEu);
        put_be32(&p, 0);    // ai_flags
        put_be32(&p, 2);    // ai_family: AF_INET
        put_be32(&p, 0);    // ai_socktype (as Ryujinx sends it: any)
        put_be32(&p, 0);    // ai_protocol
        put_be32(&p, 16);   // ai_addrlen
        // sockaddr_in as libnx's _resolverDeserializeAddrInfo reads it: sin_port = ntohs(field), s_addr = ntohl(field).
        p[0] = 16;  // sin_len (libnx sets 6; the console's own serializer sends its 16-byte struct as it is)
        p[1] = 2;   // sin_family
        p[2] = (uint8_t)(port >> 8);  // (network order, stored: ntohs gives the port)
        p[3] = (uint8_t)port;
        for (int k = 0; k < 4; k++) p[4 + k] = l->addr[i][3 - k];  // (byte-reversed: libnx reads s_addr with ntohl)
        memset(p + 8, 0, 8);
        p += 16;
        if (canon) {
            size_t n = strlen(lookup_name(l)) + 1;
            memcpy(p, lookup_name(l), n);
            p += n;
        } else *p++ = 0;
    }
    put_be32(&p, 0);  // the sentinel
    return (long)(p - out);
}

// The host's getaddrinfo error as the guest's (h_errno, errno) for the hostent commands: Ryujinx's IResolver (11001
// HOST_NOT_FOUND + NO_DATA, 11002 TRY_AGAIN, 11003 NO_RECOVERY, 11004 NO_DATA, 10060 AGAIN), whose Winsock error
// numbers this switch's errors stand for.
static void host_gai_to_hostent_error(int gai, int32_t *h, int32_t *errno_) {
    *h = H_HOST_NOT_FOUND;
    *errno_ = GAI_NODATA;
    switch (gai) {
    case 0: *h = H_SUCCESS, *errno_ = GAI_OK; break;
#ifdef EAI_AGAIN
    case EAI_AGAIN: *h = H_TRY_AGAIN, *errno_ = GAI_AGAIN; break;
#endif
#ifdef EAI_FAIL
    case EAI_FAIL: *h = H_NO_RECOVERY, *errno_ = GAI_FAIL; break;
#endif
    case EAI_NONAME: *h = H_HOST_NOT_FOUND, *errno_ = GAI_NODATA; break;
#ifdef EAI_NODATA
    case EAI_NODATA: *h = H_NO_DATA, *errno_ = GAI_NODATA; break;
#endif
#ifdef EAI_MEMORY
    case EAI_MEMORY: *h = H_NETDB_INTERNAL, *errno_ = GAI_MEMORY; break;
#endif
    default: *h = H_NETDB_INTERNAL, *errno_ = GAI_FAIL; break;
    }
}

// The host's getaddrinfo error as the guest's GaiError (the errno field of GetAddrInfoRequest): Ryujinx's
// ConvertSocketErrorCodeToGaiError and GetAddrInfoRequestImpl's start (AddressFamily, then NoData for an unknown name).
static int32_t host_gai_to_gai(int gai) {
    switch (gai) {
    case 0: return GAI_OK;
#ifdef EAI_AGAIN
    case EAI_AGAIN: return GAI_AGAIN;
#endif
    case EAI_NONAME: return GAI_NODATA;
#ifdef EAI_NODATA
    case EAI_NODATA: return GAI_NODATA;
#endif
#ifdef EAI_FAIL
    case EAI_FAIL: return GAI_FAIL;
#endif
#ifdef EAI_FAMILY
    case EAI_FAMILY: return GAI_FAMILY;
#endif
#ifdef EAI_MEMORY
    case EAI_MEMORY: return GAI_MEMORY;
#endif
#ifdef EAI_SERVICE
    case EAI_SERVICE: return GAI_SERVICE;
#endif
#ifdef EAI_SOCKTYPE
    case EAI_SOCKTYPE: return GAI_SOCKTYPE;
#endif
#ifdef EAI_SYSTEM
    case EAI_SYSTEM: return GAI_SYSTEM;
#endif
    default: return GAI_FAIL;
    }
}

// The host lookup itself, off the guest cores (it may wait on a name server); *ai is freed by host_lookup_free.
static int host_lookup(const char *node, const char *service, int family, int socktype, int flags,
                       struct addrinfo **ai) {
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = family;
    hints.ai_socktype = socktype;
    hints.ai_flags = flags;
    int rc;
    kernel_ungated_begin();
#if TEST_SHIM
    rc = host_getaddrinfo(node && node[0] ? node : NULL, service && service[0] ? service : NULL, &hints, ai);
#else
    rc = HOST_GETADDRINFO(node && node[0] ? node : NULL, service && service[0] ? service : NULL, &hints, ai);
#endif
    kernel_ungated_end();
    return rc;
}

static void host_lookup_free(struct addrinfo *ai) {
    if (!ai) return;
#if TEST_SHIM
    host_freeaddrinfo(ai);
#else
    HOST_FREEADDRINFO(ai);
#endif
}

// "1027" -> 1027; a service name through the host's own table ("http" -> 80); anything else 0.
static int service_port(const char *service) {
    if (!service[0]) return 0;
    char *end = NULL;
    long v = strtol(service, &end, 10);
    if (end && !*end && v > 0 && v < 65536) return (int)v;
#if TEST_SHIM
    struct servent *se = host_getservbyname(service, NULL);
#else
    struct servent *se = HOST_GETSERVBYNAME(service, NULL);
#endif
    return se ? (int)ntohs((uint16_t)se->s_port) : 0;
}

// GetHostByNameRequest (2, 10) / GetHostByAddrRequest (3, 11): the name (or the address) in -> (h_errno, errno, size)
// with the serialized hostent into the output buffer. Ryujinx: a name over 255 bytes is HOST_NOT_FOUND; a host found
// without an IPv4 address is NO_DATA (its h_errno; the errno stays what it started as).
static void do_hostent(IpcReq *req, IpcResp *resp, bool by_addr) {
    int32_t h = H_SUCCESS, errnum = GAI_OK;
    uint32_t size = 0;
    IpcBuf *in = in_buf(req, 0), *out = out_buf(req, 0);
    Lookup l;
    memset(&l, 0, sizeof l);
    struct addrinfo *ai = NULL;
    int rc = 0;
    if (!by_addr) {
        read_string(in, l.name, sizeof l.name);
        if (strlen(l.name) > 255) {  // (the buffer can't hold one: HOST_NOT_FOUND, as Ryujinx)
            h = H_HOST_NOT_FOUND;
        } else
            rc = host_lookup(l.name, NULL, AF_INET, 0, 0, &ai);
    } else {
        uint32_t alen = req->data_size >= 4 ? IN(uint32_t, 0) : 0;
        if (!in || alen != 4 || in->size < 4) {
            h = H_NO_DATA;  // (not an IPv4 address: Ryujinx: NoAddress)
        } else {
            struct sockaddr_in sa;
            memset(&sa, 0, sizeof sa);
            sa.sin_family = AF_INET;
            memcpy(&sa.sin_addr.s_addr, (const void *)(uintptr_t)in->addr, 4);
            char host[256];
            kernel_ungated_begin();
#if TEST_SHIM
            rc = host_getnameinfo((const struct sockaddr *)&sa, sizeof sa, host, sizeof host, NULL, 0, NI_NAMEREQD);
#else
            rc = HOST_GETNAMEINFO((const struct sockaddr *)&sa, (socklen_t)sizeof sa, host, sizeof host, NULL, 0,
                                  NI_NAMEREQD);
#endif
            kernel_ungated_end();
            if (rc == 0) {
                snprintf(l.name, sizeof l.name, "%s", host);
                rc = host_lookup(l.name, NULL, AF_INET, 0, 0, &ai);
            } else if (rc == EAI_SYSTEM) {
                rc = EAI_FAIL;  // (Ryujinx: an address with no name is HOST_NOT_FOUND)
            }
        }
    }
    if (h == H_SUCCESS) {
        if (rc) {
            host_gai_to_hostent_error(rc, &h, &errnum);
        } else {
            lookup_fill(&l, ai);
            if (!l.naddr) {
                h = H_NO_DATA;  // (no IPv4 address, as Ryujinx's NoAddress)
            } else {
                long n = serialize_hostent(out ? (uint8_t *)(uintptr_t)out->addr : NULL, out ? out->size : 0, &l);
                if (n < 0) h = H_NETDB_INTERNAL, errnum = GAI_OVERFLOW;  // (Ryujinx: Overflow)
                else size = (uint32_t)n;
            }
        }
    }
    host_lookup_free(ai);
    LOG("[sfdnsres] GetHostBy%s %s: h_errno %d, errno %d, %u bytes\n", by_addr ? "Addr" : "Name",
        by_addr ? "(address)" : l.name, h, errnum, size);
    OUT(int32_t, 0) = h;
    OUT(int32_t, 4) = errnum;
    OUT(uint32_t, 8) = size;
    resp_size(resp, 12);
}

// GetHostStringError (4) / GetGaiStringError (5): (err) -> its text in the output buffer, '\0' ended.
static void do_error_string(IpcReq *req, IpcResp *resp, bool gai) {
    int32_t err = IN(int32_t, 0);
    const char *s;
    if (!gai) {
        switch (err) {
        case H_SUCCESS: s = "Resolver Error 0 (no error)"; break;
        case H_HOST_NOT_FOUND: s = "Unknown host"; break;
        case H_TRY_AGAIN: s = "Host name lookup failure"; break;
        case H_NO_RECOVERY: s = "Unknown server error"; break;
        case H_NO_DATA: s = "No address associated with name"; break;
        case H_NETDB_INTERNAL: s = "Resolver internal error"; break;
        default: s = err <= H_NETDB_INTERNAL ? "Resolver internal error" : "Unknown resolver error"; break;
        }
    } else {
        if (err > GAI_OVERFLOW) err = GAI_OVERFLOW;  // (Ryujinx: errorCode > Max is Max)
        switch (err) {
        case GAI_OK: s = "Success"; break;
        case GAI_ADDRESS_FAMILY: s = "Address family for hostname not supported"; break;
        case GAI_AGAIN: s = "Temporary failure in name resolution"; break;
        case GAI_BADFLAGS: s = "Invalid value for ai_flags"; break;
        case GAI_FAIL: s = "Non-recoverable failure in name resolution"; break;
        case GAI_FAMILY: s = "ai_family not supported"; break;
        case GAI_MEMORY: s = "Memory allocation failure"; break;
        case GAI_NODATA: s = "No address associated with hostname"; break;
        case GAI_NONAME: s = "hostname nor servname provided, or not known"; break;
        case GAI_SERVICE: s = "servname not supported for ai_socktype"; break;
        case GAI_SOCKTYPE: s = "ai_socktype not supported"; break;
        case GAI_SYSTEM: s = "System error returned in errno"; break;
        case GAI_BADHINTS: s = "Invalid value for hints"; break;
        case GAI_PROTOCOL: s = "Resolved protocol is unknown"; break;
        case GAI_OVERFLOW: s = "Argument buffer overflow"; break;
        default: s = "Unknown error"; break;
        }
    }
    IpcBuf *b = out_buf(req, 0);
    if (!b || b->size < strlen(s) + 1) resp->result = MAKE_RESULT(1, 1);  // (NotAllocated, as the console's answer)
    else memcpy((void *)(uintptr_t)b->addr, s, strlen(s) + 1);
}

// The hints' family and socktype (the first entry's, as the guest serialized them), when the guest sent them.
static void read_hints(IpcBuf *b, int *family, int *socktype, int *flags) {
    *family = AF_INET;
    *socktype = 0;
    *flags = 0;
    if (!b || b->size < 24) return;
    const uint8_t *p = (const uint8_t *)(uintptr_t)b->addr;
    uint32_t magic = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
    if (magic != 0xBEEFCAFEu) return;
    int32_t f = (int32_t)(((uint32_t)p[4] << 24) | ((uint32_t)p[5] << 16) | ((uint32_t)p[6] << 8) | p[7]);
    int32_t fam = (int32_t)(((uint32_t)p[8] << 24) | ((uint32_t)p[9] << 16) | ((uint32_t)p[10] << 8) | p[11]);
    int32_t st = (int32_t)(((uint32_t)p[12] << 24) | ((uint32_t)p[13] << 16) | ((uint32_t)p[14] << 8) | p[15]);
    *flags = f;
    *family = fam == 2 || fam == 0 ? AF_INET : fam;  // (IPv4 only: what this resolver answers)
    *socktype = st == 1 ? SOCK_STREAM : st == 2 ? SOCK_DGRAM : 0;
}

// GetAddrInfoRequest (6) / GetAddrInfoRequestWithOptions (12): the node, service and hints in, the chain out ->
// (errno, ret, size). ret is the getaddrinfo result the SDK reports (0, or its GaiError); errno Ryujinx's start value
// when the lookup failed (AddressFamily), unchanged otherwise.
static void do_addr_info(IpcReq *req, IpcResp *resp) {
    char node[256] = "", service[16] = "";
    IpcBuf *out = out_buf(req, 0);
    read_string(in_buf(req, 0), node, sizeof node);
    read_string(in_buf(req, 1), service, sizeof service);
    int family, socktype, flags;
    read_hints(in_buf(req, 2), &family, &socktype, &flags);
    int32_t errnum = GAI_ADDRESS_FAMILY, ret = 0, size = 0;
    struct addrinfo *ai = NULL;
    if (strlen(node) > 255) {  // (Ryujinx: the name check before the lookup)
        errnum = GAI_NODATA;
    } else {
        int rc = host_lookup(node, service, family, socktype, flags & AI_NUMERICHOST, &ai);
        if (rc) {
            ret = host_gai_to_gai(rc);
            errnum = rc == EAI_SYSTEM ? GAI_SYSTEM : GAI_ADDRESS_FAMILY;
        } else {
            Lookup l;
            memset(&l, 0, sizeof l);
            snprintf(l.name, sizeof l.name, "%s", node);
            lookup_fill(&l, ai);
            bool canon = l.canon[0] != 0;
            if (!l.naddr) {
                ret = GAI_NODATA;  // (Ryujinx: NoData)
            } else {
                long n = serialize_addr_infos(out ? (uint8_t *)(uintptr_t)out->addr : NULL, out ? out->size : 0, &l,
                                              service_port(service), canon);
                if (n < 0) ret = GAI_OVERFLOW;  // (the answer buffer is too small)
                else size = (int32_t)n;
            }
        }
    }
    host_lookup_free(ai);
    LOG("[sfdnsres] GetAddrInfo %s %s: errno %d, ret %d, %d bytes\n", node, service, errnum, ret, size);
    OUT(int32_t, 0) = errnum;
    OUT(int32_t, 4) = ret;
    OUT(uint32_t, 8) = (uint32_t)size;
    resp_size(resp, 12);
}

// GetNameInfoRequest (7): (flags, cancel, pid), the guest's sockaddr_in in, host and service out -> (errno, ret).
static void do_name_info(IpcReq *req, IpcResp *resp) {
    int32_t flags = IN(int32_t, 0);
    int32_t errnum = GAI_ADDRESS_FAMILY, ret = 0;
    IpcBuf *sa = in_buf(req, 0), *host = out_buf(req, 0), *serv = out_buf(req, 1);
    char hname[256] = "", sname[16] = "";
    if (!sa || sa->size < 16) {
        ret = GAI_NONAME;
        errnum = GAI_SYSTEM;
    } else {
        kernel_ungated_begin();
#if TEST_SHIM
        int r = host_getnameinfo((const struct sockaddr *)(uintptr_t)sa->addr, (unsigned)sa->size, hname, sizeof hname,
                                 sname, sizeof sname, flags);
#else
        int r = HOST_GETNAMEINFO((const struct sockaddr *)(uintptr_t)sa->addr, (socklen_t)sa->size, hname, sizeof hname,
                                 sname, sizeof sname, flags);
#endif
        kernel_ungated_end();
        if (r) {
            ret = host_gai_to_gai(r);
            if (r == EAI_SYSTEM) errnum = GAI_SYSTEM;
        } else {
            errnum = GAI_OK;
            if (host && host->size) snprintf((char *)(uintptr_t)host->addr, host->size, "%s", hname);
            if (serv && serv->size) snprintf((char *)(uintptr_t)serv->addr, serv->size, "%s", sname);
        }
    }
    OUT(int32_t, 0) = errnum;
    OUT(int32_t, 4) = ret;
    resp_size(resp, 8);
}

static void sfdnsres_handler(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0:   // SetDnsAddressesPrivateRequest: stubbed from 2.0.0 on (Ryujinx: NotAllocated, 1/1)
        resp->result = MAKE_RESULT(1, 1);
        break;
    case 1:   // GetDnsAddressPrivateRequest: the same
        resp->result = MAKE_RESULT(1, 1);
        break;
    case 2: do_hostent(req, resp, false); break;  // GetHostByNameRequest
    case 3: do_hostent(req, resp, true); break;   // GetHostByAddrRequest
    case 4: do_error_string(req, resp, false); break;
    case 5: do_error_string(req, resp, true); break;
    case 6: do_addr_info(req, resp); break;       // GetAddrInfoRequest
    case 7: do_name_info(req, resp); break;       // GetNameInfoRequest
    case 8:  // GetCancelHandleRequest: (u64 pid) -> u32; every lookup finishes inside its own call here
        OUT(uint32_t, 0) = 0;
        resp_size(resp, 4);
        break;
    case 9: break;   // CancelRequest: (u32 handle, pad, u64 pid) -> nothing
    case 10: do_hostent(req, resp, false); break;  // GetHostByNameRequestWithOptions (the options are ignored)
    case 11: do_hostent(req, resp, true); break;   // GetHostByAddrRequestWithOptions
    case 12: do_addr_info(req, resp); break;       // GetAddrInfoRequestWithOptions
    default:
        LOG("[sfdnsres] unknown cmd %u (in %u bytes) -> EOPNOTSUPP\n", req->cmd, req->data_size);
        OUT(int32_t, 0) = GAI_SYSTEM;
        OUT(int32_t, 4) = 95;  // EOPNOTSUPP: never a silent success
        resp_size(resp, 8);
        break;
    }
}

SERVICE("sfdnsres", sfdnsres) { sfdnsres_handler(s, req, resp); }

// tests/bsd_test.c calls the handler directly.
void test_sfdnsres(Service *s, IpcReq *req, IpcResp *resp) { sfdnsres_handler(s, req, resp); }
