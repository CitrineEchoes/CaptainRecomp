// The BSD test's stand-in for the host resolver (`make test-bsd` compiles sfdnsres.c with BSD_TEST_NO_HOST_NETDB, which
// makes it call the host_* functions below instead of getaddrinfo / getnameinfo / getservbyname). tests/bsd_test.c
// defines them: they know localhost (127.0.0.1), 127.0.0.1 and "1027", so the test needs no name server and answers
// the same on every machine.
//
// The declarations are the host's own where it has them (so sfdnsres.c's calls keep the host's types), and the test
// file's stand-ins for the rest, on a machine without netdb.h.
#pragma once
#include <stddef.h>
#include <stdint.h>

#if defined(__has_include)
#if __has_include(<netdb.h>)
#define HOST_NETDB_HAVE_HEADER 1
#endif
#endif

#ifdef HOST_NETDB_HAVE_HEADER
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
/* unsigned int for socklen_t: the host's getnameinfo prototype on this platform (Linux's), which the test's
   definition matches too; and no _POSIX_C_SOURCE games, which would hide the host's AI_* / NI_* for everyone after. */
#else
struct addrinfo {
    int ai_flags, ai_family, ai_socktype, ai_protocol;
    size_t ai_addrlen;
    struct sockaddr *ai_addr;
    char *ai_canonname;
    struct addrinfo *ai_next;
};

struct hostent {
    char *h_name;
    char **h_aliases;
    int h_addrtype, h_length;
    char **h_addr_list;
};

struct servent {
    char *s_name;
    char **s_aliases;
    int s_port;
    char *s_proto;
};

int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res);
void freeaddrinfo(struct addrinfo *res);
int getnameinfo(const struct sockaddr *sa, unsigned int salen, char *host, unsigned int hostlen, char *serv,
                unsigned int servlen, int flags);
struct servent *getservbyname(const char *name, const char *proto);
#endif

int host_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res);
void host_freeaddrinfo(struct addrinfo *res);
int host_getnameinfo(const struct sockaddr *sa, unsigned int salen, char *host, unsigned int hostlen, char *serv,
                     unsigned int servlen, int flags);
struct servent *host_getservbyname(const char *name, const char *proto);
