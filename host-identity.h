#ifndef CRD_HOST_IDENTITY_H
#define CRD_HOST_IDENTITY_H
#include <stdatomic.h>
#include <stdbool.h>

/* Shared loader bootstrap and caller identity for the preload library.
 * Internal only: hidden visibility keeps these out of the dynamic symbol
 * table, so they cannot be interposed and are called directly. */
#define CRD_INTERNAL __attribute__((visibility("hidden")))

typedef void *(*CrdLookupFunction)(void *, const char *);

/* The real glibc dlsym, resolved once with dlvsym and cached atomically.
 * Safe from early constructors: no locks, no pthread_once, idempotent. */
CRD_INTERNAL CrdLookupFunction crd_real_dlsym(void);

/* Return the next definition of `name` after this library (RTLD_NEXT),
 * cached in `slot` after the first successful lookup. */
CRD_INTERNAL void *crd_next_symbol(_Atomic(void *) *slot, const char *name);

/* True only in the genuine configured host executable, identified through
 * /proc/self/exe (never argv[0]), and only in the process that loaded the
 * library, not in a post-fork child. */
CRD_INTERNAL bool crd_host_process(void);

/* True when crd_host_process() holds and `caller` (a return address) lies
 * in the host's main image or in a library loaded from the host directory.
 * System libraries (GLib, libpipewire, libc) are never host callers. */
CRD_INTERNAL bool crd_host_caller(const void *caller);

#ifdef SELF_TEST
void crd_test_host_identity(void);
#endif
#endif
