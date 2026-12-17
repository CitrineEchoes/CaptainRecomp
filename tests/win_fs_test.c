// The host-folder filesystem's closes, on Windows: a file or folder opened through fsp-srv must have its host handle
// closed when the guest closes the object (runtime/ipc.c service_release -> Service.on_close), and again when a reboot's
// hook runs (runtime/services/fs.c RT_ON_RESET fs_reset). Windows refuses to delete a file or an empty folder that is
// still open elsewhere (EACCES -> the console's FS_TARGET_LOCKED), so each close is proved by the delete that follows:
// a file the game read once and then deletes or rewrites answered EACCES and the delete aborted the game (0x1f4002).
//
// The Windows counterpart of tests/fs_hostfs_test.c's relevant part (that one is POSIX: /proc/self/fd, fcntl). The
// service is driven the way the runtime reaches it: service_lookup("fsp-srv") finds it in the SERVICES registry
// (runtime/ipc.c), and the objects it returns carry their own handlers, called through Service.handler. Everything
// happens in a temporary folder; no game files, no guest thread.
//
// `make test-win-native` builds and runs it on Windows natively (MSYS2 UCRT64 clang, the CI's windows-2022 runner) or,
// cross-built by MinGW, under Wine on a Linux host.
#include <windows.h>
#include <io.h>
#include <direct.h>
#include <fcntl.h>
#include <sys/stat.h>

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/hle.h"
#include "../runtime/ipc.h"

// services/fs.c's test accessors: the host fd behind an IFile (the guest never sees it) and the reboot hook
// (RT_ON_RESET's fs_reset is static).
int test_fs_file_fd(Service *s);
void test_fs_reset(void);

// ---- the rest of the runtime fs.c reaches, none of it on this test's paths
Game g_game;
const char *g_romfs_dir = "";
static char g_tmp_root[512];

uint64_t plat_now_ns(void) {
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (uint64_t)((double)t.QuadPart * 1e9 / (double)f.QuadPart);
}

const char *rt_data_root(void) { return g_tmp_root; }
void rt_fail(const char *msg) {
    fprintf(stderr, "rt_fail: %s\n", msg);
    exit(2);
}
void rt_fatal_trace(void) { exit(2); }
// (the title menu's layout, hle/ct_layout.c: fs.c's romfs index asks for it in Captain Toad - not this test's game)
uint8_t *ct_title_layout(const uint8_t *szs, size_t n, size_t *out_n) {
    (void)szs, (void)n, (void)out_n;
    return NULL;
}

// runtime/platform/windows.c's positional I/O (win_compat.h declares it), which fs.c's IFile reads and writes use.
// This test links no platform file, so these are its own; nothing here shares an fd between threads.
ssize_t pread(int fd, void *buf, size_t n, off_t off) {
    return _lseeki64(fd, off, SEEK_SET) < 0 ? -1 : _read(fd, buf, (unsigned)n);
}
ssize_t pwrite(int fd, const void *buf, size_t n, off_t off) {
    return _lseeki64(fd, off, SEEK_SET) < 0 ? -1 : _write(fd, buf, (unsigned)n);
}
Module *loader_module(const char *name) {
    (void)name;
    return NULL;
}

uint8_t *yaz0_decode(const uint8_t *in, size_t n, size_t *out_n) {
    (void)in, (void)n;
    *out_n = 0;
    return NULL;
}
uint8_t *yaz0_store(const uint8_t *d, size_t n, const uint8_t *like, size_t *out_n) {
    (void)d, (void)n, (void)like;
    *out_n = 0;
    return NULL;
}
uint8_t *sarc_fill_missing(const uint8_t *mod, size_t mod_n, const uint8_t *orig, size_t orig_n, size_t *out_n,
                           int *added) {
    (void)mod, (void)mod_n, (void)orig, (void)orig_n;
    *out_n = 0, *added = 0;
    return NULL;
}

// runtime/ipc.c's only kernel dependencies: one session, always handle 0x101.
static KObject *g_session_obj;

uint32_t kernel_new_handle(KObject *o) {
    g_session_obj = o;
    return 0x101;
}
KObject *handle_get(uint32_t h) { return h == 0x101 ? g_session_obj : NULL; }

// ------------------------------------------------------------------ one IPC request
typedef struct {
    uint8_t raw[0x200];   // the command's data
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

// A guest buffer: in (a: the command's input) or out (b: what it answers into). Guest addresses are host addresses.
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

static int64_t out_i64(Call *c, int off) {
    int64_t v;
    memcpy(&v, c->data + off, 8);
    return v;
}

// The guest's own close: a type-2 message on the object's session handle (runtime/ipc.c), which is what ends in
// service_release -> on_close. The runtime wraps each returned object in a session (refs 1) - so does this.
static bool guest_close(Service *svc) {
    static KSession sess;
    static uint32_t msg[0x100];
    static Cpu cpu;
    memset(&sess, 0, sizeof sess);
    memset(&cpu, 0, sizeof cpu);
    memset(msg, 0, sizeof msg);
    sess.obj.type = KOBJ_SESSION;
    sess.svc = svc;
    svc->refs = 1;
    g_session_obj = &sess.obj;
    msg[0] = 2;  // message type: close
    cpu.tpidrro = (uint64_t)(uintptr_t)msg;
    return ipc_handle_request(&cpu, 0x101) == 0;
}

// ------------------------------------------------------------------ checks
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

// A temp folder of this run: %TEMP%\fs-hostfs-<pid>-<ticks> (removed at the end, with what is left in it).
static bool temp_dir(char *out, size_t n) {
    char base[400];
    DWORD m = GetTempPathA((DWORD)sizeof base, base);
    if (!m || m >= sizeof base) return false;
    snprintf(out, n, "%sfs-hostfs-%lu-%lu", base, (unsigned long)GetCurrentProcessId(),
             (unsigned long)GetTickCount());
    if (_mkdir(out) != 0) return false;
    snprintf(g_tmp_root, sizeof g_tmp_root, "%s", out);
    return true;
}

// The Windows handle behind an fs.c fd is gone once the fd is closed (_get_osfhandle refuses it).
static bool fd_closed(int fd) { return fd < 0 || _get_osfhandle(fd) == -1; }

static bool exists(const char *p) { return _access(p, 0) == 0; }

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    char root[512];
    if (!temp_dir(root, sizeof root)) {
        printf("FAIL  a temporary folder under %%TEMP%%\n");
        return 2;
    }
    _putenv_s("CTOAD_SAVE_DIR", root);  // open_host_fs's scratch root (as the benches use)

    Service *fsp = service_lookup("fsp-srv");
    check(fsp && !strcmp(fsp->name, "fsp-srv"), "service_lookup(\"fsp-srv\") found the service");
    if (!fsp) return 2;

    Call c;
    call_init(&c, 18);  // OpenSdCardFileSystem
    call_run(&c, fsp);
    check(c.resp.result == 0 && c.resp.nobjects == 1, "OpenSdCardFileSystem: result %#x, %d object(s)", c.resp.result,
          c.resp.nobjects);
    if (c.resp.nobjects != 1) return 2;
    Service *fs = c.resp.objects[0];
    check(fs && !strcmp(fs->name, "IFileSystem") && fs->on_close, "the object is IFileSystem, with an on_close");

    char host[1024];

    // ---- an IFile: open, write, "the guest closes it", the host handle is gone and the file can be deleted
    call_init(&c, 0);  // CreateFile(option, size)
    in32(&c, 0), in64(&c, 0);
    buf(&c, (void *)"file.bin", sizeof "file.bin", false);
    call_run(&c, fs);
    check(c.resp.result == 0, "CreateFile(file.bin): result %#x", c.resp.result);

    call_init(&c, 8);  // OpenFile(mode)
    in32(&c, 2);       // read/write
    buf(&c, (void *)"file.bin", sizeof "file.bin", false);
    call_run(&c, fs);
    check(c.resp.result == 0 && c.resp.nobjects == 1, "OpenFile(file.bin): result %#x, %d object(s)", c.resp.result,
          c.resp.nobjects);
    if (c.resp.nobjects != 1) return 2;
    Service *file = c.resp.objects[0];
    check(file && !strcmp(file->name, "IFile") && file->on_close, "the object is IFile, with an on_close");

    int fd = test_fs_file_fd(file);
    check(fd >= 0 && !fd_closed(fd), "the IFile has an open host fd %d", fd);

    call_init(&c, 1);  // Write(option, offset, size) <- A
    in32(&c, 0), in32(&c, 0), in64(&c, 0), in64(&c, 4);
    buf(&c, (void *)"abcd", 4, false);
    call_run(&c, file);
    check(c.resp.result == 0, "Write: result %#x", c.resp.result);

    char got[4] = {0};
    call_init(&c, 0);  // Read(option, offset, size) -> B
    in32(&c, 0), in32(&c, 0), in64(&c, 0), in64(&c, 4);
    buf(&c, got, sizeof got, true);
    call_run(&c, file);
    check(c.resp.result == 0 && !memcmp(got, "abcd", 4), "Read -> \"%.4s\"", got);

    snprintf(host, sizeof host, "%s/sdcard/file.bin", root);
    call_init(&c, 1);  // DeleteFile while it is open: Windows refuses (the console says the target is locked)
    buf(&c, (void *)"file.bin", sizeof "file.bin", false);
    call_run(&c, fs);
    check(c.resp.result != 0 && exists(host), "DeleteFile while the IFile is open: result %#x, %s (Windows: EACCES)",
          c.resp.result, host);

    check(guest_close(file), "the guest's close message (type 2) ended on IFile.on_close");
    check(file->state == NULL, "IFile closed: its state is dropped");
    check(fd_closed(fd), "the host fd %d is closed", fd);
    file->on_close(file);  // (a close is not repeated: a second one must be a no-op, never a double close)
    check(file->state == NULL, "a second IFile close is a no-op");

    call_init(&c, 1);  // DeleteFile
    buf(&c, (void *)"file.bin", sizeof "file.bin", false);
    call_run(&c, fs);
    check(c.resp.result == 0, "DeleteFile after the close: result %#x (Windows: EACCES while a handle is open)",
          c.resp.result);
    check(!exists(host), "%s is gone from the host", host);

    // ---- an IDirectory: open, "the guest closes it", its DIR's handle is gone and the folder can be deleted
    call_init(&c, 2);  // CreateDirectory
    buf(&c, (void *)"dir", sizeof "dir", false);
    call_run(&c, fs);
    check(c.resp.result == 0, "CreateDirectory(dir): result %#x", c.resp.result);

    call_init(&c, 9);  // OpenDirectory(mode)
    in32(&c, 3);       // files and directories
    buf(&c, (void *)"dir", sizeof "dir", false);
    call_run(&c, fs);
    check(c.resp.result == 0 && c.resp.nobjects == 1, "OpenDirectory(dir): result %#x, %d object(s)", c.resp.result,
          c.resp.nobjects);
    if (c.resp.nobjects != 1) return 2;
    Service *dir = c.resp.objects[0];
    check(dir && !strcmp(dir->name, "IDirectory") && dir->on_close, "the object is IDirectory, with an on_close");

    call_init(&c, 1);  // GetEntryCount
    call_run(&c, dir);
    check(c.resp.result == 0 && c.resp.data_size == 8 && out_i64(&c, 0) == 0, "GetEntryCount -> %lld",
          (long long)out_i64(&c, 0));

    check(guest_close(dir), "the guest's close message (type 2) ended on IDirectory.on_close");
    check(dir->state == NULL, "IDirectory closed: its state is dropped");
    dir->on_close(dir);
    check(dir->state == NULL, "a second IDirectory close is a no-op");

    call_init(&c, 3);  // DeleteDirectory
    buf(&c, (void *)"dir", sizeof "dir", false);
    call_run(&c, fs);
    check(c.resp.result == 0, "DeleteDirectory after the close: result %#x", c.resp.result);
    snprintf(host, sizeof host, "%s/sdcard/dir", root);
    check(!exists(host), "%s is gone from the host", host);

    // ---- an in-place reboot (runtime/main.c teardown, "Restart game"): fs_reset closes every live host handle even
    // though kernel_reset leaks the Services that own them, so the next boot can delete the files and nothing leaks.
    call_init(&c, 0);  // CreateFile(reboot.bin)
    in32(&c, 0), in64(&c, 0);
    buf(&c, (void *)"reboot.bin", sizeof "reboot.bin", false);
    call_run(&c, fs);
    check(c.resp.result == 0, "CreateFile(reboot.bin): result %#x", c.resp.result);

    call_init(&c, 8);  // OpenFile(mode)
    in32(&c, 2);
    buf(&c, (void *)"reboot.bin", sizeof "reboot.bin", false);
    call_run(&c, fs);
    check(c.resp.result == 0 && c.resp.nobjects == 1, "OpenFile(reboot.bin): result %#x, %d object(s)", c.resp.result,
          c.resp.nobjects);
    if (c.resp.nobjects != 1) return 2;
    Service *rfile = c.resp.objects[0];
    int rfd = test_fs_file_fd(rfile);
    check(rfd >= 0 && !fd_closed(rfd), "the reboot's IFile has an open host fd %d", rfd);

    call_init(&c, 2);  // CreateDirectory
    buf(&c, (void *)"rebootdir", sizeof "rebootdir", false);
    call_run(&c, fs);
    check(c.resp.result == 0, "CreateDirectory(rebootdir): result %#x", c.resp.result);

    call_init(&c, 9);  // OpenDirectory(mode)
    in32(&c, 3);
    buf(&c, (void *)"rebootdir", sizeof "rebootdir", false);
    call_run(&c, fs);
    check(c.resp.result == 0 && c.resp.nobjects == 1, "OpenDirectory(rebootdir): result %#x, %d object(s)",
          c.resp.result, c.resp.nobjects);
    if (c.resp.nobjects != 1) return 2;
    Service *rdir = c.resp.objects[0];

    test_fs_reset();  // (RT_ON_RESET's fs_reset, as runtime/main.c teardown runs it)
    check(test_fs_file_fd(rfile) == -1, "the reboot closed the IFile's host fd");
    check(fd_closed(rfd), "the host fd %d is closed", rfd);

    call_init(&c, 1);  // DeleteFile
    buf(&c, (void *)"reboot.bin", sizeof "reboot.bin", false);
    call_run(&c, fs);
    check(c.resp.result == 0, "DeleteFile after the reboot: result %#x (Windows: EACCES while a handle is open)",
          c.resp.result);
    snprintf(host, sizeof host, "%s/sdcard/reboot.bin", root);
    check(!exists(host), "%s is gone from the host", host);

    call_init(&c, 3);  // DeleteDirectory
    buf(&c, (void *)"rebootdir", sizeof "rebootdir", false);
    call_run(&c, fs);
    check(c.resp.result == 0, "DeleteDirectory after the reboot: result %#x", c.resp.result);
    snprintf(host, sizeof host, "%s/sdcard/rebootdir", root);
    check(!exists(host), "%s is gone from the host", host);

    // A late on_close (the Services are leaked, not closed) must not close a handle that took the old number.
    snprintf(host, sizeof host, "%s/sdcard/reused.bin", root);
    int reused = _open(host, _O_CREAT | _O_RDWR, 0644);
    check(reused == rfd, "a new host fd took the rebooted IFile's number %d", rfd);
    rfile->on_close(rfile);
    check(rfile->state == NULL, "the late IFile close drops its state");
    check(reused >= 0 && !fd_closed(reused), "the late IFile close left the new fd %d open", reused);
    int reused2 = _open(host, _O_CREAT | _O_RDWR, 0644);
    rdir->on_close(rdir);
    check(rdir->state == NULL, "the late IDirectory close drops its state");
    check(reused2 >= 0 && !fd_closed(reused2), "the late IDirectory close left the new fd %d open", reused2);
    if (reused >= 0) _close(reused);
    if (reused2 >= 0) _close(reused2);
    _unlink(host);

    // ---- the file system object itself: freed, no host handle (it only holds the root path)
    fs->on_close(fs);
    check(fs->state == NULL, "IFileSystem closed: its state is dropped");

    snprintf(host, sizeof host, "%s/sdcard", root);
    _rmdir(host);
    _rmdir(root);
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
