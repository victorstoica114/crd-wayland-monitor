#define _GNU_SOURCE
#include "capture-registry.h"
#include <string.h>

struct CaptureSession {
    gatomicrefcount refs;
    GDBusConnection *connection; /* strong; released with the last reference */
    char *path;
    gboolean closed;             /* guarded by lock */
};

typedef struct {
    dev_t device;
    ino_t inode;
} SocketKey;

/* Guards live, sockets and every session's closed flag. Never held while a
 * reference is dropped (which may finalize a connection) or during D-Bus I/O. */
static GMutex lock;
static GPtrArray *live;     /* CaptureSession *, one reference each */
static GHashTable *sockets; /* SocketKey * (owned) -> CaptureSession * (one reference) */

static guint key_hash(gconstpointer data) {
    const SocketKey *key = data;
    guint64 value = (guint64)key->inode * 1000003u ^ (guint64)key->device;
    return (guint)(value ^ (value >> 32));
}

static gboolean key_equal(gconstpointer a, gconstpointer b) {
    const SocketKey *x = a, *y = b;
    return x->device == y->device && x->inode == y->inode;
}

static CaptureSession *session_ref(CaptureSession *session) {
    g_atomic_ref_count_inc(&session->refs);
    return session;
}

void crd_capture_session_unref(CaptureSession *session) {
    if (!session || !g_atomic_ref_count_dec(&session->refs)) return;
    g_object_unref(session->connection);
    g_free(session->path);
    g_free(session);
}

static void unref_notify(gpointer session) { crd_capture_session_unref(session); }

GDBusConnection *crd_capture_session_connection(CaptureSession *session) { return session->connection; }
const char *crd_capture_session_path(CaptureSession *session) { return session->path; }

/* References removed under the lock are collected here and released after
 * unlocking, so no finalizer ever runs with the lock held. */
static GPtrArray *lock_registry(void) {
    g_mutex_lock(&lock);
    if (!live) live = g_ptr_array_new();
    if (!sockets) sockets = g_hash_table_new_full(key_hash, key_equal, g_free, NULL);
    return g_ptr_array_new();
}

static void unlock_registry(GPtrArray *garbage) {
    g_mutex_unlock(&lock);
    for (guint i = 0; i < garbage->len; i++) crd_capture_session_unref(g_ptr_array_index(garbage, i));
    g_ptr_array_unref(garbage);
}

static void close_locked(CaptureSession *session, GPtrArray *garbage) {
    session->closed = TRUE;
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, sockets);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        if (value != session) continue;
        g_ptr_array_add(garbage, value);
        g_hash_table_iter_remove(&iter);
    }
    if (g_ptr_array_remove_fast(live, session)) g_ptr_array_add(garbage, session);
}

/* The connection's "closed" signal is dispatched in the main context the
 * connection was created in, which may not be iterated. Closed connections are
 * therefore also detected on every registry access. */
static void prune_locked(GPtrArray *garbage) {
    for (guint i = live->len; i-- > 0;) {
        CaptureSession *session = g_ptr_array_index(live, i);
        if (g_dbus_connection_is_closed(session->connection)) close_locked(session, garbage);
    }
}

CaptureSession *crd_capture_session_acquire(GDBusConnection *connection, const char *path) {
    GPtrArray *garbage = lock_registry();
    prune_locked(garbage);
    CaptureSession *result = NULL;
    for (guint i = 0; i < live->len && !result; i++) {
        CaptureSession *session = g_ptr_array_index(live, i);
        if (session->connection == connection && !strcmp(session->path, path)) result = session_ref(session);
    }
    if (!result) {
        result = g_new0(CaptureSession, 1);
        g_atomic_ref_count_init(&result->refs);
        result->connection = g_object_ref(connection);
        result->path = g_strdup(path);
        g_ptr_array_add(live, session_ref(result));
    }
    unlock_registry(garbage);
    return result;
}

void crd_capture_attach_result(GAsyncResult *result, CaptureSession *session) {
    if (G_IS_OBJECT(result))
        g_object_set_qdata_full(G_OBJECT(result), g_quark_from_static_string("crd-monitor-capture-session"),
                                session, unref_notify);
    else
        crd_capture_session_unref(session);
}

CaptureSession *crd_capture_steal_result(GAsyncResult *result) {
    if (!result || !G_IS_OBJECT(result)) return NULL;
    return g_object_steal_qdata(G_OBJECT(result), g_quark_from_static_string("crd-monitor-capture-session"));
}

gboolean crd_capture_register_socket(CaptureSession *session, dev_t device, ino_t inode) {
    GPtrArray *garbage = lock_registry();
    prune_locked(garbage);
    gboolean registered = !session->closed;
    if (registered) {
        SocketKey probe = {device, inode};
        gpointer old_key, old_value;
        /* A reused identity belongs to the newest reply. */
        if (g_hash_table_steal_extended(sockets, &probe, &old_key, &old_value)) {
            g_free(old_key);
            g_ptr_array_add(garbage, old_value);
        }
        g_hash_table_insert(sockets, g_memdup2(&probe, sizeof(probe)), session_ref(session));
    }
    unlock_registry(garbage);
    return registered;
}

CaptureSession *crd_capture_lookup_socket(dev_t device, ino_t inode) {
    GPtrArray *garbage = lock_registry();
    prune_locked(garbage);
    SocketKey probe = {device, inode};
    CaptureSession *session = g_hash_table_lookup(sockets, &probe);
    if (session) session_ref(session);
    unlock_registry(garbage);
    return session;
}

void crd_capture_close_session(GDBusConnection *connection, const char *path) {
    GPtrArray *garbage = lock_registry();
    for (guint i = live->len; i-- > 0;) {
        CaptureSession *session = g_ptr_array_index(live, i);
        if (session->connection == connection && !strcmp(session->path, path)) close_locked(session, garbage);
    }
    prune_locked(garbage);
    unlock_registry(garbage);
}

void crd_capture_close_connection(GDBusConnection *connection) {
    GPtrArray *garbage = lock_registry();
    for (guint i = live->len; i-- > 0;) {
        CaptureSession *session = g_ptr_array_index(live, i);
        if (session->connection == connection) close_locked(session, garbage);
    }
    prune_locked(garbage);
    unlock_registry(garbage);
}
