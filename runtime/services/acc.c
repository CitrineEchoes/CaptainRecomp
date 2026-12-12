// acc:u0 (one local user) and the preselected-user launch parameter.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"
#include "../paths.h"
#include "../settings.h"

// The one local user. Offline (vanilla) a fixed id; online (settings_online) one of this install's own - random, made
// once and kept in the data root - so two players of this port aren't the same player. Its nickname: settings_player_name - CTOAD_PLAYER_NAME,
// else the menu's Player name, else "Link".
uint8_t g_user_id[16] = {0x4c, 0x41, 0x52, 0x65, 0x63, 0x6f, 0x6d, 0x70, 0x01, 0, 0, 0, 0, 0, 0, 0x01};

void acc_user_id_init(void) {
    static int done;
    if (done || !settings_online()) return;
    done = 1;
    char path[1200];
    snprintf(path, sizeof path, "%s/online-account.bin", rt_data_root());
    uint8_t id[16];
    FILE *f = fopen(path, "rb");
    if (f && fread(id, 1, 16, f) == 16) {
        fclose(f);
        memcpy(g_user_id, id, 16);
        return;
    }
    if (f) fclose(f);
    for (int i = 0; i < 16; i += 4) {
#ifdef _WIN32
        unsigned int r = 0;
        rand_s(&r);
#else
        uint32_t r = arc4random();
#endif
        memcpy(id + i, &r, 4);
    }
    id[15] |= 1;  // (never the zero id: nn::account's "no user")
    if ((f = fopen(path, "wb"))) { fwrite(id, 1, 16, f); fclose(f); }
    memcpy(g_user_id, id, 16);
    LOG("[acc] online: this install's own account id (%s)\n", path);
}

static const char *user_name(void) {
    return settings_player_name();
}

static void write_uid_list(IpcReq *req) {
    IpcBuf *c = out_buf(req, 0);
    if (!c) return;
    memset((void *)(uintptr_t)c->addr, 0, c->size);
    if (c->size >= 16) memcpy((void *)(uintptr_t)c->addr, g_user_id, 16);
}

static void profile(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: case 1: {  // Get / GetBase -> ProfileBase {uid, u64 timestamp, nickname[0x21]}
        memset(resp->data, 0, 0x38);
        memcpy(resp->data, g_user_id, 16);
        *(uint64_t *)(resp->data + 16) = 1600000000;
        snprintf((char *)resp->data + 24, 0x21, "%s", user_name());  // (nickname: 0x20 bytes and its terminator)
        resp_size(resp, 0x38);
        if (req->cmd == 0 && out_buf(req, 0)) memset((void *)(uintptr_t)out_buf(req, 0)->addr, 0, out_buf(req, 0)->size);
        break;
    }
    case 10: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // GetImageSize
    case 11: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // LoadImage
    default: LOG("[acc] IProfile cmd %u (ok)\n", req->cmd);
    }
}

static void manager(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: break;  // CheckAvailability
    case 1: OUT(uint64_t, 0) = 0x1234567890abcdefull; resp_size(resp, 8); break;  // GetAccountId
    default: LOG("[acc] IManagerForApplication cmd %u (ok)\n", req->cmd); resp_size(resp, 0x10);
    }
}

SERVICE("acc:u0", acc_u0) {
    (void)s;
    acc_user_id_init();
    switch (req->cmd) {
    case 0: OUT(int32_t, 0) = 1; resp_size(resp, 4); break;  // GetUserCount
    case 1: OUT(uint8_t, 0) = !memcmp(req->data, g_user_id, 16); resp_size(resp, 1); break;
    case 2: case 3: case 141: write_uid_list(req); break;  // ListAllUsers / ListOpenUsers / ListQualifiedUsers
    case 4: case 51: memcpy(resp->data, g_user_id, 16); resp_size(resp, 16); break;  // GetLastOpenedUser
    case 5: ipc_return_object(resp, service_new("IProfile", profile, NULL)); break;
    case 50: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;
    case 100: case 140: break;  // InitializeApplicationInfo
    case 101: ipc_return_object(resp, service_new("IManagerForApplication", manager, NULL)); break;
    case 150: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;  // IsUserAccountSwitchLocked
    default: LOG("[acc] acc:u0 cmd %u (ok)\n", req->cmd); resp_size(resp, 0x10);
    }
}
