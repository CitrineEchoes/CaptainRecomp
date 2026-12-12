// bsd:u / bsd:s (nn::socket::sf::IClient) on host sockets: the game's own network stack (an online mod's play is a
// TCP client to a server on port 1027). Before this the service fell to runtime/ipc.c's stub, which answered every
// command with success and zeros: a socket fd of 0 that was never a socket.
//
// The guest's nn::socket SDK speaks the FreeBSD API (Switchbrew "Sockets services"):
//   - sockaddr_in is {u8 sin_len = 16, u8 sin_family = 2, u16 sin_port (network order), u8 sin_addr[4], u8 zero[8]}
//     (Ryujinx BsdSockAddr, libnx's FreeBSD headers). A mod's own socket code fills it in with
//     sin_family = InetHtons(AF_INET), i.e. network order: 0x02 0x00 in memory either way on this host, so both work.
//   - fd_set is FreeBSD's: 1024 bits, 0x80 bytes.
//   - MSG_* and SOL_SOCKET (0xFFFF) with the SO_* / TCP_* numbers are FreeBSD's (Ryujinx BsdSocketOption /
//     BsdSocketFlags; an online mod's include/syssocket/sockdefines.h for the ones it names).
//   - pollfd is {int fd; short events, revents} (Ryujinx PollEventData); POLLIN..POLLNVAL are the host's numbers.
//   - fcntl's O_NONBLOCK is 0x800 (libnx O_NONBLOCK_NX, Ryujinx's Fcntl: F_GETFL 3 answers 0x800, F_SETFL 4 takes it).
//   - ioctl's FIONREAD / FIONBIO go by their FreeBSD _IOC encoding: libnx's bsdIoctl sends an input buffer of
//     IOCPARM_LEN(request) bytes for IOC_IN and an output one for IOC_OUT.
//   - Select's asks are (nfds, timeout) with three sets in and the same three out (libnx sends them twice); the
//     timeout is libnx's BsdSelectTimeval {s64 sec, s64 usec, bool is_null}. Answers are (ret, bsd_errno), and on
//     success more: a length (RecvFrom / Accept / GetSockName / GetPeerName) or a size (never on an error).
// The errno values are Linux's: the Switch's libc takes errno.h from bionic (Switchbrew: "the errno macro definitions
// being in use actually come from Linux (and not from FreeBSD as one would expect!)"; Ryujinx's LinuxError is the table
// the console's numbers come from). ENOTSOCK=88, ECONNREFUSED=111, EWOULDBLOCK=EAGAIN=11, EINPROGRESS=115, and so on;
// the host's errno and Winsock's WSAE* are both mapped there (bsd_errno).
//
// Command ids, input layouts and the (i32 ret, u32 errno, ...) responses are libnx's nx/source/services/bsd.c and
// Ryujinx's Ryujinx.HLE/HOS/Services/Sockets/Bsd/IClient.cs, checked command by command.
//
// Guest fds are this file's own table (BSD_MAX_FDS), never host fds. Every host call that can block runs off the guest
// core gate (kernel_ungated_begin / _end, rt.h). Such a call on a blocking guest socket sits in the host kernel until
// data or an error comes (the host socket is blocking too), so a reboot ends it by shutting and closing every host
// socket: bsd_reboot_stop, which this file registers as an unwind hook (rt.h rt_unwind_hook), so kernel_stop_threads
// runs it as unwinding starts, before it joins the guest threads. The call then answers EOF or an error, its thread
// returns through the svc and reaches the reboot's safe point.
//
// The service's own test (tests/bsd_test.c, `make test-bsd`) drives these handlers without the kernel: guest addresses
// are host addresses (runtime/cpu.h), so its buffers are plain memory too.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#endif

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"

// ------------------------------------------------------------------ host sockets
// The platform-specific calls sit behind the bsd_host_* wrappers at the top of the file (Winsock2's socket type is
// UINT_PTR, so it rides in bsd_socket_t and never in an int), so the Windows build compiles in principle; only Linux
// is built and tested here.
#ifdef _WIN32
typedef SOCKET bsd_socket_t;
#define BSD_NO_SOCKET INVALID_SOCKET
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
typedef int bsd_socket_t;
#define BSD_NO_SOCKET (-1)
#endif

static void bsd_host_init(void) {
#ifdef _WIN32
    static bool started;
    if (!started) {
        WSADATA d;
        started = WSAStartup(MAKEWORD(2, 2), &d) == 0;
    }
#endif
}

static void bsd_host_close(bsd_socket_t s) {
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}

static void bsd_host_shutdown(bsd_socket_t s, int how) {  // how: 0 reads, 1 writes, 2 both
#ifdef _WIN32
    shutdown(s, how == 0 ? SD_RECEIVE : how == 1 ? SD_SEND : SD_BOTH);
#else
    shutdown(s, how == 0 ? SHUT_RD : how == 1 ? SHUT_WR : SHUT_RDWR);
#endif
}

static int bsd_host_error(void) {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

static void bsd_host_nonblock(bsd_socket_t s, bool on) {
#ifdef _WIN32
    u_long v = on ? 1 : 0;
    ioctlsocket(s, FIONBIO, &v);
#else
    int fl = fcntl(s, F_GETFL, 0);
    if (fl >= 0) fcntl(s, F_SETFL, on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
#endif
}

static long bsd_host_avail(bsd_socket_t s) {  // bytes a receive can take now (FIONREAD); -1: the host can't say
#ifdef _WIN32
    u_long n = 0;
    return ioctlsocket(s, FIONREAD, &n) == 0 ? (long)n : -1;
#else
    int n = 0;
    return ioctl(s, FIONREAD, &n) == 0 ? n : -1;
#endif
}

// A new host socket; BSD_NO_SOCKET with bsd_host_error() on failure.
static bsd_socket_t bsd_host_socket(int host_type, int host_proto) { return socket(AF_INET, host_type, host_proto); }

static bool bsd_host_sock_ok(bsd_socket_t s) { return s != BSD_NO_SOCKET; }

// Host errors as the guest's errno (Linux's numbers: the Switch's libc is bionic's, see the top).
static int bsd_errno(int e) {
#ifdef _WIN32
    switch (e) {
    case 0: return 0;
    case WSAEWOULDBLOCK: return 11;       // EAGAIN / EWOULDBLOCK
    case WSAEINPROGRESS: return 115;      // EINPROGRESS
    case WSAEALREADY: return 114;         // EALREADY
    case WSAENOTSOCK: return 88;          // ENOTSOCK
    case WSAECONNREFUSED: return 111;     // ECONNREFUSED
    case WSAECONNRESET: return 104;       // ECONNRESET
    case WSAECONNABORTED: return 103;     // ECONNABORTED
    case WSAETIMEDOUT: return 110;        // ETIMEDOUT
    case WSAEHOSTUNREACH: return 113;     // EHOSTUNREACH
    case WSAENETUNREACH: return 101;      // ENETUNREACH
    case WSAENETDOWN: return 100;         // ENETDOWN
    case WSAEISCONN: return 106;          // EISCONN
    case WSAENOTCONN: return 107;         // ENOTCONN
    case WSAEADDRINUSE: return 98;        // EADDRINUSE
    case WSAEADDRNOTAVAIL: return 99;     // EADDRNOTAVAIL
    case WSAEINVAL: return 22;            // EINVAL
    case WSAEBADF: return 9;              // EBADF
    case WSAEACCES: return 13;            // EACCES
    case WSAENOBUFS: return 105;          // ENOBUFS
    case WSAEMSGSIZE: return 90;          // EMSGSIZE
    case WSAEAFNOSUPPORT: return 97;      // EAFNOSUPPORT
    case WSAEPROTONOSUPPORT: return 93;   // EPROTONOSUPPORT
    case WSAEOPNOTSUPP: return 95;        // EOPNOTSUPP
    case WSAEMFILE: return 24;            // EMFILE
    case WSAEHOSTDOWN: return 112;        // EHOSTDOWN
    case WSAENETRESET: return 102;        // ENETRESET
    case WSAEDESTADDRREQ: return 89;      // EDESTADDRREQ
    default: return 5;                    // EIO: nothing closer for the rest
    }
#else
    switch (e) {
    case 0: return 0;
    case EAGAIN: return 11;               // (EWOULDBLOCK is EAGAIN here)
    case EINPROGRESS: return 115;
    case EALREADY: return 114;
    case EINTR: return 4;
    case ENOTSOCK: return 88;
    case ECONNREFUSED: return 111;
    case ECONNRESET: return 104;
    case ECONNABORTED: return 103;
    case ETIMEDOUT: return 110;
    case EHOSTUNREACH: return 113;
    case ENETUNREACH: return 101;
    case ENETDOWN: return 100;
    case ENETRESET: return 102;
    case EISCONN: return 106;
    case ENOTCONN: return 107;
    case EDESTADDRREQ: return 89;
    case EADDRINUSE: return 98;
    case EADDRNOTAVAIL: return 99;
    case EINVAL: return 22;
    case EBADF: return 9;
    case EACCES: return 13;
    case EPERM: return 1;
    case ENOENT: return 2;
    case EIO: return 5;
    case ENXIO: return 6;
    case ENAMETOOLONG: return 36;
    case ENOBUFS: return 105;
    case EMSGSIZE: return 90;
    case ENOPROTOOPT: return 92;
    case EPROTONOSUPPORT: return 93;
    case EAFNOSUPPORT: return 97;
    case EOPNOTSUPP: return 95;
    case EPIPE: return 32;
    case EMFILE: return 24;
    case ENFILE: return 23;
    case ENOMEM: return 12;
    case EFAULT: return 14;
    case ENODEV: return 19;
    case ENOEXEC: return 8;
    case ESHUTDOWN: return 108;
    case ENOMSG: return 42;
    case ENODATA: return 61;
    case ENOSR: return 63;
    case ENOSTR: return 60;
    case EOVERFLOW: return 75;
    case ETXTBSY: return 26;
    default: return e > 0 && e < 0x2000 ? e : 5;  // (beyond these, the guest's numbers are the host's)
    }
#endif
}

// "1.2.3.4" of a host-order address, for the connect/close log lines only.
static const char *ip4_text(uint32_t host_order, char *buf, size_t cap) {
    snprintf(buf, cap, "%u.%u.%u.%u", (unsigned)((host_order >> 24) & 0xFF), (unsigned)((host_order >> 16) & 0xFF),
             (unsigned)((host_order >> 8) & 0xFF), (unsigned)(host_order & 0xFF));
    return buf;
}

// ------------------------------------------------------------------ the guest's ABI
typedef struct __attribute__((packed)) {
    uint8_t len, family;  // 16, 2 (AF_INET)
    uint16_t port;        // network order, stored as it is (sin_port is a u16 in network order on the host too)
    uint8_t addr[4];
    uint8_t zero[8];
} GSockAddr;
_Static_assert(sizeof(GSockAddr) == 16, "sockaddr_in");

// The guest's numbers (FreeBSD's, see the top).
enum {
    G_AF_UNSPEC = 0, G_AF_INET = 2, G_AF_INET6 = 28,
    G_SOCK_STREAM = 1, G_SOCK_DGRAM = 2, G_SOCK_RAW = 3, G_SOCK_RDM = 4, G_SOCK_SEQPACKET = 5,
    G_SOCK_TYPE_MASK = 0xFFFFFFF,
    // (every one is spelled out: a guest errno without its own G_ name would silently be the host's E... value)
    G_EPERM = 1, G_ENOENT = 2, G_EINTR = 4, G_EIO = 5, G_ENXIO = 6, G_EBADF = 9, G_EAGAIN = 11, G_ENOMEM = 12,
    G_EACCES = 13, G_EFAULT = 14, G_EBUSY = 16, G_EEXIST = 17, G_ENODEV = 19, G_EINVAL = 22, G_ENFILE = 23,
    G_EMFILE = 24, G_EPIPE = 32, G_ENAMETOOLONG = 36, G_ENOSYS = 38, G_ENOMSG = 42, G_ENODATA = 61, G_EOVERFLOW = 75,
    G_EDESTADDRREQ = 89, G_EMSGSIZE = 90, G_ENOPROTOOPT = 92, G_EPROTONOSUPPORT = 93, G_EOPNOTSUPP = 95,
    G_EAFNOSUPPORT = 97, G_EADDRINUSE = 98, G_EADDRNOTAVAIL = 99, G_ENETDOWN = 100, G_ENETUNREACH = 101,
    G_ENETRESET = 102, G_ECONNABORTED = 103, G_ECONNRESET = 104, G_ENOBUFS = 105, G_EISCONN = 106, G_ENOTCONN = 107,
    G_ESHUTDOWN = 108, G_ETIMEDOUT = 110, G_ECONNREFUSED = 111, G_EHOSTDOWN = 112, G_EHOSTUNREACH = 113,
    G_EALREADY = 114, G_EINPROGRESS = 115, G_ESTALE = 116, G_EDQUOT = 122,
    G_ENOTSUP = 95,  // (the alias of EOPNOTSUPP, named for code that uses that spelling)
};
// FreeBSD SO_* / IP_* / TCP_* (Ryujinx BsdSocketOption). SOL_SOCKET 0xFFFF; IPPROTO_TCP 6, TCP_NODELAY 1 and the other
// TCP_* numbers agree with the host's for the ones this table serves (SMOO-Plus' sockdefines.h carries the same list).
enum {
    G_SOL_SOCKET = 0xFFFF,
    G_SO_DEBUG = 1, G_SO_ACCEPTCONN = 2, G_SO_REUSEADDR = 4, G_SO_KEEPALIVE = 8, G_SO_DONTROUTE = 0x10,
    G_SO_BROADCAST = 0x20, G_SO_USELOOPBACK = 0x40, G_SO_LINGER = 0x80, G_SO_OOBINLINE = 0x100, G_SO_REUSEPORT = 0x200,
    G_SO_TIMESTAMP = 0x400, G_SO_NOSIGPIPE = 0x800,
    G_SO_SNDBUF = 0x1001, G_SO_RCVBUF = 0x1002, G_SO_SNDLOWAT = 0x1003, G_SO_RCVLOWAT = 0x1004, G_SO_SNDTIMEO = 0x1005,
    G_SO_RCVTIMEO = 0x1006, G_SO_ERROR = 0x1007, G_SO_TYPE = 0x1008, G_SO_PROTOCOL = 0x1016,
    G_IPPROTO_IP = 0, G_IP_TOS = 3, G_IP_TTL = 4, G_IP_MULTICAST_IF = 9, G_IP_MULTICAST_TTL = 10,
    G_IP_MULTICAST_LOOP = 11, G_IP_ADD_MEMBERSHIP = 12, G_IP_DROP_MEMBERSHIP = 13,
    G_IPPROTO_TCP = 6, G_TCP_NODELAY = 1, G_TCP_MAXSEG = 2, G_TCP_NOPUSH = 4, G_TCP_NOOPT = 8, G_TCP_MD5SIG = 16,
    G_TCP_INFO = 32, G_TCP_CONGESTION = 64, G_TCP_KEEPINIT = 128, G_TCP_KEEPIDLE = 256, G_TCP_KEEPINTVL = 512,
    G_TCP_KEEPCNT = 1024,
    G_IPPROTO_UDP = 17,
};
// FreeBSD MSG_* (Ryujinx BsdSocketFlags) and the POLL* bits (Ryujinx PollEventTypeMask: the host's numbers).
enum {
    G_MSG_OOB = 1, G_MSG_PEEK = 2, G_MSG_DONTROUTE = 4, G_MSG_EOR = 8, G_MSG_TRUNC = 0x10, G_MSG_CTRUNC = 0x20,
    G_MSG_WAITALL = 0x40, G_MSG_DONTWAIT = 0x80, G_MSG_NOSIGNAL = 0x20000,
    G_POLLIN = 1, G_POLLPRI = 2, G_POLLOUT = 4, G_POLLERR = 8, G_POLLHUP = 0x10, G_POLLNVAL = 0x20,
    G_POLL_ALL = 0x3F,
};
// fcntl(F_GETFL / F_SETFL) with the SDK's O_NONBLOCK (libnx O_NONBLOCK_NX 0x800; Ryujinx: F_GETFL 3, F_SETFL 4).
enum { G_F_GETFL = 3, G_F_SETFL = 4, G_O_NONBLOCK = 0x800 };
// Socket()'s type holds creation flags from bit 28 (Ryujinx BsdSocketCreationFlags: NonBlocking = 2 << 28).
#define G_CREATE_FLAGS(t) ((uint32_t)(t) >> 28)
#define G_CREATE_NONBLOCK 2u
// The ioctls served, by their FreeBSD _IOC encoding. FIONREAD = _IOR('f', 127, int) = 0x4004667F (an output of 4
// bytes), FIONBIO = _IOW('f', 126, int) = 0x8004667E (an input of 4) - libnx sends whichever buffers the request's
// direction bits name, with IOCPARM_LEN(request) bytes; FreeBSD 12's FIONWRITE = _IOR('f', 121, u_long) =
// 0x40046679 is in Switchbrew's whitelist too, and answers 0 here (host sockets don't expose the send queue).
#define G_FIONBIO 0x8004667Eu
#define G_FIONREAD 0x4004667Fu
#define G_FIONWRITE 0x40046679u
#define G_IOC_DIR_MASK 0xC0000000u
#define G_IOCPARM_LEN(r) (((r) >> 16) & 0x1FFFu)

// Select's timeout: a FreeBSD timeval (s64 sec, s64 usec) and whether it was NULL (libnx's BsdSelectTimeval: tv,
// is_null).
typedef struct __attribute__((packed)) {
    int64_t sec, usec;
    uint8_t is_null;
} GSelectTimeval;
_Static_assert(sizeof(GSelectTimeval) == 17, "BsdSelectTimeval");

// The guest's pollfd {int fd; short events, revents} (Ryujinx PollEventData).
typedef struct __attribute__((packed)) {
    int32_t fd;
    int16_t events, revents;
} GPollFd;
_Static_assert(sizeof(GPollFd) == 8, "pollfd");

// FreeBSD fd_set: 1024 bits.
#define G_FD_SETSIZE 1024
#define G_FD_SET_WORDS (G_FD_SETSIZE / 32)
#define G_SELECT_ENTRIES (3 * G_FD_SETSIZE)  // one pollfd per bit: a fd in all three sets is three entries

// ------------------------------------------------------------------ guest fd table
typedef struct {
    bsd_socket_t host;
    int type;         // the guest's SOCK_* (without the creation flags)
    int proto;        // the host's protocol
    bool nonblock;    // the guest's O_NONBLOCK (fcntl / FIONBIO); the host socket follows it
    bool connecting;  // a non-blocking connect is running: Poll reports POLLOUT once it ends (either way)
    bool bound;       // Bind was called (RecvFrom on an unbound datagram socket is ENOTCONN, as Ryujinx says)
    int refs;         // fds on this socket (DuplicateSocket duplicates the descriptor, as dup(2) does)
    bool closed;      // its last fd was closed: freed by the last thread using it (sock_put)
    int busy;         // threads using it
} BsdSock;

#define BSD_MAX_FDS 128
#define BSD_SLICE_MS 50  // a blocking wait polls its host socket in slices this long: a reboot doesn't wait it out

// One table per process, shared by bsd:u and bsd:s. libnx's bsdInitialize gets bsd:s (or bsd:u without sysmodule
// permission) and bsdMonitor from the same name (nx/source/services/bsd.c), one client with one fd space: a second
// session of the service is the same client, so it sees the same descriptors here.
static pthread_mutex_t bsd_lock = PTHREAD_MUTEX_INITIALIZER;
static BsdSock *bsd_fds[BSD_MAX_FDS];
static bool bsd_stopped;  // a reboot is stopping the guest threads: host waits give up (bsd_reboot_stop)

static void lock_take(void) { pthread_mutex_lock(&bsd_lock); }
static void lock_drop(void) { pthread_mutex_unlock(&bsd_lock); }

static BsdSock *sock_at(int fd) {  // (the caller holds the lock)
    return fd >= 0 && fd < BSD_MAX_FDS ? bsd_fds[fd] : NULL;
}

static void bsd_sleep_ms(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
#endif
}

static bool bsd_is_stopped(void) {
    if (g_rt_unwind) return true;  // (a reboot is stopping the guest threads: a waiting call returns within its slice)
    lock_take();
    bool v = bsd_stopped;
    lock_drop();
    return v;
}

// A socket type or option this table doesn't know (a handful of lines, then quiet: a per-call log would be spam).
static void bsd_unsupported(const char *what, int32_t a) {
    static int n;
    if (n++ < 8) LOG("%s %d unsupported\n", what, a);
}

// The socket behind a guest fd, its busy count up while this thread uses it.
static BsdSock *sock_take(int fd) {
    lock_take();
    BsdSock *s = sock_at(fd);
    if (s) s->busy++;
    lock_drop();
    return s;
}

static void sock_free(BsdSock *s) {
    if (s->host != BSD_NO_SOCKET) bsd_host_close(s->host);
    free(s);
}

// The end of a thread's use: a socket whose last fd went while it was in here is freed now.
static void sock_put(BsdSock *s) {
    lock_take();
    bool free_it = --s->busy <= 0 && s->closed;
    lock_drop();
    if (free_it) sock_free(s);
}

// Fields a command reads after taking a socket without holding the lock.
static bool sock_nonblock(BsdSock *s) {
    lock_take();
    bool v = s->nonblock;
    lock_drop();
    return v;
}

// ------------------------------------------------------------------ the waits
// A socket call that may block: one host call (recv / recvfrom / send / sendto / accept), off the guest cores
// (kernel_ungated_begin / _end). A blocking guest socket's host socket is blocking too, so the call sits in the host
// kernel until data or an error comes: a reboot ends it by shutting and closing the socket (bsd_reboot_stop, run as
// unwinding starts), which wakes the call with EOF or an error. timeout_ns (0 everywhere today) is for a try that can
// answer nothing without blocking. False = the guest gets *e (its errno), true = it got *ret.
typedef bool (*BsdTry)(BsdSock *s, void *ctx, int32_t *ret, int *e);

static int bsd_wait(BsdSock *s, BsdTry attempt, void *ctx, int32_t *ret, uint64_t timeout_ns) {
    uint64_t deadline_ns = timeout_ns ? plat_now_ns() + timeout_ns : 0;
    int err = G_EAGAIN;
    int e = 0;
    kernel_ungated_begin();
    for (;;) {
        if (!attempt(s, ctx, ret, &e)) {
            err = e;  // (a failure: its errno)
            break;
        }
        // The try's answer: something (a send's length, a receive's bytes - 0 is a stream's end -, a connection) and
        // its errno still 0; a try that got nothing has ret -1. The buffer starts empty, so only a try's own words count.
        if (*ret >= 0 && e == 0) {
            err = 0;
            break;
        }
        if (bsd_is_stopped()) {  // (a reboot: the socket went, as the SDK's EAGAIN says)
            err = G_EAGAIN;
            break;
        }
        if (deadline_ns && plat_now_ns() >= deadline_ns) {  // (the end of a Select / Poll timeout: nothing came)
            err = G_EAGAIN;
            break;
        }
        bsd_sleep_ms(BSD_SLICE_MS);
    }
    kernel_ungated_end();
    return err;
}

// Runs under the lock: every socket's host side shut and closed, and the table's fds forgotten. The host field goes
// first, so a thread that looks at the socket after this gets BSD_NO_SOCKET (an immediate error) rather than the
// number of a closed - possibly reused - host fd. A blocked recv / recvfrom / send / sendto / accept / connect returns
// at once from the shutdown (Linux) or the close (Winsock cancels a blocking call on a closed socket). The BsdSock
// stays for the threads still using it (sock_put frees it).
static void bsd_stop_locked(void) {
    if (!bsd_stopped)
        for (int i = 0; i < BSD_MAX_FDS; i++)
            if (bsd_fds[i] && bsd_fds[i]->host != BSD_NO_SOCKET) {
                bsd_socket_t h = bsd_fds[i]->host;
                bsd_fds[i]->host = BSD_NO_SOCKET;
                bsd_host_shutdown(h, 2);  // a blocked recv/send/accept/connect returns at once
                bsd_host_close(h);
                bsd_fds[i]->connecting = false;
            }
    bsd_stopped = true;
    for (int i = 0; i < BSD_MAX_FDS; i++) {
        BsdSock *s = bsd_fds[i];
        if (!s) continue;
        bsd_fds[i] = NULL;
        s->closed = true;
        if (--s->refs <= 0 && s->busy == 0) free(s);
    }
}

// A reboot while guest threads are still running: kernel_stop_threads runs this as unwinding starts (rt.h
// rt_unwind_hook, which this file registers below), before it joins them, so a thread sitting in a socket call returns
// now and reaches the reboot's safe point. Safe to call more than once; the guest's own calls into the service while a
// reboot runs come through bsd_handler, which calls it too.
void bsd_reboot_stop(void) {
    lock_take();
    bool had = false;
    for (int i = 0; i < BSD_MAX_FDS && !had; i++) had = bsd_fds[i] != NULL;
    bsd_stop_locked();
    lock_drop();
    if (had) LOG("[bsd] reboot: every host socket closed\n");
}

// The reboot's host-wait hook, registered before any thread runs (a socket call can only block after this file served
// one). kernel.c runs it from kernel_stop_threads; it knows no service.
__attribute__((constructor)) static void bsd_register_reboot_stop(void) { rt_unwind_hook(bsd_reboot_stop); }

// After every thread has stopped: the table is empty already, and the next boot starts with fresh sockets.
RT_ON_RESET(bsd_reset) {
    lock_take();
    bsd_stop_locked();
    bsd_stopped = false;
    lock_drop();
}

// ------------------------------------------------------------------ response and buffer helpers
// libnx reads errno only when ret < 0 (nx/source/services/bsd.c: errno_ = ret < 0 ? out->errno_ : 0), and Ryujinx
// writes (result, errno) the same way (WriteBsdResult: -1 when errno isn't success). So the two always agree.
static void ret_errno(IpcResp *resp, int32_t ret, int errno_) {
    if (errno_) ret = -1;
    OUT(int32_t, 0) = ret;
    OUT(uint32_t, 4) = (uint32_t)errno_;
    resp_size(resp, 8);
}

// RecvFrom / Accept / GetSockName / GetPeerName: (ret, errno, addrlen) - the length only on success (Ryujinx writes it
// only then).
static void ret_errno_len(IpcResp *resp, int32_t ret, int errno_, uint32_t len) {
    ret_errno(resp, ret, errno_);
    if (!errno_) {
        OUT(uint32_t, 8) = len;
        resp_size(resp, 12);
    }
}

static void guest_write(IpcBuf *b, uint64_t off, const void *src, uint64_t n) {
    if (!b || off > b->size) return;
    if (n > b->size - off) n = b->size - off;
    memcpy((void *)(uintptr_t)(b->addr + off), src, n);
}

// The guest's sockaddr_in in a buffer (NULL, or too small, or not IPv4: false) as the host's.
static bool sockaddr_in_from_guest(IpcBuf *b, struct sockaddr_in *h) {
    const GSockAddr *g = b && b->size >= sizeof *g ? (const GSockAddr *)(uintptr_t)b->addr : NULL;
    if (!g || g->family != G_AF_INET) return false;
    memset(h, 0, sizeof *h);
    h->sin_family = AF_INET;
    h->sin_port = g->port;
    memcpy(&h->sin_addr.s_addr, g->addr, 4);
    return true;
}

static void sockaddr_in_to_guest(IpcBuf *b, const struct sockaddr_in *h) {
    GSockAddr g;
    memset(&g, 0, sizeof g);
    g.len = (uint8_t)sizeof g;
    g.family = G_AF_INET;
    g.port = h->sin_port;
    memcpy(g.addr, &h->sin_addr.s_addr, 4);
    guest_write(b, 0, &g, sizeof g);
}

// The guest's MSG_* as the host's (FreeBSD's numbers against the host's); the ones the host lacks are dropped.
static int msg_flags(int32_t f) {
    int h = 0;
    if (f & G_MSG_PEEK) h |= MSG_PEEK;
#ifndef _WIN32
    if (f & G_MSG_OOB) h |= MSG_OOB;
    if (f & G_MSG_DONTROUTE) h |= MSG_DONTROUTE;
    if (f & G_MSG_TRUNC) h |= MSG_TRUNC;
    if (f & G_MSG_CTRUNC) h |= MSG_CTRUNC;
    if (f & G_MSG_WAITALL) h |= MSG_WAITALL;
    if (f & G_MSG_DONTWAIT) h |= MSG_DONTWAIT;
    if (f & G_MSG_NOSIGNAL) h |= MSG_NOSIGNAL;
#ifdef MSG_EOR
    if (f & G_MSG_EOR) h |= MSG_EOR;
#endif
#else
    (void)f;
#endif
    return h;
}

// The host's poll events for the guest's (POLLERR / POLLHUP / POLLNVAL are never asked for: the host reports them).
static int host_poll_events(int16_t g) {
    int h = 0;
    if (g & G_POLLIN) h |= POLLIN;
    if (g & G_POLLPRI) h |= POLLPRI;
    if (g & G_POLLOUT) h |= POLLOUT;
    return h;
}

// The host's revents as the guest's (the same numbers): what was asked for, plus the errors; a hang-up is POLLIN too -
// a peer's close is a readable end of stream, which is what a poll loop needs to notice.
static int16_t guest_poll_events(short h, int16_t asked) {
    int16_t g = 0;
    if (h & (POLLIN | POLLRDNORM)) g |= G_POLLIN;
    if (h & (POLLPRI | POLLRDBAND)) g |= G_POLLPRI;
    if (h & (POLLOUT | POLLWRNORM)) g |= G_POLLOUT;
    if (h & POLLERR) g |= G_POLLERR;
    if (h & POLLHUP) g |= G_POLLHUP | G_POLLIN;
    if (h & POLLNVAL) g |= G_POLLNVAL;
    return (int16_t)(g & (asked | G_POLLERR | G_POLLHUP | G_POLLNVAL));
}

// The host's answer for n guest pollfds whose fd field already holds the host's socket number (-1 never is one): the
// ready count, or -errno with every revents 0.
static int host_poll_once(GPollFd *fds, int n, int timeout_ms) {
#ifdef _WIN32
    WSAPOLLFD stack[32], *hp = stack;
    if (n > 32) hp = calloc((size_t)n, sizeof *hp);
    if (!hp) return -(int)G_ENOMEM;
    for (int i = 0; i < n; i++) {
        hp[i].fd = (SOCKET)(uintptr_t)(uint32_t)fds[i].fd;
        hp[i].events = (SHORT)host_poll_events(fds[i].events);
        hp[i].revents = 0;
    }
    int r = WSAPoll(hp, (ULONG)n, timeout_ms);
#else
    struct pollfd stack[32], *hp = stack;
    if (n > 32) hp = calloc((size_t)n, sizeof *hp);
    if (!hp) return -(int)G_ENOMEM;
    for (int i = 0; i < n; i++) {
        hp[i].fd = fds[i].fd;
        hp[i].events = (short)host_poll_events(fds[i].events);
        hp[i].revents = 0;
    }
    int r = poll(hp, (nfds_t)n, timeout_ms);
#endif
    if (r < 0) {
        int e = bsd_errno(bsd_host_error());
        if (hp != stack) free(hp);
        return -e;
    }
    // The host's answer, translated, back into the guest's entries (fd -1: not this table's, never ready).
    for (int i = 0; i < n; i++) fds[i].revents = fds[i].fd < 0 ? 0 : guest_poll_events(hp[i].revents, fds[i].events);
    if (hp != stack) free(hp);
    return r;
}

// A wait on n host pollfds (the guest's events in; the ready count out in *ready, every revents set) in slices, off
// the guest cores, to timeout_ns (0: no limit). False with *e on error.
static bool host_poll_wait(GPollFd *hp, int n, uint64_t timeout_ns, int *ready, int *e) {
    uint64_t deadline = timeout_ns ? plat_now_ns() + timeout_ns : 0;
    *ready = 0;
    kernel_ungated_begin();
    for (;;) {
        int r = host_poll_once(hp, n, 0);
        if (r < 0) {
            *e = -r;
            kernel_ungated_end();
            return false;
        }
        if (r > 0) {
            *ready = r;
            break;
        }
        if (bsd_is_stopped() || (deadline && plat_now_ns() >= deadline)) break;
        bsd_sleep_ms(BSD_SLICE_MS);
    }
    kernel_ungated_end();
    return true;
}

// A pause in slices, off the guest cores (Select / Poll with nothing to wait for).
static void bsd_pause_ns(uint64_t ns) {
    uint64_t end = plat_now_ns() + ns;
    kernel_ungated_begin();
    while (!bsd_is_stopped() && plat_now_ns() < end) bsd_sleep_ms(BSD_SLICE_MS);
    kernel_ungated_end();
}

// ------------------------------------------------------------------ RegisterClient, StartMonitoring, Socket
static void cmd_register_client(IpcReq *req, IpcResp *resp) {
    // BsdServiceConfig {version, tcp_tx_buf_size, tcp_rx_buf_size, tcp_tx_buf_max_size, tcp_rx_buf_max_size,
    // udp_tx_buf_size, udp_rx_buf_size, sb_efficiency} (8 u32, 0x20 bytes), u64 pid placeholder, u64 transfer memory
    // size - then a copy handle of the transfer memory and the pid (libnx's token 0x1B: handle, data at offset 0x28,
    // align 8, then the pid - libnx _bsdRegisterClient, Ryujinx RegisterClient's comment). The SDK moves its data
    // through that memory on the console; host sockets hold it, so only the config is logged.
    bsd_host_init();
    uint32_t version = req->data_size >= 4 ? IN(uint32_t, 0) : 0;
    uint64_t tmem = req->data_size >= 0x24 ? IN(uint64_t, 0x20) : 0;
    uint64_t pid = req->pid ? req->pid : (req->data_size >= 0x2C ? IN(uint64_t, 0x24) : 0);
    LOG("[bsd] RegisterClient: config version %u, transfer memory %llu bytes, pid %llu\n", version,
        (unsigned long long)tmem, (unsigned long long)pid);
    OUT(uint32_t, 0) = 0;  // bsd_errno: success (Ryujinx writes a 0)
    resp_size(resp, 4);
}

static void cmd_start_monitoring(IpcReq *req, IpcResp *resp) {
    (void)req;  // (u64 pid: the sockets are the client's from RegisterClient on - the fd table is the whole state)
    OUT(int32_t, 0) = 0;
    OUT(uint32_t, 4) = 0;
    resp_size(resp, 8);
}

// A new table entry, -1 with *e when there is none (the caller closes the host side).
static int sock_add(bsd_socket_t h, int type, int proto, bool nonblock, bool bound, int *e) {
    BsdSock *n = calloc(1, sizeof *n);
    if (!n) {
        *e = G_ENOMEM;
        return -1;
    }
    n->host = h;
    n->type = type;
    n->proto = proto;
    n->nonblock = nonblock;
    n->bound = bound;
    n->refs = 1;
    int fd = -1;
    lock_take();
    if (!bsd_stopped)
        for (int i = 0; i < BSD_MAX_FDS; i++)
            if (!bsd_fds[i]) {
                bsd_fds[i] = n;
                fd = i;
                break;
            }
    lock_drop();
    if (fd < 0) {
        *e = G_EMFILE;
        free(n);
        return -1;
    }
    return fd;
}

// Socket (2) / SocketExempt (3): (domain, type, protocol) -> (fd, bsd_errno). Ryujinx SocketInternal: an unknown domain
// is EPROTONOSUPPORT; SOCK_RAW / SOCK_SEQPACKET are ENOENT for bsd:u; IP picks TCP or UDP from the type.
static void do_socket(IpcReq *req, IpcResp *resp, bool exempt, bool privileged) {
    int32_t domain = IN(int32_t, 0), type = IN(int32_t, 4), proto = IN(int32_t, 8);
    uint32_t flags = G_CREATE_FLAGS(type);
    type &= G_SOCK_TYPE_MASK;
    // IPv4 only: AF_INET6 is EAFNOSUPPORT (it is a valid family this service doesn't carry); -1 (Ryujinx's "Unknown")
    // is EPROTONOSUPPORT, as Ryujinx SocketInternal answers; an AF_UNSPEC socket is made AF_INET.
    if (domain == G_AF_INET6) return ret_errno(resp, -1, G_EAFNOSUPPORT);
    if (domain == -1) return ret_errno(resp, -1, G_EPROTONOSUPPORT);
    if (domain != G_AF_INET && domain != G_AF_UNSPEC) return ret_errno(resp, -1, G_EAFNOSUPPORT);
    if (type == G_SOCK_RAW || type == G_SOCK_SEQPACKET || type == G_SOCK_RDM) {
        if (!privileged) return ret_errno(resp, -1, G_ENOENT);
        return ret_errno(resp, -1, G_EOPNOTSUPP);  // (bsd:s' raw sockets: not implemented)
    }
    int host_type;
    if (type == G_SOCK_STREAM) host_type = SOCK_STREAM;
    else if (type == G_SOCK_DGRAM) host_type = SOCK_DGRAM;
    else return ret_errno(resp, -1, G_EOPNOTSUPP);
    int host_proto = proto;
    if (proto == G_IPPROTO_IP) host_proto = type == G_SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP;
    bsd_host_init();
    bsd_socket_t h = bsd_host_socket(host_type, host_proto);
    if (!bsd_host_sock_ok(h)) return ret_errno(resp, -1, bsd_errno(bsd_host_error()));
#if defined(SO_NOSIGPIPE)
    {  // (macOS: no MSG_NOSIGNAL, so a peer's reset must not raise SIGPIPE)
        int one = 1;
        setsockopt(h, SOL_SOCKET, SO_NOSIGPIPE, (const char *)&one, sizeof one);
    }
#endif
    bool nonblock = (flags & G_CREATE_NONBLOCK) != 0;
    if (nonblock) bsd_host_nonblock(h, true);
    if (exempt) bsd_host_shutdown(h, 2);  // (Ryujinx: Disconnect at once)
    int e = 0;
    int fd = sock_add(h, type, host_proto, nonblock, false, &e);
    if (fd < 0) {
        bsd_host_close(h);
        return ret_errno(resp, -1, e);
    }
    ret_errno(resp, fd, 0);
}

// ------------------------------------------------------------------ Select and Poll
// Select (5): (nfds s32, BsdSelectTimeval) with the three sets in and out (libnx sends the same memory twice: type 0x21
// in, 0x22 out) -> (ret, bsd_errno), the sets' bits in the out buffers. A bit per fd: a set's fd that isn't this
// table's is EBADF, as the console's select(2) says (EBADF for a descriptor that isn't open).
static void cmd_select(IpcReq *req, IpcResp *resp) {
    int32_t nfds = IN(int32_t, 0);
    GSelectTimeval tv;
    memset(&tv, 0, sizeof tv);
    if (req->data_size >= 4 + sizeof tv) memcpy(&tv, req->data + 4, sizeof tv);
    // (only the buffers this request actually carried: ipc.h's in_buf / out_buf fall back to the other list's entry at
    // that index, and a Call reused for the next command still has the previous one's there)
    IpcBuf *inbuf[3] = {req->na > 0 || req->nx > 0 ? in_buf(req, 0) : NULL,
                        req->na > 1 || req->nx > 1 ? in_buf(req, 1) : NULL,
                        req->na > 2 || req->nx > 2 ? in_buf(req, 2) : NULL};
    IpcBuf *out[3] = {req->nb > 0 || req->nc > 0 ? out_buf(req, 0) : NULL,
                      req->nb > 1 || req->nc > 1 ? out_buf(req, 1) : NULL,
                      req->nb > 2 || req->nc > 2 ? out_buf(req, 2) : NULL};
    static const int16_t want[3] = {G_POLLIN, G_POLLOUT, G_POLLPRI};  // read, write, except
    if (nfds < 0) return ret_errno(resp, -1, G_EINVAL);
    bool any = inbuf[0] || inbuf[1] || inbuf[2];
    GPollFd *hp = any ? calloc(G_SELECT_ENTRIES, sizeof *hp) : NULL;
    int32_t *gfd = any ? malloc(G_SELECT_ENTRIES * sizeof *gfd) : NULL;
    if (any && (!hp || !gfd)) {
        free(hp), free(gfd);
        return ret_errno(resp, -1, G_ENOMEM);
    }
    int n = 0;
    bool bad = false;
    lock_take();
    for (int s = 0; s < 3 && !bad; s++) {
        IpcBuf *set = inbuf[s];
        if (!set || !set->size) continue;
        const uint32_t *w = (const uint32_t *)(uintptr_t)set->addr;
        uint64_t words = set->size / 4 < G_FD_SET_WORDS ? set->size / 4 : G_FD_SET_WORDS;
        for (uint64_t i = 0; i < words; i++)
            for (int bit = 0; bit < 32; bit++)
                if (w[i] & (1u << bit)) {
                    int fd = (int)(i * 32 + bit);
                    BsdSock *sock = sock_at(fd);
                    if (!sock || n >= G_SELECT_ENTRIES) {
                        bad = true;  // (the rest of the sets is not read)
                        break;
                    }

                    hp[n].fd = (int32_t)sock->host;
                    hp[n].events = want[s];
                    hp[n].revents = 0;
                    gfd[n++] = fd;
                }
    }
    lock_drop();
    if (bad) {
        free(hp), free(gfd);
        return ret_errno(resp, -1, G_EBADF);
    }
    uint64_t timeout_ns = 0;
    if (!tv.is_null) {
        if (tv.sec < 0 || tv.usec < 0 || tv.usec >= 1000000) {
            free(hp), free(gfd);
            return ret_errno(resp, -1, G_EINVAL);
        }
        timeout_ns = (uint64_t)tv.sec * 1000000000ull + (uint64_t)tv.usec * 1000ull;
    }
    int ready = 0, e = 0;
    if (n) {
        if (!host_poll_wait(hp, n, timeout_ns, &ready, &e)) {
            free(hp), free(gfd);
            return ret_errno(resp, -1, e);
        }
    } else if (timeout_ns) {
        bsd_pause_ns(timeout_ns);  // (nothing to wait for: the timeout itself, in slices)
    }
    ready = 0;
    for (int s = 0; s < 3; s++) {
        if (!out[s] || !out[s]->size) continue;
        memset((void *)(uintptr_t)out[s]->addr, 0, out[s]->size);
        uint32_t *w = (uint32_t *)(uintptr_t)out[s]->addr;
        for (int i = 0; i < n; i++) {
            if (!(hp[i].revents & want[s])) continue;
            if ((size_t)(gfd[i] / 32) >= out[s]->size / 4) continue;
            if (!(w[gfd[i] / 32] & (1u << (gfd[i] % 32)))) ready++;
            w[gfd[i] / 32] |= 1u << (gfd[i] % 32);
        }
    }
    free(hp), free(gfd);
    ret_errno(resp, ready, 0);
}

// Poll (6): (nfds s32, timeout ms s32) with the fds in and out -> (ret, bsd_errno), the revents in the out buffer.
// Ryujinx: EINVAL for timeout < -1, nfds < 0 or a buffer too small for nfds entries; EBADF for an fd that isn't one of
// the client's (as Ryujinx); -1 waits without a limit.
static void cmd_poll(IpcReq *req, IpcResp *resp) {
    int32_t nfds = IN(int32_t, 0), timeout = IN(int32_t, 4);
    IpcBuf *in = in_buf(req, 0), *out = out_buf(req, 0);
    if (nfds < 0 || timeout < -1 || !in || (uint64_t)nfds * sizeof(GPollFd) > in->size)
        return ret_errno(resp, -1, G_EINVAL);
    if (out && (uint64_t)nfds * sizeof(GPollFd) > out->size) return ret_errno(resp, -1, G_EINVAL);
    if (nfds == 0) {
        if (timeout > 0) bsd_pause_ns((uint64_t)timeout * 1000000ull);  // (Ryujinx: SleepThread(timeout))
        return ret_errno(resp, 0, 0);
    }
    GPollFd *orig = malloc((size_t)nfds * sizeof *orig);
    GPollFd *hp = malloc((size_t)nfds * sizeof *hp);
    if (!orig || !hp) {
        free(orig), free(hp);
        return ret_errno(resp, -1, G_ENOMEM);
    }
    memcpy(orig, (const void *)(uintptr_t)in->addr, (size_t)nfds * sizeof *orig);
    bool bad = false;
    lock_take();
    for (int i = 0; i < nfds; i++) {
        BsdSock *s = sock_at(orig[i].fd);
        if (!s) {
            bad = true;
            break;
        }
        hp[i].fd = (int32_t)s->host;
        hp[i].events = (int16_t)(orig[i].events & G_POLL_ALL);
        hp[i].revents = 0;
    }
    lock_drop();
    if (bad) {
        free(orig), free(hp);
        return ret_errno(resp, -1, G_EBADF);
    }
    uint64_t timeout_ns = timeout >= 0 ? (uint64_t)timeout * 1000000ull : 0;
    int ready = 0, e = 0;
    if (!host_poll_wait(hp, nfds, timeout_ns, &ready, &e)) {
        free(orig), free(hp);
        return ret_errno(resp, -1, e);
    }
    // A socket that was connecting when the wait began reports POLLOUT once it has ended (the host also reports a
    // failed one's POLLERR / hang-up, which pass through): its connect's SO_ERROR then holds the answer.
    GPollFd *res = calloc((size_t)nfds, sizeof *res);
    if (!res) {
        free(orig), free(hp);
        return ret_errno(resp, -1, G_ENOMEM);
    }
    ready = 0;
    lock_take();
    for (int i = 0; i < nfds; i++) {
        res[i].fd = orig[i].fd;
        res[i].events = (int16_t)(orig[i].events & G_POLL_ALL);
        BsdSock *s = sock_at(orig[i].fd);
        if (!s) {
            res[i].events = 0;
            res[i].revents = G_POLLNVAL;  // (closed while the wait ran)
        } else {
            int16_t rev = hp[i].revents;
            // (a non-blocking connect still running: only its POLLOUT matters once it has ended, and its POLLERR /
            // hang-up pass through as they are)
            if (s->connecting && rev && !(rev & (G_POLLERR | G_POLLHUP | G_POLLNVAL))) rev &= G_POLLOUT;
            res[i].revents = rev;
        }
        if (res[i].revents) ready++;
    }
    lock_drop();
    free(orig), free(hp);
    if (out) guest_write(out, 0, res, (uint64_t)nfds * sizeof *res);
    free(res);
    ret_errno(resp, ready, 0);
}

// ------------------------------------------------------------------ sockets: io
typedef struct {
    IpcBuf *buf;
    int flags;
    struct sockaddr_in from;
    bool has_addr;
} IoCtx;

static bool try_recv(BsdSock *s, void *vp, int32_t *ret, int *e) {
    IoCtx *c = vp;
    char *dst = (char *)(uintptr_t)c->buf->addr;
    int len = (int)c->buf->size;
    ssize_t n;
    if (c->has_addr) {  // RecvFrom: the sender lands in c->from
#ifdef _WIN32
        int sl = sizeof c->from;
        n = recvfrom(s->host, dst, len, msg_flags(c->flags), (struct sockaddr *)&c->from, &sl);
#else
        socklen_t sl = sizeof c->from;
        n = recvfrom(s->host, dst, (size_t)len, msg_flags(c->flags), (struct sockaddr *)&c->from, &sl);
#endif
    } else {
#ifdef _WIN32
        n = recv(s->host, dst, len, msg_flags(c->flags));
#else
        n = recv(s->host, dst, (size_t)len, msg_flags(c->flags));
#endif
    }
    if (n < 0) {
        *e = bsd_errno(bsd_host_error());
        return false;
    }
    *ret = (int32_t)n;
    return true;
}

static bool try_send(BsdSock *s, void *vp, int32_t *ret, int *e) {
    IoCtx *c = vp;
    const char *src = (const char *)(uintptr_t)c->buf->addr;
    int len = (int)c->buf->size;
    ssize_t n;
    if (c->has_addr)
        n = sendto(s->host, src, len, msg_flags(c->flags), (const struct sockaddr *)&c->from, (int)sizeof c->from);
    else
        n = send(s->host, src, len, msg_flags(c->flags));
    if (n < 0) {
        *e = bsd_errno(bsd_host_error());
        return false;
    }
    *ret = (int32_t)n;
    return true;
}

typedef struct {
    struct sockaddr_in from;
} AccCtx;

static bool try_accept(BsdSock *s, void *vp, int32_t *ret, int *e) {
    AccCtx *c = vp;
    bsd_socket_t h;
#ifdef _WIN32
    int sl = sizeof c->from;
    h = accept(s->host, (struct sockaddr *)&c->from, &sl);
#else
    socklen_t sl = sizeof c->from;
    h = accept(s->host, (struct sockaddr *)&c->from, &sl);
#endif
    if (!bsd_host_sock_ok(h)) {
        *e = bsd_errno(bsd_host_error());
        return false;
    }
    bool nonblock = sock_nonblock(s);  // (an accepted socket takes the listener's O_NONBLOCK, as on FreeBSD)
    int err = 0;
    int fd = sock_add(h, s->type, s->proto, nonblock, true, &err);
    if (fd < 0) {
        bsd_host_close(h);
        *e = err;
        return false;
    }
    if (nonblock) bsd_host_nonblock(h, true);
    *ret = fd;
    return true;
}

// Recv (8) / Read (25): (fd, [flags]) with a 0x22 buffer for the data -> (ret, bsd_errno). A closed peer's end is 0
// (EOF), as on the Switch.
static void do_read(IpcReq *req, IpcResp *resp, bool is_read) {
    int32_t fd = IN(int32_t, 0), flags = is_read ? 0 : IN(int32_t, 4);
    IpcBuf *b = out_buf(req, 0);
    BsdSock *s = sock_take(fd);  // (one reference, held until the answer: the waits below don't take the lock)
    if (!s) return ret_errno(resp, -1, G_EBADF);
    if (!b) {
        sock_put(s);
        return ret_errno(resp, -1, G_EINVAL);
    }
    IoCtx c = {b, flags, {0}, false};
    int32_t ret = 0;
    int e = 0;
    if (sock_nonblock(s) || (flags & G_MSG_DONTWAIT)) {
        (void)try_recv(s, &c, &ret, &e);  // (false: *e holds the error, and {ret, e} is the answer)
    } else e = bsd_wait(s, try_recv, &c, &ret, 0);
    sock_put(s);
    ret_errno(resp, ret, e);
}

// RecvFrom (9): (fd, flags) -> (ret, bsd_errno, addrlen) with the data and the sender's sockaddr_in out.
static void cmd_recvfrom(IpcReq *req, IpcResp *resp) {
    int32_t fd = IN(int32_t, 0), flags = IN(int32_t, 4);
    IpcBuf *b = out_buf(req, 0), *addr = out_buf(req, 1);
    BsdSock *s = sock_take(fd);
    if (!s) return ret_errno(resp, -1, G_EBADF);
    if (!b) {
        sock_put(s);
        return ret_errno(resp, -1, G_EINVAL);
    }
    lock_take();
    bool bound = s->bound;
    lock_drop();
    if (!bound) {  // (as Ryujinx: bind the datagram socket first)
        sock_put(s);
        return ret_errno(resp, -1, G_ENOTCONN);
    }
    IoCtx c = {b, flags, {0}, true};
    int32_t ret = 0;
    int e = 0;
    if (sock_nonblock(s) || (flags & G_MSG_DONTWAIT)) {
        (void)try_recv(s, &c, &ret, &e);  // (false: *e holds the error, and {ret, e} is the answer)
    } else e = bsd_wait(s, try_recv, &c, &ret, 0);
    if (!e) sockaddr_in_to_guest(addr, &c.from);
    sock_put(s);
    ret_errno_len(resp, ret, e, (uint32_t)sizeof(GSockAddr));
}

// Send (10) / Write (24): (fd, [flags]) with the data in (a 0x21 buffer); SendTo (11) adds its sockaddr_in.
static void do_send(IpcReq *req, IpcResp *resp, bool is_write, bool to) {
    int32_t fd = IN(int32_t, 0), flags = (is_write || to) ? IN(int32_t, 4) : 0;
    IpcBuf *b = in_buf(req, 0);
    IpcBuf *addr = to ? in_buf(req, 1) : NULL;
    BsdSock *s = sock_take(fd);
    if (!s) return ret_errno(resp, -1, G_EBADF);
    if (!b) {
        sock_put(s);
        return ret_errno(resp, -1, G_EINVAL);
    }
    IoCtx c = {b, flags, {0}, addr != NULL};
    if (addr && !sockaddr_in_from_guest(addr, &c.from)) {
        sock_put(s);
        return ret_errno(resp, -1, G_EINVAL);
    }
    int32_t ret = 0;
    int e = 0;
    if (sock_nonblock(s) || (flags & G_MSG_DONTWAIT)) {
        (void)try_send(s, &c, &ret, &e);  // (false: *e holds the error)
    } else e = bsd_wait(s, try_send, &c, &ret, 0);
    sock_put(s);
    ret_errno(resp, ret, e);
}

// Accept (12): (fd) -> (ret, bsd_errno, addrlen) with the peer's sockaddr_in out (Ryujinx writes both only for a new
// socket).
static void cmd_accept(IpcReq *req, IpcResp *resp) {
    int32_t fd = IN(int32_t, 0);
    IpcBuf *b = out_buf(req, 0);
    BsdSock *s = sock_take(fd);
    if (!s) return ret_errno(resp, -1, G_EBADF);
    AccCtx c;
    memset(&c, 0, sizeof c);
    int32_t ret = 0;
    int e = 0;
    if (sock_nonblock(s)) {
        (void)try_accept(s, &c, &ret, &e);  // (false: *e holds the error)
    } else e = bsd_wait(s, try_accept, &c, &ret, 0);
    if (!e) sockaddr_in_to_guest(b, &c.from);
    sock_put(s);
    ret_errno_len(resp, ret, e, (uint32_t)sizeof(GSockAddr));
}

// ------------------------------------------------------------------ sockets: addresses and options
// Bind (13): (fd) with its sockaddr_in in.
static void do_bind(IpcReq *req, IpcResp *resp) {
    int32_t fd = IN(int32_t, 0);
    struct sockaddr_in a;
    BsdSock *s = sock_take(fd);
    if (!s) return ret_errno(resp, -1, G_EBADF);
    if (!sockaddr_in_from_guest(in_buf(req, 0), &a)) {
        sock_put(s);
        return ret_errno(resp, -1, G_EINVAL);
    }
    int r = bind(s->host, (struct sockaddr *)&a, (int)sizeof a);
    int e = r ? bsd_errno(bsd_host_error()) : 0;
    if (!r) {
        lock_take();
        s->bound = true;
        lock_drop();
    }
    sock_put(s);
    ret_errno(resp, 0, e);
}

// Connect (14): (fd) with the sockaddr_in in. A non-blocking socket's is one try (EINPROGRESS is the SDK's cue to
// Poll); a blocking one waits in slices - the host completes the handshake itself, or (EINTR) behind its back, and
// SO_ERROR holds the answer. The console connects as a blocking call, bounded by SO_SNDTIMEO; the host stack's own
// timeout applies here (a connect to a closed port fails at once, ECONNREFUSED).
typedef struct {
    struct sockaddr_in addr;
} ConnCtx;

static bool try_connect(BsdSock *s, void *vp, int32_t *ret, int *e) {
    ConnCtx *c = vp;
    if (connect(s->host, (struct sockaddr *)&c->addr, (int)sizeof c->addr) == 0) {
        *ret = 0;
        return true;
    }
    int he = bsd_host_error();
    bool in_progress;
#ifdef _WIN32
    in_progress = he == WSAEWOULDBLOCK || he == WSAEINPROGRESS || he == WSAEALREADY || he == WSAEINTR;
#else
    in_progress = he == EINPROGRESS || he == EALREADY || he == EINTR;
#endif
    if (!in_progress) {
        *e = bsd_errno(he);
        return false;
    }
    if (sock_nonblock(s)) {  // (the SDK polls it; Poll says POLLOUT once the handshake has ended)
        lock_take();
        s->connecting = true;
        lock_drop();
        *e = G_EINPROGRESS;
        return false;
    }
    // A blocking socket: the handshake runs in the host. SO_ERROR holds its answer once it has ended (0: the connection
    // is up, and the next try's connect answers EISCONN), so each slice looks again.
    int err = 0;
#ifdef _WIN32
    int len = sizeof err;
#else
    socklen_t len = sizeof err;
#endif
    if (getsockopt(s->host, SOL_SOCKET, SO_ERROR, (char *)&err, &len) < 0) {
        *e = bsd_errno(bsd_host_error());
        return false;
    }
    if (err) {
        *e = bsd_errno(err);
        return false;
    }
    *ret = 0;
    return true;  // (the handshake is done: SO_ERROR says so; this slice's connect again answered EINPROGRESS)
}

static void cmd_connect(IpcReq *req, IpcResp *resp) {
    int32_t fd = IN(int32_t, 0);
    struct sockaddr_in a;
    BsdSock *s = sock_take(fd);
    if (!s) return ret_errno(resp, -1, G_EBADF);
    if (!sockaddr_in_from_guest(in_buf(req, 0), &a)) {
        sock_put(s);
        return ret_errno(resp, -1, G_EINVAL);
    }
    ConnCtx c;
    c.addr = a;
    int32_t ret = 0;
    int e = 0;
    bool nonblock = sock_nonblock(s);
    if (!try_connect(s, &c, &ret, &e)) {
        if (nonblock && e == G_EINPROGRESS) {
            char ip[32];
            LOG("[bsd] connect fd %d to %s:%u: in progress\n", fd, ip4_text(ntohl(a.sin_addr.s_addr), ip, sizeof ip),
                (unsigned)ntohs(a.sin_port));
            sock_put(s);
            return ret_errno(resp, -1, G_EINPROGRESS);
        }
        if (nonblock) {
            lock_take();
            s->connecting = false;
            lock_drop();
        }
        char ip[32];
        LOG("[bsd] connect fd %d to %s:%u: failed (errno %d)\n", fd, ip4_text(ntohl(a.sin_addr.s_addr), ip, sizeof ip),
            (unsigned)ntohs(a.sin_port), e);
        sock_put(s);
        return ret_errno(resp, -1, e);
    }
    lock_take();
    s->connecting = false;
    lock_drop();
    char ip[32];
    LOG("[bsd] connect fd %d to %s:%u: ok\n", fd, ip4_text(ntohl(a.sin_addr.s_addr), ip, sizeof ip),
        (unsigned)ntohs(a.sin_port));
    sock_put(s);
    ret_errno(resp, 0, e);
}

// GetPeerName (15) / GetSockName (16): (fd) -> (ret, bsd_errno, addrlen) with the sockaddr_in out.
static void cmd_name(IpcReq *req, IpcResp *resp, bool peer) {
    int32_t fd = IN(int32_t, 0);
    IpcBuf *b = out_buf(req, 0);
    BsdSock *s = sock_take(fd);
    if (!s) return ret_errno(resp, -1, G_EBADF);
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    memset(&a, 0, sizeof a);
    int r = peer ? getpeername(s->host, (struct sockaddr *)&a, &al) : getsockname(s->host, (struct sockaddr *)&a, &al);
    int e = r ? bsd_errno(bsd_host_error()) : 0;
    if (!e) sockaddr_in_to_guest(b, &a);
    sock_put(s);
    ret_errno_len(resp, 0, e, (uint32_t)sizeof(GSockAddr));
}

// One socket option's number: the guest's (level, name) as the host's. False: no host equivalent.
static bool sockopt_host(int32_t level, int32_t name, int *hl, int *hn) {
    if (level == G_SOL_SOCKET) {
        *hl = SOL_SOCKET;
        switch (name) {
        case G_SO_DEBUG: *hn = SO_DEBUG; break;
        case G_SO_ACCEPTCONN: *hn = SO_ACCEPTCONN; break;
        case G_SO_REUSEADDR: *hn = SO_REUSEADDR; break;
        case G_SO_KEEPALIVE: *hn = SO_KEEPALIVE; break;
        case G_SO_DONTROUTE: *hn = SO_DONTROUTE; break;
        case G_SO_BROADCAST: *hn = SO_BROADCAST; break;
#ifdef SO_USELOOPBACK
        case G_SO_USELOOPBACK: *hn = SO_USELOOPBACK; break;
#endif
        case G_SO_LINGER: *hn = SO_LINGER; break;
        case G_SO_OOBINLINE: *hn = SO_OOBINLINE; break;
#ifdef SO_REUSEPORT
        case G_SO_REUSEPORT: *hn = SO_REUSEPORT; break;
#endif
#ifdef SO_TIMESTAMP
        case G_SO_TIMESTAMP: *hn = SO_TIMESTAMP; break;
#endif
#ifdef SO_NOSIGPIPE
        case G_SO_NOSIGPIPE: *hn = SO_NOSIGPIPE; break;
#endif
        case G_SO_SNDBUF: *hn = SO_SNDBUF; break;
        case G_SO_RCVBUF: *hn = SO_RCVBUF; break;
        case G_SO_SNDLOWAT: *hn = SO_SNDLOWAT; break;
        case G_SO_RCVLOWAT: *hn = SO_RCVLOWAT; break;
        case G_SO_SNDTIMEO: *hn = SO_SNDTIMEO; break;
        case G_SO_RCVTIMEO: *hn = SO_RCVTIMEO; break;
        case G_SO_ERROR: *hn = SO_ERROR; break;
        case G_SO_TYPE: *hn = SO_TYPE; break;
#ifdef SO_PROTOCOL
        case G_SO_PROTOCOL: *hn = SO_PROTOCOL; break;
#endif
        default: return false;
        }
        return true;
    }
    if (level == G_IPPROTO_IP) {
        *hl = IPPROTO_IP;
        switch (name) {
        case G_IP_TOS: *hn = IP_TOS; break;
        case G_IP_TTL: *hn = IP_TTL; break;
        case G_IP_MULTICAST_IF: *hn = IP_MULTICAST_IF; break;
        case G_IP_MULTICAST_TTL: *hn = IP_MULTICAST_TTL; break;
        case G_IP_MULTICAST_LOOP: *hn = IP_MULTICAST_LOOP; break;
        case G_IP_ADD_MEMBERSHIP: *hn = IP_ADD_MEMBERSHIP; break;
        case G_IP_DROP_MEMBERSHIP: *hn = IP_DROP_MEMBERSHIP; break;
        default: return false;
        }
        return true;
    }
    if (level == G_IPPROTO_TCP) {
        *hl = IPPROTO_TCP;
        switch (name) {
        case G_TCP_NODELAY: *hn = TCP_NODELAY; break;
#ifdef TCP_MAXSEG
        case G_TCP_MAXSEG: *hn = TCP_MAXSEG; break;
#endif
#ifdef TCP_NOPUSH
        case G_TCP_NOPUSH: *hn = TCP_NOPUSH; break;
#endif
#ifdef TCP_KEEPIDLE
        case G_TCP_KEEPIDLE: *hn = TCP_KEEPIDLE; break;
#endif
#ifdef TCP_KEEPINTVL
        case G_TCP_KEEPINTVL: *hn = TCP_KEEPINTVL; break;
#endif
#ifdef TCP_KEEPCNT
        case G_TCP_KEEPCNT: *hn = TCP_KEEPCNT; break;
#endif
        default: return false;
        }
        return true;
    }
    return false;
}

// The socket type as the guest's number for SO_TYPE (SOCK_STREAM 1 / SOCK_DGRAM 2 on both sides).
static int32_t sock_type_number(BsdSock *s) {
    lock_take();
    int t = s->type;
    lock_drop();
    return t;
}

// The host's value for an option, in the guest's shape where it differs (SO_SNDTIMEO / SO_RCVTIMEO: FreeBSD's timeval
// is 16 bytes, the host's may not be). 0, or the guest's errno.
static int get_sockopt_value(BsdSock *s, int32_t level, int32_t name, unsigned char *dst, socklen_t cap,
                             socklen_t *got) {
    if (level == G_SOL_SOCKET && name == G_SO_ERROR) {
        int err = 0;
        socklen_t len = sizeof err;
        if (getsockopt(s->host, SOL_SOCKET, SO_ERROR, (char *)&err, &len) < 0) return bsd_errno(bsd_host_error());
        int32_t v = err ? bsd_errno(err) : 0;
        uint64_t n = cap < 4 ? cap : 4;
        memcpy(dst, &v, (size_t)n);
        *got = (socklen_t)n;
        return 0;
    }
    int hl, hn;
    if (!sockopt_host(level, name, &hl, &hn)) return G_EOPNOTSUPP;
    struct timeval tv;
    if (level == G_SOL_SOCKET && (name == G_SO_SNDTIMEO || name == G_SO_RCVTIMEO)) {
        socklen_t len = sizeof tv;
        int r = getsockopt(s->host, hl, hn, (char *)&tv, &len);
        if (r < 0) return bsd_errno(bsd_host_error());
        GSelectTimeval g = {(int64_t)tv.tv_sec, (int64_t)tv.tv_usec, 0};
        uint64_t n = cap < sizeof g ? cap : sizeof g;
        memcpy(dst, &g, (size_t)n);
        *got = (socklen_t)n;
        return 0;
    }
    unsigned char tmp[64];
    socklen_t len = sizeof tmp;
    int r = getsockopt(s->host, hl, hn, (char *)tmp, &len);
    if (r < 0) return bsd_errno(bsd_host_error());
    if (len > cap) len = cap;
    memcpy(dst, tmp, len);
    *got = len;
    return 0;
}

// GetSockOpt (17): (fd, level, name) -> (ret, bsd_errno) with the value into a 0x22 buffer.
static void cmd_get_sockopt(IpcReq *req, IpcResp *resp) {
    int32_t fd = IN(int32_t, 0), level = IN(int32_t, 4), name = IN(int32_t, 8);
    IpcBuf *v = out_buf(req, 0);
    BsdSock *s = sock_take(fd);
    if (!s) return ret_errno(resp, -1, G_EBADF);
    if (!v || !v->size) {
        sock_put(s);
        return ret_errno(resp, -1, G_EINVAL);
    }
    int e;
    if (level == G_SOL_SOCKET && name == G_SO_TYPE) {
        int32_t t = sock_type_number(s);
        guest_write(v, 0, &t, 4);
        e = 0;
    } else {
        unsigned char tmp[64];
        socklen_t got = 0;
        e = get_sockopt_value(s, level, name, tmp, (socklen_t)(v->size < sizeof tmp ? v->size : sizeof tmp), &got);
        if (e == G_EOPNOTSUPP) bsd_unsupported("[bsd] getsockopt", name);
        if (!e && got) guest_write(v, 0, tmp, got);
    }
    sock_put(s);
    ret_errno(resp, 0, e);
}

// SetSockOpt (21): (fd, level, name) with the value in (a 0x21 buffer). An option this table has no host equivalent for
// is accepted and ignored (the console's own kernel ignores options it doesn't know; one line says so).
static void cmd_set_sockopt(IpcReq *req, IpcResp *resp) {
    int32_t fd = IN(int32_t, 0), level = IN(int32_t, 4), name = IN(int32_t, 8);
    IpcBuf *v = in_buf(req, 0);
    BsdSock *s = sock_take(fd);
    if (!s) return ret_errno(resp, -1, G_EBADF);
    if (!v) {
        sock_put(s);
        return ret_errno(resp, -1, G_EINVAL);
    }
    int hl, hn, e = 0;
    if (!sockopt_host(level, name, &hl, &hn)) {
        bsd_unsupported("[bsd] setsockopt", name);
        sock_put(s);
        return ret_errno(resp, 0, 0);
    }
    int r;
    if (level == G_SOL_SOCKET && (name == G_SO_SNDTIMEO || name == G_SO_RCVTIMEO)) {
        // The guest's FreeBSD timeval (16 bytes) as the host's (its own layout: a 32-bit timeval on Windows).
        GSelectTimeval g;
        memset(&g, 0, sizeof g);
        memcpy(&g, (const void *)(uintptr_t)v->addr, v->size < sizeof g ? (size_t)v->size : sizeof g);
        struct timeval tv;
        tv.tv_sec = (time_t)g.sec;
        tv.tv_usec = (long)g.usec;  // (suseconds_t on Linux, the same width as long there; Windows' is long too)
        r = setsockopt(s->host, hl, hn, (const char *)&tv, (socklen_t)sizeof tv);
    } else
        r = setsockopt(s->host, hl, hn, (const char *)(uintptr_t)v->addr, (socklen_t)v->size);
    if (r) e = bsd_errno(bsd_host_error());
    sock_put(s);
    ret_errno(resp, 0, e);
}

// Listen (18): (fd, backlog)
static void cmd_listen(IpcReq *req, IpcResp *resp) {
    int32_t fd = IN(int32_t, 0), backlog = IN(int32_t, 4);
    BsdSock *s = sock_take(fd);
    if (!s) return ret_errno(resp, -1, G_EBADF);
    int e = listen(s->host, backlog) ? bsd_errno(bsd_host_error()) : 0;
    sock_put(s);
    ret_errno(resp, 0, e);
}

// Ioctl (19): (fd, request, bufcount) with up to four 0x21 inputs and four 0x22 outputs (libnx bsdIoctl).
// FIONREAD: the bytes waiting, into its output; FIONBIO: the value is its input; FIONWRITE: 0 (the console's FIONWRITE
// answers the bytes in the send queue, which host sockets don't expose); anything else: EOPNOTSUPP.
static void cmd_ioctl(IpcReq *req, IpcResp *resp) {
    int32_t fd = IN(int32_t, 0);
    uint32_t request = IN(uint32_t, 4);
    BsdSock *s = sock_take(fd);
    if (!s) return ret_errno(resp, -1, G_EBADF);
    int e = 0;
    uint32_t dir = request & G_IOC_DIR_MASK;
    if (request == G_FIONREAD) {
        IpcBuf *out = out_buf(req, 0);
        long n = bsd_host_avail(s->host);
        if (n < 0) e = bsd_errno(bsd_host_error());
        else if (!out || out->size < 4) e = G_EINVAL;
        else {
            int32_t val = (int32_t)n;
            guest_write(out, 0, &val, 4);
        }
    } else if (request == G_FIONBIO) {
        IpcBuf *in = in_buf(req, 0);
        if (!in || in->size < 4) e = G_EINVAL;
        else {
            int32_t val = 0;
            memcpy(&val, (const void *)(uintptr_t)in->addr, 4);
            bool on = val != 0;
            bsd_host_nonblock(s->host, on);
            lock_take();
            s->nonblock = on;
            lock_drop();
        }
    } else if (request == G_FIONWRITE) {
        IpcBuf *out = out_buf(req, 0);
        uint64_t v = 0;  // (a u_long on FreeBSD; the guest reads IOCPARM_LEN(request) = 4 bytes of it)
        if (!out || out->size < 4) e = G_EINVAL;
        else guest_write(out, 0, &v, 4);
    } else if (dir != 0 && G_IOCPARM_LEN(request) == 0) {
        e = 0;  // (a request with no data either way: nothing to do, as the console would)
    } else {
        bsd_unsupported("[bsd] ioctl request", (int32_t)request);
        e = G_EOPNOTSUPP;
    }
    sock_put(s);
    ret_errno(resp, 0, e);
}

// Fcntl (20): (fd, cmd, arg). F_GETFL answers the flags (O_NONBLOCK 0x800 when non-blocking), F_SETFL sets them (libnx
// sends 0x800, or 0); anything else is EOPNOTSUPP, as libnx itself refuses it.
static void cmd_fcntl(IpcReq *req, IpcResp *resp) {
    int32_t fd = IN(int32_t, 0), cmd = IN(int32_t, 4), arg = IN(int32_t, 8);
    BsdSock *s = sock_take(fd);
    if (!s) return ret_errno(resp, -1, G_EBADF);
    if (cmd == G_F_GETFL) {
        bool nb = sock_nonblock(s);
        sock_put(s);
        return ret_errno(resp, nb ? G_O_NONBLOCK : 0, 0);
    }
    if (cmd == G_F_SETFL) {
        if (arg & ~G_O_NONBLOCK) {  // (libnx: any other flag is EINVAL)
            sock_put(s);
            return ret_errno(resp, -1, G_EINVAL);
        }
        bool on = (arg & G_O_NONBLOCK) != 0;
        bsd_host_nonblock(s->host, on);
        lock_take();
        s->nonblock = on;
        lock_drop();
        sock_put(s);
        return ret_errno(resp, 0, 0);
    }
    sock_put(s);
    ret_errno(resp, -1, G_EOPNOTSUPP);
}

// Shutdown (22): (fd, how)
static void cmd_shutdown(IpcReq *req, IpcResp *resp) {
    int32_t fd = IN(int32_t, 0), how = IN(int32_t, 4);
    BsdSock *s = sock_take(fd);
    if (!s) return ret_errno(resp, -1, G_EBADF);
    int e = 0;
    if (how < 0 || how > 2) e = G_EINVAL;
    else bsd_host_shutdown(s->host, how);
    sock_put(s);
    ret_errno(resp, 0, e);
}

// ShutdownAllSockets (23): (how) - every socket of the table
static void cmd_shutdown_all(IpcReq *req, IpcResp *resp) {
    int32_t how = IN(int32_t, 0);
    if (how < 0 || how > 2) return ret_errno(resp, -1, G_EINVAL);
    lock_take();
    for (int i = 0; i < BSD_MAX_FDS; i++)
        if (bsd_fds[i] && bsd_fds[i]->host != BSD_NO_SOCKET) bsd_host_shutdown(bsd_fds[i]->host, how);
    lock_drop();
    ret_errno(resp, 0, 0);
}

// Close (26): (fd). The socket goes when its last fd (DuplicateSocket) and its last user are done with it.
static void cmd_close(IpcReq *req, IpcResp *resp) {
    int32_t fd = IN(int32_t, 0);
    bsd_socket_t h = BSD_NO_SOCKET;
    lock_take();
    BsdSock *s = sock_at(fd);
    if (!s) {
        lock_drop();
        return ret_errno(resp, -1, G_EBADF);
    }
    bsd_fds[fd] = NULL;
    if (--s->refs > 0) {  // (another fd still holds it)
        lock_drop();
        LOG("[bsd] close %d (a duplicate holds it)\n", fd);
        return ret_errno(resp, 0, 0);
    }
    s->closed = true;
    if (s->busy > 0) {  // (a thread is in it: the shutdown makes its call return; its sock_put frees it)
        h = s->host;
        lock_drop();
        if (h != BSD_NO_SOCKET) bsd_host_shutdown(h, 2);
        LOG("[bsd] close %d (a call still inside it)\n", fd);
        return ret_errno(resp, 0, 0);
    }
    lock_drop();
    sock_free(s);
    LOG("[bsd] close %d\n", fd);
    ret_errno(resp, 0, 0);
}

// DuplicateSocket (27): (fd, u32 padding, u64 reserved) - bsd:s only (Ryujinx: ENOENT for bsd:u). A second fd on the
// same socket, as dup(2): its close does nothing to the socket until the other one goes too.
static void cmd_dup(IpcReq *req, IpcResp *resp, bool privileged) {
    if (!privileged) return ret_errno(resp, -1, G_ENOENT);
    int32_t fd = IN(int32_t, 0);
    int nfd = -1;
    lock_take();
    BsdSock *s = sock_at(fd);
    if (s)
        for (int i = 0; i < BSD_MAX_FDS; i++)
            if (!bsd_fds[i]) {
                bsd_fds[i] = s;
                s->refs++;
                nfd = i;
                break;
            }
    lock_drop();
    if (!s) return ret_errno(resp, -1, G_EBADF);
    if (nfd < 0) return ret_errno(resp, -1, G_EMFILE);
    ret_errno(resp, nfd, 0);
}

// ------------------------------------------------------------------ the service
static void bsd_handler(Service *s, IpcReq *req, IpcResp *resp, bool privileged) {
    (void)s;
    if (g_rt_unwind) bsd_reboot_stop();  // (a reboot's guest threads: the sockets return, then this thread unwinds)
    switch (req->cmd) {
    case 0: cmd_register_client(req, resp); break;
    case 1: cmd_start_monitoring(req, resp); break;
    case 2: do_socket(req, resp, false, privileged); break;  // Socket
    case 3: do_socket(req, resp, true, privileged); break;   // SocketExempt
    case 4: ret_errno(resp, -1, G_EOPNOTSUPP); break;        // Open (/dev/bpf only; Ryujinx: EOPNOTSUPP)
    case 5: cmd_select(req, resp); break;
    case 6: cmd_poll(req, resp); break;
    case 7: ret_errno(resp, -1, G_EOPNOTSUPP); break;        // Sysctl (Ryujinx: EOPNOTSUPP)
    case 8: do_read(req, resp, false); break;                // Recv
    case 9: cmd_recvfrom(req, resp); break;
    case 10: do_send(req, resp, false, false); break;        // Send
    case 11: do_send(req, resp, false, true); break;         // SendTo
    case 12: cmd_accept(req, resp); break;
    case 13: do_bind(req, resp); break;
    case 14: cmd_connect(req, resp); break;
    case 15: cmd_name(req, resp, true); break;
    case 16: cmd_name(req, resp, false); break;
    case 17: cmd_get_sockopt(req, resp); break;
    case 18: cmd_listen(req, resp); break;
    case 19: cmd_ioctl(req, resp); break;
    case 20: cmd_fcntl(req, resp); break;
    case 21: cmd_set_sockopt(req, resp); break;
    case 22: cmd_shutdown(req, resp); break;
    case 23: cmd_shutdown_all(req, resp); break;
    case 24: do_send(req, resp, true, false); break;         // Write
    case 25: do_read(req, resp, true); break;                // Read
    case 26: cmd_close(req, resp); break;
    case 27: cmd_dup(req, resp, privileged); break;
    default:
        // Never a silent success: the SDK's calls are 0..27 here (28-31 are 7.0.0+'s mmsg / eventfd, not served).
        LOG("[bsd] %s unknown cmd %u (in %u bytes) -> EOPNOTSUPP\n", privileged ? "bsd:s" : "bsd:u", req->cmd,
            req->data_size);
        ret_errno(resp, -1, G_EOPNOTSUPP);
        break;
    }
}

SERVICE("bsd:u", bsd_u) { bsd_handler(s, req, resp, false); }
SERVICE("bsd:s", bsd_s) { bsd_handler(s, req, resp, true); }

// tests/bsd_test.c calls the two handlers directly (a SERVICE function is the section's; these are the same bodies).
void test_bsd_u(Service *s, IpcReq *req, IpcResp *resp) { bsd_handler(s, req, resp, false); }
void test_bsd_s(Service *s, IpcReq *req, IpcResp *resp) { bsd_handler(s, req, resp, true); }
