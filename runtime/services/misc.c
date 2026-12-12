// Small services: parental control, add-on content, and other mostly-stubbed interfaces.
#include <string.h>

#include "../hle.h"
#include "../ipc.h"

static void ok_logger(Service *s, IpcReq *req, IpcResp *resp) {
    LOG("[svc] %s cmd %u (ok)\n", s->name, req->cmd);
    resp_size(resp, 0x10);
}

static uint32_t new_event_handle(void) {
    uint32_t w, r;
    kernel_create_event_pair(&w, &r);
    return r;
}

// ------------------------------------------------------------------ pctl
static void pctl_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 1031: case 1035: case 1018: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;  // restrictions off
    case 1032: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;
    default: LOG("[pctl] IParentalControlService cmd %u (ok)\n", req->cmd); resp_size(resp, 0x10);
    }
}

static void pctl_root(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 0 || req->cmd == 1)
        ipc_return_object(resp, service_new("IParentalControlService", pctl_service, NULL));
}
SERVICE("pctl", pctl) { pctl_root(s, req, resp); }
SERVICE("pctl:s", pctl_s) { pctl_root(s, req, resp); }
SERVICE("pctl:a", pctl_a) { pctl_root(s, req, resp); }
SERVICE("pctl:r", pctl_r) { pctl_root(s, req, resp); }

// ------------------------------------------------------------------ bcat:u (no delivered content)
// Odyssey 1.4.1 mounts its BCAT delivery cache at boot and lists its directories (nn::bcat::
// EnumerateDeliveryCacheDirectory); the SDK aborts if the storage it opened isn't an object. As a console that has
// downloaded nothing: real objects, an empty directory list.
static void bcat_storage(Service *s, IpcReq *req, IpcResp *resp) {
    switch (req->cmd) {
    case 0: ipc_return_object(resp, service_new("IDeliveryCacheFileService", ok_logger, NULL)); break;
    case 1: ipc_return_object(resp, service_new("IDeliveryCacheDirectoryService", ok_logger, NULL)); break;
    case 10: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // EnumerateDeliveryCacheDirectory: none
    default: ok_logger(s, req, resp);
    }
}
SERVICE("bcat:u", bcat_u) {
    switch (req->cmd) {
    case 0: ipc_return_object(resp, service_new("IBcatService", ok_logger, NULL)); break;  // CreateBcatService
    case 1: case 2:  // CreateDeliveryCacheStorageService (/ WithApplicationId)
        ipc_return_object(resp, service_new("IDeliveryCacheStorageService", bcat_storage, NULL));
        break;
    default: ok_logger(s, req, resp);
    }
}

// ------------------------------------------------------------------ aoc:u (the add-on content there is: services/fs.c)
SERVICE("aoc:u", aoc_u) {
    (void)s;
    switch (req->cmd) {
    case 2: {  // CountAddOnContent
        int32_t ids[8];
        OUT(uint32_t, 0) = (uint32_t)fs_dlc_list(ids, 8);
        resp_size(resp, 4);
        break;
    }
    case 3: {  // ListAddOnContent(offset, count) -> B indices
        int32_t ids[8];
        int n = fs_dlc_list(ids, 8), from = IN(int32_t, 0), max = IN(int32_t, 4), k = 0;
        IpcBuf *b = out_buf(req, 0);
        if (b && max > (int)(b->size / 4)) max = (int)(b->size / 4);
        for (int i = from < 0 ? 0 : from; b && i < n && k < max; i++) ((int32_t *)(uintptr_t)b->addr)[k++] = ids[i];
        LOG("[aoc] add-on contents: %d (asked for %d from %d)\n", k, max, from);
        OUT(uint32_t, 0) = (uint32_t)k;
        resp_size(resp, 4);
        break;
    }
    case 5: OUT(uint64_t, 0) = AOC_BASE_ID; resp_size(resp, 8); break;  // GetAddOnContentBaseId
    case 8: resp->copy_handles[resp->ncopy++] = new_event_handle(); break;
    default: ok_logger(s, req, resp);
    }
}
