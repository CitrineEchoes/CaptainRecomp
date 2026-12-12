// fsp-srv: RomFS as a raw storage image, save data and SD card backed by host directories.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../hle.h"
#include "../ipc.h"
#include "../paths.h"
#include "../romfs_read.h"

#define FS_PATH_NOT_FOUND MAKE_RESULT(2, 1)
#define FS_PATH_EXISTS MAKE_RESULT(2, 2)
#define FS_TARGET_LOCKED MAKE_RESULT(2, 7)
#define FS_NOT_EMPTY MAKE_RESULT(2, 8)
#define FS_INVALID_HANDLE 0xE401  // (runtime/kernel.c R_INVALID_HANDLE: ipc.c's answer for a handle that isn't one)

const char *g_save_dir = "save";
static int romfs_fd = -1;

// ------------------------------------------------------------------ RomFS file index (offset -> path)
// Lets the runtime see which game files are being streamed (e.g. which level is loading).
typedef struct { uint64_t off, size; char *path; uint32_t meta; } RomFile;
static RomFile *rom_files;
static int rom_nfiles;
static uint64_t rom_data_off;
// A file of the image served with other contents (romfs_override): its entry in the file table (its data offset and
// size, 16 bytes at meta_at) changed on the way to the game, its new bytes past the image's end (at img_off)
typedef struct { uint64_t meta_at, img_off; uint8_t *data; size_t n; } RomOverride;
static RomOverride rom_ovr[8];
static int rom_novr;
static uint64_t rom_fmeta_off, rom_img_size, rom_end;  // (rom_end: the image's size as the game sees it)

// (objects and their host handles, below: closes the IFile / IDirectory handles a reboot would otherwise leak)
static void hostobjs_close_all(void);

// Reboot: the index is built again when the game opens the RomFS again.
RT_ON_RESET(fs_reset) {
    hostobjs_close_all();  // (their Services are leaked by kernel_reset, so no on_close runs for them)
    for (int i = 0; i < rom_nfiles; i++) free(rom_files[i].path);
    free(rom_files);
    rom_files = NULL, rom_nfiles = 0, rom_data_off = 0;
    for (int i = 0; i < rom_novr; i++) free(rom_ovr[i].data);
    rom_novr = 0, rom_fmeta_off = rom_img_size = rom_end = 0;
    if (romfs_fd >= 0) close(romfs_fd);
    romfs_fd = -1;
    g_save_dir = "save";
}

static int rom_cmp(const void *a, const void *b) {
    const RomFile *x = a, *y = b;
    return x->off < y->off ? -1 : x->off > y->off;
}

static void rom_dir_path(const uint8_t *dmeta, uint32_t dsize, uint32_t dir, char *out, size_t cap) {
    char parts[16][256];
    int n = 0;
    while (dir != 0 && dir < dsize && n < 16) {  // root (offset 0) has an empty name
        uint32_t parent, namelen;
        memcpy(&parent, dmeta + dir, 4);
        memcpy(&namelen, dmeta + dir + 0x14, 4);
        if (namelen > 255) namelen = 255;
        memcpy(parts[n], dmeta + dir + 0x18, namelen);
        parts[n][namelen] = 0;
        n++;
        dir = parent;
    }
    out[0] = 0;
    for (int i = n - 1; i >= 0; i--) { strlcat(out, parts[i], cap); strlcat(out, "/", cap); }
}

static uint8_t *romfs_index_read(const char *path, size_t *n);
static bool romfs_override(const char *path, uint8_t *data, size_t n);
static void rom_index(int fd) {
    uint64_t h[10];
    if (pread(fd, h, sizeof h, 0) != (ssize_t)sizeof h) return;
    // header: size, dir hash (off,size), dir meta (off,size), file hash (off,size), file meta (off,size), data off
    uint64_t doff = h[3], dsz = h[4], foff = h[7], fsz = h[8];
    rom_data_off = h[9];
    rom_fmeta_off = foff;
    struct stat sb;
    rom_img_size = rom_end = fstat(fd, &sb) ? 0 : (uint64_t)sb.st_size;
    uint8_t *dmeta = malloc(dsz), *fmeta = malloc(fsz);
    if (pread(fd, dmeta, dsz, (off_t)doff) != (ssize_t)dsz || pread(fd, fmeta, fsz, (off_t)foff) != (ssize_t)fsz) return;
    int cap = 4096;
    rom_files = malloc(sizeof(RomFile) * cap);
    for (uint64_t o = 0; o + 0x20 <= fsz;) {
        uint32_t parent, namelen;
        uint64_t data, size;
        memcpy(&parent, fmeta + o, 4);
        memcpy(&data, fmeta + o + 8, 8);
        memcpy(&size, fmeta + o + 0x10, 8);
        memcpy(&namelen, fmeta + o + 0x1C, 4);
        char dir[1024], name[256];
        rom_dir_path(dmeta, (uint32_t)dsz, parent, dir, sizeof dir);
        uint32_t nl = namelen > 255 ? 255 : namelen;
        memcpy(name, fmeta + o + 0x20, nl);
        name[nl] = 0;
        if (rom_nfiles == cap) { cap *= 2; rom_files = realloc(rom_files, sizeof(RomFile) * cap); }
        char *path = malloc(strlen(dir) + nl + 1);
        strcpy(path, dir);
        strcat(path, name);
        rom_files[rom_nfiles++] = (RomFile){rom_data_off + data, size, path, (uint32_t)o};
        o += 0x20 + ((namelen + 3) & ~3u);
    }
    qsort(rom_files, rom_nfiles, sizeof *rom_files, rom_cmp);
    free(dmeta);
    free(fmeta);
    LOG("[fs] romfs index: %d files\n", rom_nfiles);
    if (game_is_captain_toad()) {  // (the title menu's eShop button: a text button, hle/ct_layout.c)
        extern uint8_t *ct_title_layout(const uint8_t *szs, size_t n, size_t *out_n);
        // (the Japanese one is a file of its own: not changed, the menu crashed in that language - 2026-12-10)
        static const char *const title[] = {"LayoutData/SeasonSelect.szs", "LocalizedData/JPja/LayoutData/SeasonSelect.szs"};
        for (int i = 0; i < 2; i++) {
            size_t n = 0, out_n = 0;
            uint8_t *orig = romfs_index_read(title[i], &n), *ours = orig ? ct_title_layout(orig, n, &out_n) : NULL;
            if (ours) romfs_override(title[i], ours, out_n);
            free(orig);
        }
    }
}

// RomFS image read: the image's own bytes, with the overridden files' entries and contents (romfs_override)
static ssize_t romfs_read(int fd, uint8_t *dst, uint64_t size, uint64_t off) {
    if (!rom_novr) return pread(fd, dst, size, (off_t)off);
    if (off >= rom_end) return 0;
    if (size > rom_end - off) size = rom_end - off;
    uint64_t real = off < rom_img_size ? (rom_img_size - off < size ? rom_img_size - off : size) : 0;
    ssize_t n = real ? pread(fd, dst, real, (off_t)off) : 0;
    if (n < 0) return n;
    if ((uint64_t)n < size) memset(dst + n, 0, size - (uint64_t)n);
    for (int i = 0; i < rom_novr; i++) {
        const RomOverride *v = &rom_ovr[i];
        uint8_t ent[16];
        uint64_t data = v->img_off - rom_data_off, len = v->n;
        memcpy(ent, &data, 8), memcpy(ent + 8, &len, 8);
        const struct { uint64_t at, n; const uint8_t *src; } part[2] = {{v->meta_at, 16, ent}, {v->img_off, v->n, v->data}};
        for (int k = 0; k < 2; k++) {
            uint64_t lo = part[k].at > off ? part[k].at : off, hi = part[k].at + part[k].n < off + size ? part[k].at + part[k].n : off + size;
            if (lo < hi) memcpy(dst + (lo - off), part[k].src + (lo - part[k].at), hi - lo);
        }
    }
    return (ssize_t)size;
}

// The game's file path (as "LayoutData/SeasonSelect.szs") read whole from the image; NULL: not there
static uint8_t *romfs_index_read(const char *path, size_t *n) {
    for (int i = 0; i < rom_nfiles; i++) {
        if (strcmp(rom_files[i].path, path)) continue;
        uint8_t *d = malloc(rom_files[i].size ? rom_files[i].size : 1);
        if (d && pread(romfs_fd, d, rom_files[i].size, (off_t)rom_files[i].off) == (ssize_t)rom_files[i].size) {
            *n = rom_files[i].size;
            return d;
        }
        free(d);
        return NULL;
    }
    return NULL;
}

// The game's file path served with data instead (n bytes, taken over: freed at a reboot). Before the game reads the
// image's tables: from rom_index.
static bool romfs_override(const char *path, uint8_t *data, size_t n) {
    for (int i = 0; i < rom_nfiles && rom_novr < 8; i++) {
        if (strcmp(rom_files[i].path, path)) continue;
        uint64_t at = (rom_end + 15) & ~15ull;
        rom_ovr[rom_novr++] = (RomOverride){rom_fmeta_off + rom_files[i].meta + 8, at, data, n};
        rom_end = at + n;
        LOG("[fs] %s: our own version (%zu bytes)\n", path, n);
        return true;
    }
    free(data);
    return false;
}

// Path of the RomFS file containing image offset `off` (NULL if none).
const char *romfs_file_at(uint64_t off) {
    int lo = 0, hi = rom_nfiles - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (off < rom_files[mid].off) hi = mid - 1;
        else if (off >= rom_files[mid].off + rom_files[mid].size) lo = mid + 1;
        else return rom_files[mid].path;
    }
    return NULL;
}

// ------------------------------------------------------------------ objects and their host handles
// Every object fs.c hands out keeps its host handle (an fd, a DIR) on the Service's state until the guest's last
// reference goes: runtime/ipc.c service_release calls on_close then. A close can come while a request on the object
// runs (a domain object's id closed from another session), so the state is not freed under that request: the request
// takes it (busy++), the close marks it (closed), and the last one out frees it.
typedef struct HostObj {
    int busy;     // requests using it now
    bool closed;  // the guest closed it: the last request frees it (or the close does, when none runs)
    struct HostObj *next;                 // every live object with a host handle (fs_reset closes them)
    void (*close_host)(struct HostObj *);  // closes the handle, leaving it -1 / NULL
} HostObj;

static pthread_mutex_t hostobj_lock = PTHREAD_MUTEX_INITIALIZER;
static HostObj *hostobjs;  // (guarded by hostobj_lock)

// A new IFile / IDirectory: tracked so an in-place reboot closes its host handle even though kernel_reset leaks the
// Service that owns it (no on_close then).
static void hostobj_track(HostObj *o, void (*close_host)(HostObj *)) {
    o->close_host = close_host;
    pthread_mutex_lock(&hostobj_lock);
    o->next = hostobjs;
    hostobjs = o;
    pthread_mutex_unlock(&hostobj_lock);
}

static void hostobj_untrack(HostObj *o) {
    pthread_mutex_lock(&hostobj_lock);
    for (HostObj **p = &hostobjs; *p; p = &(*p)->next)
        if (*p == o) {
            *p = o->next;
            break;
        }
    pthread_mutex_unlock(&hostobj_lock);
}

// Free a state no request uses any more (its host handle already closed, or closed here).
static void hostobj_free(HostObj *o, void (*free_state)(HostObj *)) {
    hostobj_untrack(o);
    free_state(o);
}

// A request takes its state for its length; NULL: the guest has closed the object.
static HostObj *hostobj_take(Service *s) {
    pthread_mutex_lock(&hostobj_lock);
    HostObj *o = s->state;
    if (o && !o->closed) o->busy++;
    else o = NULL;
    pthread_mutex_unlock(&hostobj_lock);
    return o;
}

// The end of a request: the last user of a closed object frees it.
static void hostobj_put(HostObj *o, void (*free_state)(HostObj *)) {
    pthread_mutex_lock(&hostobj_lock);
    bool free_now = --o->busy <= 0 && o->closed;
    pthread_mutex_unlock(&hostobj_lock);
    if (free_now) hostobj_free(o, free_state);
}

// on_close: no new request can take it; a request still inside frees it when it returns.
static void hostobj_close(Service *s, void (*free_state)(HostObj *)) {
    pthread_mutex_lock(&hostobj_lock);
    HostObj *o = s->state;
    s->state = NULL;
    bool free_now = false;
    if (o) {
        o->closed = true;
        free_now = o->busy == 0;
    }
    pthread_mutex_unlock(&hostobj_lock);
    if (free_now) hostobj_free(o, free_state);
}

// Reboot (RT_ON_RESET, after every guest thread stopped): close the host handles the objects still hold. The state
// itself stays allocated - a leaked Service still points at it - marked closed, so a later on_close frees it without
// closing the handle a second time (that fd number may be a new file's by then).
static void hostobjs_close_all(void) {
    pthread_mutex_lock(&hostobj_lock);
    for (HostObj *o = hostobjs; o; o = o->next) {
        if (o->closed) continue;
        o->closed = true;
        if (o->busy == 0 && o->close_host) o->close_host(o);  // (busy: that request's put closes it)
    }
    hostobjs = NULL;
    pthread_mutex_unlock(&hostobj_lock);
}

// ------------------------------------------------------------------ IStorage (raw RomFS image)
typedef struct { HostObj o; int fd; uint64_t size; bool dlc; } Storage;  // (dlc: an add-on content's image, not romfs_fd)

// (the fd is romfs_fd, the service's own: fs_reset closes it, a Storage object never does)
static void storage_free(HostObj *o) {
    if (((Storage *)o)->dlc) close(((Storage *)o)->fd);  // (an add-on content's: opened for this object)
    free(o);
}

static void storage_close(Service *s) { hostobj_close(s, storage_free); }

static void storage(Service *s, IpcReq *req, IpcResp *resp) {
    Storage *st = (Storage *)hostobj_take(s);
    if (!st) {
        resp->result = FS_INVALID_HANDLE;  // (the guest closed it while this request ran)
        return;
    }
    switch (req->cmd) {
    case 0: {  // Read(offset, size) -> B buffer
        uint64_t off = IN(uint64_t, 0), size = IN(uint64_t, 8);
        IpcBuf *b = out_buf(req, 0);
        if (!b) { resp->result = MAKE_RESULT(2, 6001); break; }
        if (size > b->size) size = b->size;
        ssize_t n = st->dlc ? pread(st->fd, (uint8_t *)(uintptr_t)b->addr, size, (off_t)off)
                            : romfs_read(st->fd, (uint8_t *)(uintptr_t)b->addr, size, off);
        if (n < 0) LOG("[fs] storage read failed at %llx: %s\n", off, strerror(errno));
        if (st->dlc) break;
        {
            const char *path = romfs_file_at(off);
            static const char *last;
            if (path && path != last) {
                last = path;
                if (getenv("CTOAD_LOG_FILES")) LOG("[fs] read %s\n", path);
            }
        }
        static uint64_t reads, bytes;
        reads++;
        bytes += size;
        if ((reads & (reads - 1)) == 0) LOG("[fs] romfs reads: %llu (%llu KB)\n", reads, bytes >> 10);
        break;
    }
    case 4: OUT(uint64_t, 0) = st->size; resp_size(resp, 8); break;  // GetSize
    default: LOG("[fs] IStorage cmd %u (ok)\n", req->cmd);
    }
    hostobj_put(&st->o, storage_free);
}

static Service *open_romfs_storage(void) {
    if (romfs_fd < 0) {
        char path[1024];
        // extracted/romfs.bin (CTOAD_TEST_CRASH=missing-file, tests of the crash report: a name that isn't there)
        const char *test = getenv("CTOAD_TEST_CRASH");
        snprintf(path, sizeof path, "%s%s.bin", g_romfs_dir, test && !strcmp(test, "missing-file") ? "-missing" : "");
        romfs_fd = open(path, O_RDONLY);
        if (romfs_fd < 0) FATAL("cannot open %s (the game files: README.md)\n", path);
        rom_index(romfs_fd);
    }
    Storage *st = calloc(1, sizeof *st);
    st->fd = romfs_fd;
    struct stat sb;
    st->size = rom_end ? rom_end : fstat(romfs_fd, &sb) ? 0 : (uint64_t)sb.st_size;  // (with the overridden files' bytes)
    Service *svc = service_new("IStorage(romfs)", storage, st);
    svc->on_close = storage_close;
    return svc;
}

// Add-on content (the paid episode): the player's own, a RomFS image each - <data root>/dlc/1.bin (its stages and
// objects: runtime/dlc.h makes it), 2.bin (its mark of purchase: the game plays without it). Not there: the game is as
// without it.
static int dlc_open(int index) {
    char path[32];
    snprintf(path, sizeof path, "dlc/%d.bin", index);
    return open(path, O_RDONLY);
}
int fs_dlc_list(int32_t *out, int max) {  // the contents there are, by number (aoc:u, services/misc.c)
    int n = 0;
    for (int i = 1; i <= 2 && n < max; i++) {
        int fd = dlc_open(i);
        if (fd >= 0) close(fd), out[n++] = i;
    }
    return n;
}
static Service *open_dlc_storage(uint64_t id) {  // NULL: not an add-on content that is there
    if (id <= AOC_BASE_ID || id - AOC_BASE_ID > 2) return NULL;
    int fd = dlc_open((int)(id - AOC_BASE_ID));
    if (fd < 0) return NULL;
    struct stat sb;
    Storage *st = calloc(1, sizeof *st);
    st->fd = fd, st->dlc = true, st->size = fstat(fd, &sb) ? 0 : (uint64_t)sb.st_size;
    LOG("[fs] add-on content %d opened (%llu bytes)\n", (int)(id - AOC_BASE_ID), (unsigned long long)st->size);
    Service *svc = service_new("IStorage(dlc)", storage, st);
    svc->on_close = storage_close;
    return svc;
}

// ------------------------------------------------------------------ host-directory filesystem
typedef struct { HostObj o; char root[1024]; } HostFs;
typedef struct { HostObj o; int fd; char path[1100]; } HostFile;
typedef struct { HostObj o; DIR *d; char path[1024]; int mode; } HostDir;

static void hostfs_free(HostObj *o) { free(o); }  // (a path, no host handle)

static void hostfile_close_host(HostObj *o) {
    HostFile *f = (HostFile *)o;
    if (f->fd >= 0) close(f->fd);
    f->fd = -1;
}

static void hostdir_close_host(HostObj *o) {
    HostDir *d = (HostDir *)o;
    if (d->d) closedir(d->d);
    d->d = NULL;
}

static void hostfile_free(HostObj *o) {
    hostfile_close_host(o);
    free(o);
}

static void hostdir_free(HostObj *o) {
    hostdir_close_host(o);
    free(o);
}

static void hostfs_close(Service *s) { hostobj_close(s, hostfs_free); }

static void hostfile_close(Service *s) { hostobj_close(s, hostfile_free); }

static void hostdir_close(Service *s) { hostobj_close(s, hostdir_free); }

// tests/fs_hostfs_test.c and tests/win_fs_test.c drive these handlers directly and need the host fd the guest never
// sees, and the reboot hook (RT_ON_RESET's fs_reset is static).
int test_fs_file_fd(Service *s) {
    HostFile *f = s->state;
    return f ? f->fd : -1;
}

void test_fs_reset(void) { fs_reset(); }

static const char *in_path(IpcReq *req, int i) {
    if (i < req->nx) return (const char *)(uintptr_t)req->x[i].addr;
    if (i < req->na) return (const char *)(uintptr_t)req->a[i].addr;
    return "";
}

static void host_path(HostFs *fs, const char *p, char *out, size_t n) {
    snprintf(out, n, "%s%s%s", fs->root, p[0] == '/' ? "" : "/", p);
}

static uint32_t errno_result(void) {
    if (errno == ENOENT || errno == ENOTDIR) return FS_PATH_NOT_FOUND;
    if (errno == EEXIST) return FS_PATH_EXISTS;
    if (errno == ENOTEMPTY) return FS_NOT_EMPTY;
    // Windows reports a file still open elsewhere (or one it can't share) as EACCES on unlink / rename; the console
    // says the target is locked. A file the guest read and then deletes or rewrites answered the catch-all 0x1f4002,
    // which the SDK's nn::fs::DeleteFile turns into an abort. EPERM / EBUSY are the same case elsewhere.
    if (errno == EACCES || errno == EPERM || errno == EBUSY) return FS_TARGET_LOCKED;
    return MAKE_RESULT(2, 4000);
}

static void file(Service *s, IpcReq *req, IpcResp *resp) {
    HostFile *f = (HostFile *)hostobj_take(s);
    if (!f) {
        resp->result = FS_INVALID_HANDLE;  // (the guest closed it while this request ran)
        return;
    }
    switch (req->cmd) {
    case 0: {  // Read(option, offset, size) -> B
        int64_t off = IN(int64_t, 8), size = IN(int64_t, 16);
        IpcBuf *b = out_buf(req, 0);
        if ((uint64_t)size > b->size) size = (int64_t)b->size;
        ssize_t n = pread(f->fd, (void *)(uintptr_t)b->addr, (size_t)size, off);
        if (strstr(f->path, "savedata"))
            LOG("[save] read %s off %lld size %lld -> guest %llx\n", f->path, (long long)off, (long long)size, (unsigned long long)b->addr);
        OUT(int64_t, 0) = n < 0 ? 0 : n;
        resp_size(resp, 8);
        break;
    }
    case 1: {  // Write(option, offset, size) <- A
        int64_t off = IN(int64_t, 8), size = IN(int64_t, 16);
        IpcBuf *a = in_buf(req, 0);
        if (strstr(f->path, "savedata"))
            LOG("[save] write %s off %lld size %lld <- guest %llx\n", f->path, (long long)off, (long long)size, (unsigned long long)a->addr);
        if (pwrite(f->fd, (void *)(uintptr_t)a->addr, (size_t)size, off) < 0) resp->result = errno_result();
        break;
    }
    case 2: {  // Flush (save data: the game's autosave)
        uint64_t t0 = plat_now_ns();
        fsync(f->fd);
        uint64_t ms = (plat_now_ns() - t0) / 1000000;
        if (ms >= 20) LOG("[fs] flush %s took %llu ms\n", f->path, (unsigned long long)ms);
        break;
    }
    case 3: if (ftruncate(f->fd, IN(int64_t, 0))) resp->result = errno_result(); break;
    case 4: {
        struct stat sb;
        fstat(f->fd, &sb);
        OUT(int64_t, 0) = sb.st_size;
        resp_size(resp, 8);
        break;
    }
    default: LOG("[fs] IFile cmd %u (ok)\n", req->cmd);
    }
    hostobj_put(&f->o, hostfile_free);
}

static void directory(Service *s, IpcReq *req, IpcResp *resp) {
    HostDir *d = (HostDir *)hostobj_take(s);
    if (!d) {
        resp->result = FS_INVALID_HANDLE;  // (the guest closed it while this request ran)
        return;
    }
    switch (req->cmd) {
    case 0: {  // Read -> B buffer of 0x310-byte entries
        IpcBuf *b = out_buf(req, 0);
        uint8_t *out = (uint8_t *)(uintptr_t)b->addr;
        int64_t max = (int64_t)(b->size / 0x310), n = 0;
        struct dirent *e;
        while (n < max && (e = readdir(d->d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
#ifdef _WIN32  // no d_type
            char full[2048];
            struct stat es;
            snprintf(full, sizeof full, "%s/%s", d->path, e->d_name);
            bool isdir = !stat(full, &es) && S_ISDIR(es.st_mode);
#else
            bool isdir = e->d_type == DT_DIR;
#endif
            if ((isdir && !(d->mode & 1)) || (!isdir && !(d->mode & 2))) continue;
            uint8_t *ent = out + n * 0x310;
            memset(ent, 0, 0x310);
            strncpy((char *)ent, e->d_name, 0x300);
            ent[0x304] = isdir ? 0 : 1;
            if (!isdir) {
                char p[2048];
                struct stat sb;
                snprintf(p, sizeof p, "%s/%s", d->path, e->d_name);
                if (!stat(p, &sb)) *(int64_t *)(ent + 0x308) = sb.st_size;
            }
            n++;
        }
        OUT(int64_t, 0) = n;
        resp_size(resp, 8);
        break;
    }
    case 1: {  // GetEntryCount
        long pos = telldir(d->d);
        rewinddir(d->d);
        int64_t n = 0;
        struct dirent *e;
        while ((e = readdir(d->d)))
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) n++;
        seekdir(d->d, pos);
        OUT(int64_t, 0) = n;
        resp_size(resp, 8);
        break;
    }
    }
    hostobj_put(&d->o, hostdir_free);
}

static int rm_rf(const char *p, bool keep_root) {
    DIR *d = opendir(p);
    if (!d) return unlink(p);
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char c[2048];
        snprintf(c, sizeof c, "%s/%s", p, e->d_name);
        rm_rf(c, false);
    }
    closedir(d);
    return keep_root ? 0 : rmdir(p);
}

static void filesystem(Service *s, IpcReq *req, IpcResp *resp) {
    HostFs *fs = (HostFs *)hostobj_take(s);
    if (!fs) {
        resp->result = FS_INVALID_HANDLE;  // (the guest closed it while this request ran)
        return;
    }
    char p[2048], p2[2048];
    host_path(fs, in_path(req, 0), p, sizeof p);
    switch (req->cmd) {
    case 0: {  // CreateFile(option, size)
        int fd = open(p, O_CREAT | O_EXCL | O_RDWR, 0644);
        if (fd < 0) { resp->result = errno_result(); break; }
        if (ftruncate(fd, IN(int64_t, 8))) resp->result = errno_result();
        close(fd);
        break;
    }
    case 1: if (unlink(p)) resp->result = errno_result(); break;
    case 2: if (mkdir(p, 0755)) resp->result = errno_result(); break;
    case 3: if (rmdir(p)) resp->result = errno_result(); break;
    case 4: if (rm_rf(p, false)) resp->result = errno_result(); break;
    case 5: case 6:
        host_path(fs, in_path(req, 1), p2, sizeof p2);
        if (rename(p, p2)) resp->result = errno_result();
        break;
    case 7: {  // GetEntryType
        struct stat sb;
        if (stat(p, &sb)) { resp->result = FS_PATH_NOT_FOUND; break; }
        OUT(uint32_t, 0) = S_ISDIR(sb.st_mode) ? 0 : 1;
        resp_size(resp, 4);
        break;
    }
    case 8: {  // OpenFile(mode)
        uint32_t mode = IN(uint32_t, 0);
        int fd = open(p, (mode & 2) ? O_RDWR : O_RDONLY);
        if (fd < 0) { resp->result = errno_result(); break; }
        HostFile *f = calloc(1, sizeof *f);
        f->fd = fd;
        strlcpy(f->path, p, sizeof f->path);
        hostobj_track(&f->o, hostfile_close_host);
        Service *svc = service_new("IFile", file, f);
        svc->on_close = hostfile_close;
        ipc_return_object(resp, svc);
        break;
    }
    case 9: {  // OpenDirectory(mode)
        DIR *d = opendir(p);
        if (!d) { resp->result = errno_result(); break; }
        HostDir *hd = calloc(1, sizeof *hd);
        hd->d = d;
        hd->mode = (int)IN(uint32_t, 0);
        snprintf(hd->path, sizeof hd->path, "%s", p);
        hostobj_track(&hd->o, hostdir_close_host);
        Service *svc = service_new("IDirectory", directory, hd);
        svc->on_close = hostdir_close;
        ipc_return_object(resp, svc);
        break;
    }
    case 10: break;  // Commit
    case 11: case 12: OUT(int64_t, 0) = 0x40000000; resp_size(resp, 8); break;
    case 13: rm_rf(p, true); break;
    case 14: memset(resp->data, 0, 0x20); resp_size(resp, 0x20); break;
    default: LOG("[fs] IFileSystem cmd %u (ok)\n", req->cmd);
    }
    hostobj_put(&fs->o, hostfs_free);
}

static Service *open_host_fs(const char *sub) {
    HostFs *fs = calloc(1, sizeof *fs);
    if (getenv("CTOAD_SAVE_DIR")) g_save_dir = getenv("CTOAD_SAVE_DIR");  // test runs use a scratch copy
    snprintf(fs->root, sizeof fs->root, "%s/%s", g_save_dir, sub);
    char cmd[1200];
    snprintf(cmd, sizeof cmd, "%s", fs->root);
    for (char *q = cmd + 1; *q; q++)
        if (*q == '/') { *q = 0; mkdir(cmd, 0755); *q = '/'; }
    mkdir(cmd, 0755);
    LOG("[fs] mounted host directory %s\n", fs->root);
    Service *svc = service_new("IFileSystem", filesystem, fs);
    svc->on_close = hostfs_close;
    return svc;
}

// ------------------------------------------------------------------ fsp-srv
SERVICE("fsp-srv", fsp_srv) {
    (void)s;
    switch (req->cmd) {
    case 1: break;  // SetCurrentProcess
    case 18: ipc_return_object(resp, open_host_fs("sdcard")); break;
    case 22: break;  // CreateSaveDataFileSystem
    case 51: case 53: {  // OpenSaveDataFileSystem(space, attribute)
        uint8_t type = IN(uint8_t, 0x8 + 0x18);  // attribute.type
        char sub[64];
        snprintf(sub, sizeof sub, "save_%u", type);
        ipc_return_object(resp, open_host_fs(sub));
        break;
    }
    case 200: ipc_return_object(resp, open_romfs_storage()); break;  // OpenDataStorageByCurrentProcess
    case 202: {  // OpenDataStorageByDataId (add-on content; system data archives)
        Service *dlc = open_dlc_storage(IN(uint64_t, 8));
        if (dlc) { ipc_return_object(resp, dlc); break; }
        LOG("[fs] OpenDataStorageByDataId %llx (not available)\n", IN(uint64_t, 8));
        resp->result = MAKE_RESULT(2, 1001);
        break;
    }
    case 1005: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // GetGlobalAccessLogMode
    case 1003: case 1004: case 1006: break;
    case 1011: memset(resp->data, 0, 0x10); resp_size(resp, 0x10); break;
    default: LOG("[fs] fsp-srv cmd %u (ok)\n", req->cmd);
    }
}
