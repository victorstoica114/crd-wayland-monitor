#define _GNU_SOURCE
#include "host-identity.h"
#include <dlfcn.h>
#include <link.h>
#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* The installed host. Tests may override the directory at compile time only;
 * there is deliberately no environment or runtime override. The value must be
 * an absolute directory path ending in '/'. */
#ifndef CRD_HOST_PREFIX
#define CRD_HOST_PREFIX "/opt/google/chrome-remote-desktop/"
#endif
#define CRD_HOST_EXECUTABLE CRD_HOST_PREFIX "chrome-remote-desktop-host"
#define CRD_MAX_MAIN_SEGMENTS 16

static _Atomic(CrdLookupFunction) real_dlsym;

CrdLookupFunction crd_real_dlsym(void) {
    CrdLookupFunction real = atomic_load_explicit(&real_dlsym, memory_order_acquire);
    if (__builtin_expect(real != NULL, 1)) return real;
    /* dlvsym is not interposed. Concurrent or recursive first calls simply
     * resolve the same value again; there is no lock to deadlock on. */
    real = (CrdLookupFunction)dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.2.5");
    if (real) atomic_store_explicit(&real_dlsym, real, memory_order_release);
    return real;
}

void *crd_next_symbol(_Atomic(void *) *slot, const char *name) {
    void *function = atomic_load_explicit(slot, memory_order_acquire);
    if (__builtin_expect(function != NULL, 1)) return function;
    CrdLookupFunction real = crd_real_dlsym();
    /* Called from this library, so RTLD_NEXT means "after the preload". */
    function = real ? real(RTLD_NEXT, name) : NULL;
    if (function) atomic_store_explicit(slot, function, memory_order_release);
    return function;
}

enum { IDENTITY_UNSET, IDENTITY_BUSY, IDENTITY_READY };
static atomic_int identity_state;
/* Written once while BUSY, then published by the release store of READY. */
static struct {
    bool host;
    pid_t owner;
    unsigned segments;
    struct { uintptr_t start, end; } main[CRD_MAX_MAIN_SEGMENTS];
    char directory[PATH_MAX]; /* resolved host directory, ending in '/' */
} identity;

static bool has_prefix(const char *path, const char *prefix) {
    size_t length = strlen(prefix);
    return length && !strncmp(path, prefix, length);
}

/* Reject "." and ".." components so a path cannot merely start with the
 * host directory while naming a file elsewhere. */
static bool has_dot_segment(const char *path) {
    for (const char *p = path; (p = strchr(p, '/')); p++) {
        const char *s = p + 1;
        if (s[0] == '.' && (!s[1] || s[1] == '/' || (s[1] == '.' && (!s[2] || s[2] == '/'))))
            return true;
    }
    return false;
}

static bool library_path_allowed(const char *path) {
    if (!path || path[0] != '/' || has_dot_segment(path)) return false;
    return has_prefix(path, CRD_HOST_PREFIX) || has_prefix(path, identity.directory);
}

/* /proc/self/exe names the image the kernel actually executed; argv[0] is
 * chosen freely by whoever calls execve. An inode match also accepts the
 * configured host reached through a symlinked parent directory. */
static bool host_executable(const char *exe) {
    static const char expected[] = CRD_HOST_EXECUTABLE;
    static const char deleted[] = " (deleted)";
    const size_t length = sizeof(expected) - 1;
    if (expected[0] != '/') return false;
    if (!strncmp(exe, expected, length) && (!exe[length] || !strcmp(exe + length, deleted)))
        return true;
    struct stat running, configured;
    return !stat("/proc/self/exe", &running) && !stat(expected, &configured) &&
        running.st_dev == configured.st_dev && running.st_ino == configured.st_ino;
}

/* The main image is the object whose program headers the kernel passed in
 * AT_PHDR. dlpi_addr is its load bias: the PIE base, or 0 for a non-PIE
 * executable whose p_vaddr values are already absolute. */
static int record_main_image(struct dl_phdr_info *info, size_t size, void *phdr) {
    (void)size;
    if ((uintptr_t)info->dlpi_phdr != (uintptr_t)phdr) return 0;
    for (ElfW(Half) i = 0; i < info->dlpi_phnum && identity.segments < CRD_MAX_MAIN_SEGMENTS; i++) {
        const ElfW(Phdr) *segment = &info->dlpi_phdr[i];
        if (segment->p_type != PT_LOAD || !segment->p_memsz) continue;
        uintptr_t start = (uintptr_t)info->dlpi_addr + (uintptr_t)segment->p_vaddr;
        identity.main[identity.segments].start = start;
        identity.main[identity.segments].end = start + (uintptr_t)segment->p_memsz;
        identity.segments++;
    }
    return 1;
}

static void compute_identity(void) {
    identity.owner = getpid();
    char exe[PATH_MAX];
    ssize_t length = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (length <= 0 || (size_t)length >= sizeof(exe) - 1) return;
    exe[length] = 0;
    if (exe[0] != '/' || !host_executable(exe)) return;
    const char *slash = strrchr(exe, '/');
    size_t directory = (size_t)(slash - exe) + 1;
    memcpy(identity.directory, exe, directory);
    identity.directory[directory] = 0;
    unsigned long phdr = getauxval(AT_PHDR);
    if (phdr) dl_iterate_phdr(record_main_image, (void *)phdr);
    identity.host = true;
}

/* Lock-free one-time initialization. A call that finds initialization in
 * progress (another thread, or re-entry from the work itself) is treated as
 * "not the host": adapters stay off rather than waiting. */
static bool identity_ready(void) {
    int state = atomic_load_explicit(&identity_state, memory_order_acquire);
    if (__builtin_expect(state == IDENTITY_READY, 1)) return true;
    if (state != IDENTITY_UNSET) return false;
    int expected = IDENTITY_UNSET;
    if (!atomic_compare_exchange_strong_explicit(&identity_state, &expected, IDENTITY_BUSY,
            memory_order_acq_rel, memory_order_acquire))
        return expected == IDENTITY_READY;
    compute_identity();
    atomic_store_explicit(&identity_state, IDENTITY_READY, memory_order_release);
    return true;
}

bool crd_host_process(void) {
    /* After fork() the child inherits portal state that is not its own. */
    return identity_ready() && identity.host && getpid() == identity.owner;
}

bool crd_host_caller(const void *caller) {
    if (!crd_host_process()) return false;
    uintptr_t address = (uintptr_t)caller;
    for (unsigned i = 0; i < identity.segments; i++)
        if (address >= identity.main[i].start && address < identity.main[i].end) return true;
    /* Never use dli_fname: for the main image glibc reports argv[0]. A shared
     * object's link-map name is the path the loader actually opened. */
    Dl_info info;
    struct link_map *map = NULL;
    if (!dladdr1(caller, &info, (void **)&map, RTLD_DL_LINKMAP) || !map) return false;
    return library_path_allowed(map->l_name);
}

__attribute__((constructor)) static void crd_loader_bootstrap(void) {
    (void)crd_real_dlsym();
    (void)identity_ready();
}

#ifdef SELF_TEST
#include <assert.h>
#include <stdio.h>
void crd_test_host_identity(void) {
    assert(crd_real_dlsym() != NULL);
    static _Atomic(void *) slot;
    void *first = crd_next_symbol(&slot, "getpid");
    assert(first && crd_next_symbol(&slot, "getpid") == first);
    /* The self-test binary is not the configured host. */
    assert(!crd_host_process());
    assert(!crd_host_caller((const void *)crd_test_host_identity));
    assert(!crd_host_caller(__builtin_return_address(0)));
    assert(library_path_allowed(CRD_HOST_PREFIX "libremoting_core.so"));
    assert(!library_path_allowed(CRD_HOST_PREFIX "../../../tmp/libspoof.so"));
    assert(!library_path_allowed(CRD_HOST_PREFIX "./libspoof.so"));
    assert(!library_path_allowed(CRD_HOST_PREFIX ".."));
    assert(library_path_allowed(CRD_HOST_PREFIX "lib/.hidden.so"));
    assert(!library_path_allowed("libremoting_core.so"));
    assert(!library_path_allowed("/usr/lib/libpipewire-0.3.so.0"));
    assert(!library_path_allowed(""));
    assert(!library_path_allowed(NULL));
    /* Not the host: the empty resolved directory matches nothing. */
    assert(!identity.directory[0] && !library_path_allowed("/tmp/x.so"));
    printf("PASS: cached loader bootstrap, non-host executable and caller rejection, host library paths\n");
}
#endif
