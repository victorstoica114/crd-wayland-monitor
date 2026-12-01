#ifndef CRD_CAPTURE_REGISTRY_H
#define CRD_CAPTURE_REGISTRY_H
#include <gio/gio.h>
#include <sys/types.h>

/* Lifecycle of portal ScreenCast sessions whose OpenPipeWireRemote sockets
 * may be replaced by fresh, independent portal connections.
 *
 * A CaptureSession is one (D-Bus connection, session object path) pair. Each
 * OpenPipeWireRemote async request carries its own reference to its session,
 * attached to that request's GAsyncResult, so deferred or out-of-order
 * finishes register the socket with the exact session that requested it.
 * Several socket identities (device, inode) may map to live sessions at once.
 *
 * Closing a session (portal Session.Closed, the host's own Session.Close) or
 * its D-Bus connection removes the session and all its socket identities; a
 * reply that arrives later for that session is not registered. All functions
 * are thread-safe. No internal lock is held while references are released or
 * while any caller performs D-Bus I/O. */
typedef struct CaptureSession CaptureSession;

/* Returns a new reference to the live session for (connection, path),
 * creating it when no live session exists. */
CaptureSession *crd_capture_session_acquire(GDBusConnection *connection, const char *path);
void crd_capture_session_unref(CaptureSession *session);
/* Borrowed; valid while the caller holds a reference. */
GDBusConnection *crd_capture_session_connection(CaptureSession *session);
const char *crd_capture_session_path(CaptureSession *session);

/* Transfers the caller's reference to result's lifetime. */
void crd_capture_attach_result(GAsyncResult *result, CaptureSession *session);
/* Returns the reference attached to result (caller owns it), or NULL. */
CaptureSession *crd_capture_steal_result(GAsyncResult *result);

/* Atomically maps the socket identity to session if the session is still
 * live. Returns FALSE (and registers nothing) for a closed session. */
gboolean crd_capture_register_socket(CaptureSession *session, dev_t device, ino_t inode);
/* Returns a new reference to the live session owning the socket identity,
 * or NULL when the descriptor is not a tracked portal socket. */
CaptureSession *crd_capture_lookup_socket(dev_t device, ino_t inode);

void crd_capture_close_session(GDBusConnection *connection, const char *path);
void crd_capture_close_connection(GDBusConnection *connection);
#endif
