// Network connection manager (nn::nifm, the game's online features). The nifm:u service here is a logging stub, so the
// SDK's client never got its service object and nn::nifm::SubmitNetworkRequest crashed on a null pointer. Replaced at
// the API level (these are the SDK's C++ functions: arguments from x0, a bool or nn::Result back in x0).
// Without the `online` setting (the default, vanilla) this is a console without a network: a request is decided at once
// (not on hold) and the network is never available, so the game carries on offline. With it (settings.c settings_online:
// the setting, or CTOAD_ONLINE=1) the request succeeds and the network is available (sockets: services/bsd.c,
// services/sfdnsres.c).
#include <string.h>

#include "../hle.h"
#include "../settings.h"

#ifdef _WIN32
#include <winsock2.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#define NIFM_NO_NETWORK MAKE_RESULT(110, 3400)  // (any failure: the game only checks for success)

// The host's primary IPv4 in network order: a UDP "connect" to a routable address has the OS pick the outgoing
// interface's address (nothing is sent); 127.0.0.1 with no route.
static uint32_t host_primary_ipv4(void) {
    struct sockaddr_in peer = {0}, self = {0};
    peer.sin_family = AF_INET;
    peer.sin_port = htons(9);
    peer.sin_addr.s_addr = htonl(0x08080808u);
    uint32_t ip = 0;
#ifdef _WIN32
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    int len = sizeof self;
    if (s != INVALID_SOCKET) {
        if (!connect(s, (const struct sockaddr *)&peer, sizeof peer) && !getsockname(s, (struct sockaddr *)&self, &len))
            ip = self.sin_addr.s_addr;
        closesocket(s);
    }
#else
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    socklen_t len = sizeof self;
    if (s >= 0) {
        if (!connect(s, (const struct sockaddr *)&peer, sizeof peer) && !getsockname(s, (struct sockaddr *)&self, &len))
            ip = self.sin_addr.s_addr;
        close(s);
    }
#endif
    return ip ? ip : htonl(0x7F000001u);
}

HLE_FUNC("_ZN2nn4nifm10InitializeEv", nifm_initialize) { c->x[0] = RES_OK; }
HLE_FUNC("_ZN2nn4nifm19SetLocalNetworkModeEb", nifm_set_local_network_mode) { (void)c; }
HLE_FUNC("_ZN2nn4nifm20SubmitNetworkRequestEv", nifm_submit_network_request) { (void)c; }
HLE_FUNC("_ZN2nn4nifm27SubmitNetworkRequestAndWaitEv", nifm_submit_network_request_and_wait) { (void)c; }
HLE_FUNC("_ZN2nn4nifm22IsNetworkRequestOnHoldEv", nifm_is_network_request_on_hold) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn4nifm18IsNetworkAvailableEv", nifm_is_network_available) { c->x[0] = settings_online(); }
HLE_FUNC("_ZN2nn4nifm26HandleNetworkRequestResultEv", nifm_handle_network_request_result) {
    c->x[0] = settings_online() ? RES_OK : NIFM_NO_NETWORK;
}
// (no proxy setting in either case: its struct's size isn't known here, and a failure means "none" to its callers)
HLE_FUNC("_ZN2nn4nifm22GetCurrentProxySettingEPNS0_12ProxySettingE", nifm_get_current_proxy_setting) {
    c->x[0] = NIFM_NO_NETWORK;
}
HLE_FUNC("_ZN2nn4nifm26GetCurrentPrimaryIpAddressEP7in_addr", nifm_get_current_primary_ip_address) {
    if (!settings_online()) { c->x[0] = NIFM_NO_NETWORK; return; }
    uint32_t ip = host_primary_ipv4();
    if (c->x[0]) memcpy((void *)(uintptr_t)c->x[0], &ip, 4);  // (the in_addr* argument)
    c->x[0] = RES_OK;
}
