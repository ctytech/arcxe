/* SPDX-License-Identifier: MIT */
/*
 * The store of translated shaders on disk: its directory, its keys and its files. What an entry is and when it is
 * believed is axm_store.h (plain C, with the reasons); AXMLibrary.m asks the store before it translates a function
 * and tells it what the translator gave.
 */
#import "AXMDriver.h"
#import "axm_translate.h"
#import "axm_store.h"

#import <CommonCrypto/CommonDigest.h>

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <time.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

extern char **environ;

/* The UUID the linker gave the image an address lies in: which build of the driver, which of the translator. */
static bool image_uuid(const void *address, uint8_t uuid[16])
{
    Dl_info info;

    if (!address || !dladdr(address, &info) || !info.dli_fbase)
        return false;
    const struct mach_header_64 *mh = info.dli_fbase;
    if (mh->magic != MH_MAGIC_64)
        return false;
    const struct load_command *lc = (const void *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        if (lc->cmd == LC_UUID) {
            memcpy(uuid, ((const struct uuid_command *)lc)->uuid, 16);
            return true;
        }
        lc = (const void *)((const uint8_t *)lc + lc->cmdsize);
    }
    return false;
}

static struct {
    bool on;
    char dir[PATH_MAX];             /* the directory of this pair of builds */
    uint8_t builds[32];             /* a SHA-256 over the store's version and the two builds' UUIDs */
    char env[4096];                 /* the translator's switches in the environment, as they stand ("NAME=value\n", sorted) */
    size_t env_len;
    char mesa_dir[PATH_MAX];        /* where Mesa keeps what it compiled; empty: nowhere */
} store;

/* a directory that may hold the store, made if it is not there; false if it may not */
static bool sandbox_refuses_create_in(const char *dir);
static bool in_sandbox(void);

static bool own_dir(const char *path)
{
    struct stat st;

    /* (made only where it is not there yet, and not tried where a sandbox would refuse it: see below) */
    if (lstat(path, &st)) {
        char parent[PATH_MAX];
        const char *slash = strrchr(path, '/');

        if (errno != ENOENT || !slash || slash == path || (size_t)(slash - path) >= sizeof(parent))
            return false;
        memcpy(parent, path, (size_t)(slash - path));
        parent[slash - path] = 0;
        if (sandbox_refuses_create_in(parent) || (mkdir(path, 0700) && errno != EEXIST) || lstat(path, &st))
            return false;
    }
    return axm_store_dir_ok(S_ISDIR(st.st_mode), st.st_uid, st.st_mode & 07777, geteuid());
}

/*
 * Does the process's sandbox, if it has one, refuse to make files and folders in this folder? Asked without a
 * report: an open or a mkdir that is refused is a line in the system log, at every start of every sandboxed
 * program (WebKit's GPU process, a video decoder), for a probe whose answer is no. sandbox_check and
 * SANDBOX_CHECK_NO_REPORT are libsystem_sandbox's (WebKit asks them the same way); without them the attempt alone
 * answers, as before. The sandbox answers for a path that is there: of a path that is not there yet it says
 * "refused" whatever its rules (macOS 26.7: a folder that mkdir then made, in WebKit's GPU process), so it is asked
 * of the folder something would be made in. A rule that lets a folder be written lets what is under it be (the
 * profiles name subpaths); a profile that lets single names be made in a folder it refuses has no store here.
 */
typedef int (*sandbox_check_fn)(pid_t pid, const char *operation, int type, ...);
static struct {
    sandbox_check_fn check;
    const int *no_report;
    bool in;
} sandbox;

static void sandbox_once(void)
{
    static dispatch_once_t once;

    dispatch_once(&once, ^{
        sandbox.check = (sandbox_check_fn)dlsym(RTLD_DEFAULT, "sandbox_check");
        sandbox.no_report = (const int *)dlsym(RTLD_DEFAULT, "SANDBOX_CHECK_NO_REPORT");
        /* (no operation: is the process in a sandbox at all) */
        sandbox.in = sandbox.check && sandbox.check(getpid(), NULL, 0) == 1;
    });
}

static bool sandbox_refuses_create_in(const char *dir)
{
    sandbox_once();
    /* (1: SANDBOX_FILTER_PATH; the answer is 1 for a refusal, 0 for none and for a process without a sandbox) */
    return sandbox.check && sandbox.no_report && sandbox.check(getpid(), "file-write-create", 1 | *sandbox.no_report, dir) == 1;
}

/*
 * Is this process in a sandbox? Then the store deletes nothing, sets no times and keeps no cache of Mesa's: a
 * sandbox may refuse the system calls for that whatever the paths. WebKit's GPU process may not call unlink,
 * rmdir, utimes, write or pwrite at all (its profile lists the calls it may make), and every refused call is a
 * line in the system log. What the store writes it writes through a mapping (axm_store_put), which needs none of
 * them. In a sandboxed process a bad entry stays until a good one is put in its place, and the stores of old
 * builds stay until an unsandboxed process of the same user sweeps the folder (one that uses the same folder).
 */
static bool in_sandbox(void)
{
    sandbox_once();
    return sandbox.in;
}

/* Can a file be made in this folder? (Its mode says yes to its owner; a sandbox may say no all the same: then it is
 * asked, not tried, since a file made to find out could not be taken away again there.) */
static bool can_write_in(const char *dir)
{
    char probe[PATH_MAX];
    int fd;

    if (in_sandbox())
        return !sandbox_refuses_create_in(dir);
    if (snprintf(probe, sizeof(probe), "%s/.probe-%d", dir, (int)getpid()) >= (int)sizeof(probe))
        return false;
    if ((fd = open(probe, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600)) < 0)
        return false;
    close(fd);
    unlink(probe);
    return true;
}

/* Takes away what is under a folder of an old build and the folder itself: regular files and directories of this
 * user's own, a few levels deep, and nothing else (a link is not followed and stops the removal of what holds it). */
static bool remove_tree(const char *path, int depth)
{
    DIR *d = opendir(path);
    struct dirent *e;
    bool all = true;

    if (!d)
        return false;
    while ((e = readdir(d))) {
        char sub[PATH_MAX];
        struct stat st;

        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        if (snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name) >= (int)sizeof(sub) || lstat(sub, &st) || st.st_uid != geteuid()) {
            all = false;
        } else if (S_ISREG(st.st_mode)) {
            if (unlink(sub))
                all = false;
        } else if (S_ISDIR(st.st_mode) && depth > 0) {
            if (!remove_tree(sub, depth - 1))
                all = false;
        } else {
            all = false;
        }
    }
    closedir(d);
    return all && !rmdir(path);
}

/* The stores of other builds beside this one's: one that nothing has used for two weeks is taken away. A folder of
 * translations only if everything in it is an entry of this user's; a folder of Mesa's (tree) as remove_tree says. */
static void sweep(const char *parent, const char *keep, bool tree)
{
    DIR *d = opendir(parent);
    struct dirent *e;
    const time_t old = time(NULL) - 14 * 86400;

    if (!d)
        return;
    while ((e = readdir(d))) {
        char path[PATH_MAX], file[PATH_MAX];
        struct stat st;
        bool only_entries = true;

        if (!axm_store_build_name_ok(e->d_name) || !strcmp(e->d_name, keep))
            continue;
        snprintf(path, sizeof(path), "%s/%s", parent, e->d_name);
        if (lstat(path, &st) || !axm_store_dir_ok(S_ISDIR(st.st_mode), st.st_uid, st.st_mode & 07777, geteuid()) || st.st_mtime > old)
            continue;
        if (tree) {
            remove_tree(path, 4);
            continue;
        }
        DIR *sub = opendir(path);
        struct dirent *f;
        if (!sub)
            continue;
        while ((f = readdir(sub))) {
            if (!strcmp(f->d_name, ".") || !strcmp(f->d_name, ".."))
                continue;
            snprintf(file, sizeof(file), "%s/%s", path, f->d_name);
            if (!axm_store_name_ok(f->d_name) || lstat(file, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || unlink(file))
                only_entries = false;
        }
        closedir(sub);
        if (only_entries)
            rmdir(path);
    }
    closedir(d);
}

static void place_of(const char *path, struct axm_store_place *p)
{
    struct stat st;

    memset(p, 0, sizeof(*p));
    if (!path || !path[0] || lstat(path, &st))
        return;
    p->exists = 1;
    p->is_dir = S_ISDIR(st.st_mode);
    p->owner = st.st_uid;
    p->mode = st.st_mode & 07777;
}

/*
 * The folder everything of the store is under, made if it is not there: what ARCXE_METAL_SHADER_STORE names, or
 * ArcXe in the user's cache folder, or, for a user without one, ArcXe in the cache folder the system gives every
 * user (axm_store.h: axm_store_pick). *named: it is the one the environment names. False: no store.
 */
static bool store_root(char *root, size_t cap, bool *named)
{
    const char *where = getenv("ARCXE_METAL_SHADER_STORE");
    struct axm_store_place places[AXM_STORE_PLACES];
    char system[PATH_MAX] = "";
    const char *paths[AXM_STORE_PLACES];

    *named = false;
    if (geteuid() == 0 || (where && where[0] == '0' && !where[1]) || cap < 128)
        return false;
    if (where && where[0]) {
        if (where[0] != '/' || strlen(where) > cap - 96)
            return false;
        snprintf(root, cap, "%s", where);
        *named = true;
        return own_dir(root);
    }
    NSString *caches = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES).firstObject;
    paths[AXM_STORE_PLACE_HOME] = caches.length ? caches.fileSystemRepresentation : NULL;
    /* (confstr's answer ends in a slash; it is the folder itself) */
    size_t n = confstr(_CS_DARWIN_USER_CACHE_DIR, system, sizeof(system));
    if (!n || n > sizeof(system))
        system[0] = 0;
    while (system[0] && system[1] && system[strlen(system) - 1] == '/')
        system[strlen(system) - 1] = 0;
    paths[AXM_STORE_PLACE_SYSTEM] = system;
    for (int i = 0; i < AXM_STORE_PLACES; i++)
        place_of(paths[i], &places[i]);
    const int pick = axm_store_pick(places, geteuid());
    if (pick < 0)
        return false;
    /*
     * The place that was picked, if this process can write there; else the system's own cache folder for the
     * user, if that is the user's and can be written. A process in a sandbox has a home folder it may look at and
     * not write to: a browser's GPU process is refused ~/Library/Caches and, in some configurations, allowed its
     * folder under /var/folders. Where it is allowed neither there is no store, and every start of that program
     * translates its shaders anew.
     */
    for (int place = pick; place < AXM_STORE_PLACES; place++) {
        if (place != pick && !(places[place].exists &&
                               axm_store_dir_ok(places[place].is_dir, places[place].owner, places[place].mode, geteuid())))
            continue;
        if (!paths[place] || !paths[place][0] || strlen(paths[place]) > cap - 96)
            continue;
        snprintf(root, cap, "%s/ArcXe", paths[place]);
        if (own_dir(root) && can_write_in(root))
            return true;
    }
    return false;
}

static int by_name(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void store_once(void)
{
    uint8_t driver[16], translator[16];
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    char base[PATH_MAX], name[17];
    CC_SHA256_CTX ctx;
    const uint32_t version = AXM_STORE_VERSION;
    bool named;

    /* no store for root, none when it is switched off, none without both builds' names */
    if (!image_uuid((const void *)&store_once, driver) || !image_uuid(axm_xlate_image(), translator))
        return;
    CC_SHA256_Init(&ctx);
    CC_SHA256_Update(&ctx, &version, sizeof(version));
    CC_SHA256_Update(&ctx, driver, 16);
    CC_SHA256_Update(&ctx, translator, 16);
    CC_SHA256_Final(digest, &ctx);
    memcpy(store.builds, digest, 32);
    axm_store_build_name(digest, name);
    if (!store_root(base, sizeof(base), &named))
        return;
    if (!named) {
        strlcat(base, "/shaders", sizeof(base));
        if (!own_dir(base))
            return;
    }
    snprintf(store.dir, sizeof(store.dir), "%s/%s", base, name);
    if (!own_dir(store.dir))
        return;
    /* (in use today: a folder that is only read would otherwise look two weeks old to the sweep of another build) */
    if (!in_sandbox()) {
        utimes(store.dir, NULL);
        sweep(base, name, false);
    }
    /* the translator reads switches from the environment (this driver sets three of them itself): they are part
     * of what a translation depends on */
    const char *vars[64];
    size_t n = 0;
    for (char **e = environ; *e && n < 64; e++)
        if (!strncmp(*e, "NVMTL_", 6) || !strncmp(*e, "METAL2VULKAN_", 13))
            vars[n++] = *e;
    qsort(vars, n, sizeof(vars[0]), by_name);
    for (size_t i = 0; i < n; i++) {
        const size_t len = strlen(vars[i]);

        if (store.env_len + len + 1 > sizeof(store.env))
            return;                     /* (more switches than this keeps: no store, rather than a key that leaves some out) */
        memcpy(store.env + store.env_len, vars[i], len);
        store.env[store.env_len + len] = '\n';
        store.env_len += len + 1;
    }
    store.on = true;
}

bool axm_store_on(void)
{
    static dispatch_once_t once;
    char err[128];

    if (axm_xlate_ready(err, sizeof(err)))
        return false;
    dispatch_once(&once, ^{ store_once(); });
    return store.on;
}

void axm_store_key(uint8_t key[AXM_STORE_KEY], uint32_t kind, NSData *bitcode, int stage, const struct axm_xlate_options *o, bool wants_json)
{
    CC_SHA256_CTX ctx;
    const uint32_t head[4] = { kind, (uint32_t)stage, wants_json, o ? o->raster_samples : 0 };
    const uint32_t counts[3] = { o && o->threadgroup_lengths ? o->threadgroup_count : 0, o ? o->stage_in_words : 0,
                                 o && o->samplers_json ? (uint32_t)strlen(o->samplers_json) : 0 };
    const uint64_t length = bitcode.length;

    CC_SHA256_Init(&ctx);
    CC_SHA256_Update(&ctx, store.builds, sizeof(store.builds));
    CC_SHA256_Update(&ctx, store.env, (CC_LONG)store.env_len);
    CC_SHA256_Update(&ctx, head, sizeof(head));
    CC_SHA256_Update(&ctx, counts, sizeof(counts));
    if (counts[0])
        CC_SHA256_Update(&ctx, o->threadgroup_lengths, counts[0] * sizeof(uint32_t));
    if (counts[1])
        CC_SHA256_Update(&ctx, o->stage_in, counts[1] * sizeof(uint32_t));
    if (counts[2])
        CC_SHA256_Update(&ctx, o->samplers_json, counts[2]);
    CC_SHA256_Update(&ctx, &length, sizeof(length));
    CC_SHA256_Update(&ctx, bitcode.bytes, (CC_LONG)bitcode.length);
    CC_SHA256_Final(key, &ctx);
}

bool axm_store_get(const uint8_t key[AXM_STORE_KEY], uint32_t kind, NSData **a, NSData **b)
{
    char path[PATH_MAX + 80], name[2 * AXM_STORE_KEY + 5];
    const uint8_t *pa, *pb;
    uint32_t na, nb;
    struct stat st;

    *a = nil;
    if (b)
        *b = nil;
    if (!store.on)
        return false;
    axm_store_name(key, name);
    snprintf(path, sizeof(path), "%s/%s", store.dir, name);
    const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        axm_stat(AXM_STAT_STORE_MISS, 1);
        return false;
    }
    const char *bad = NULL;
    NSMutableData *file = nil;
    if (fstat(fd, &st) || !axm_store_file_ok(S_ISREG(st.st_mode), st.st_uid, st.st_mode & 07777, geteuid()))
        bad = "not a file of this user's own";
    else if (st.st_size < (off_t)sizeof(struct axm_store_head) || st.st_size > (off_t)AXM_STORE_MAX)
        bad = "not the size of an entry";
    else {
        file = [NSMutableData dataWithLength:(NSUInteger)st.st_size];
        if (!file || read(fd, file.mutableBytes, file.length) != (ssize_t)file.length)
            bad = "not read";
        else
            bad = axm_store_check(file.bytes, file.length, key, kind, &pa, &na, &pb, &nb);
    }
    close(fd);
    if (bad) {
        /* what is there is no entry: it goes, and the function is translated as if there had been none */
        axm_log("shader store: %s is %s: %s", name, bad, in_sandbox() ? "left for a good one to replace" : "taken away");
        if (!in_sandbox())
            unlink(path);
        axm_stat(AXM_STAT_STORE_BAD, 1);
        return false;
    }
    *a = [NSData dataWithBytes:pa length:na];
    if (b)
        *b = [NSData dataWithBytes:pb length:nb];
    axm_stat(AXM_STAT_STORE_HIT, 1);
    return true;
}

void axm_store_put(const uint8_t key[AXM_STORE_KEY], uint32_t kind, const void *a, size_t a_bytes, const void *b, size_t b_bytes)
{
    static _Atomic unsigned int serial;
    char path[PATH_MAX + 80], temp[PATH_MAX + 80], name[2 * AXM_STORE_KEY + 5];
    const size_t size = axm_store_size(a_bytes, b_bytes);

    if (!store.on || !size)
        return;
    NSMutableData *file = [NSMutableData dataWithLength:size];
    if (!file || axm_store_pack(file.mutableBytes, size, key, kind, a, a_bytes, b, b_bytes) != size)
        return;
    axm_store_name(key, name);
    snprintf(path, sizeof(path), "%s/%s", store.dir, name);
    snprintf(temp, sizeof(temp), "%s/.%d.%u.tmp", store.dir, getpid(), atomic_fetch_add(&serial, 1));
    /* written beside its place and moved there when it is whole; through a mapping, not write(2), which a sandbox
     * may refuse (WebKit's GPU process: see in_sandbox) */
    const int fd = open(temp, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return;
    bool whole = false;
    if (!ftruncate(fd, (off_t)size)) {
        void *at = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

        if (at != MAP_FAILED) {
            memcpy(at, file.bytes, size);
            whole = !munmap(at, size);
        }
    }
    close(fd);
    if (whole && !rename(temp, path))
        axm_stat(AXM_STAT_STORE_WRITTEN, 1);
    else if (!in_sandbox())
        unlink(temp);
}

/*
 * Mesa's own cache of what it compiled (axm_store.h has the reasons and the rules). Called once, before the Vulkan
 * driver makes its instance: Mesa reads these three variables when it meets the card. Whatever the environment
 * said of them before is replaced: the directory is the one checked here or there is no cache.
 *   ARCXE_METAL_PIPELINE_STORE=0   no cache of Mesa's (the translations are kept as before)
 */
static void mesa_once(const char *driver_path)
{
    const char *off = getenv("ARCXE_METAL_PIPELINE_STORE");
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    char base[PATH_MAX], dir[PATH_MAX], name[17];
    const uint32_t version = AXM_STORE_VERSION;
    uint8_t mesa[16];
    CC_SHA256_CTX ctx;
    bool named;

    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    unsetenv("MESA_SHADER_CACHE_DIR");
    /* (none in a sandbox: Mesa writes its files with write(2) and takes old ones away, see in_sandbox) */
    if ((off && off[0] == '0' && !off[1]) || in_sandbox())
        return;
    /* which Mesa: the library as it is loaded (the device loads the same file again right after this) */
    void *lib = dlopen(driver_path, RTLD_NOW | RTLD_LOCAL);
    if (!lib || !image_uuid(dlsym(lib, "vk_icdGetInstanceProcAddr"), mesa))
        return;
    CC_SHA256_Init(&ctx);
    CC_SHA256_Update(&ctx, &version, sizeof(version));
    CC_SHA256_Update(&ctx, mesa, 16);
    CC_SHA256_Final(digest, &ctx);
    axm_store_build_name(digest, name);
    if (!store_root(base, sizeof(base), &named))
        return;
    strlcat(base, "/pipelines", sizeof(base));
    if (!own_dir(base) || snprintf(dir, sizeof(dir), "%s/%s", base, name) >= (int)sizeof(dir) || !own_dir(dir))
        return;
    utimes(dir, NULL);
    sweep(base, name, true);
    if (setenv("MESA_SHADER_CACHE_DIR", dir, 1))
        return;
    if (!getenv("MESA_SHADER_CACHE_MAX_SIZE"))
        setenv("MESA_SHADER_CACHE_MAX_SIZE", "512M", 1);
    setenv("MESA_SHADER_CACHE_DISABLE", "false", 1);
    snprintf(store.mesa_dir, sizeof(store.mesa_dir), "%s", dir);
}

void axm_store_mesa(const char *driver_path)
{
    static dispatch_once_t once;

    dispatch_once(&once, ^{ mesa_once(driver_path); });
}

const char *axm_store_mesa_dir(void)
{
    return store.mesa_dir[0] ? store.mesa_dir : NULL;
}
