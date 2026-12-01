#define _GNU_SOURCE
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <errno.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string.h>
#include "capture-registry.h"
#include "physical-resolution.h"
#include "host-identity.h"

/* LD_PRELOAD is inherited by child processes, so this library can be loaded
 * into processes other than the host. Its portal and capture adaptations are
 * active only in the genuine configured host executable (see
 * host-identity.c, which owns the compile-time CRD_HOST_PREFIX) and not in its
 * post-fork children; elsewhere every wrapper forwards unchanged.
 * Authentication, transport, and input injection remain implemented by the
 * Google binary. */
#define PORTAL_NAME "org.freedesktop.portal.Desktop"
#define PORTAL_PATH "/org/freedesktop/portal/desktop"
#define SCREENCAST_INTERFACE "org.freedesktop.portal.ScreenCast"
#define SESSION_INTERFACE "org.freedesktop.portal.Session"
/* Bound for opening one fresh remote; a stalled portal must not stall capture
 * setup for long. */
#define CAPTURE_TIMEOUT_MS 1500
#define NOT_CAPTURE_SOCKET (-2)

static GMutex lock;
static char *start_path;
static _Thread_local gboolean opening_capture_socket;
static const char *token_path(void) { return g_getenv("CRD_MONITOR_TOKEN_FILE"); }

typedef int (*FcntlFunction)(int, int, ...);

/* A dup() of a PipeWire protocol socket is not an independent connection.
 * WebRTC opens one protocol context per monitor and again on reconnect. Give
 * each of those contexts a new portal-authorized socket from the same portal
 * session and D-Bus connection that delivered the original socket, preserving
 * the selected physical monitors and the original access controls.
 *
 * Returns NOT_CAPTURE_SOCKET for descriptors that are not tracked portal
 * sockets. For a tracked socket it never falls back to duplicating the shared
 * original: on failure it returns -1 with errno ETIMEDOUT or EIO (or the errno
 * of the final descriptor copy). */
static int new_capture_socket(FcntlFunction real, int original, int minimum) {
    struct stat st;
    if (fstat(original, &st) || !S_ISSOCK(st.st_mode)) return NOT_CAPTURE_SOCKET;
    CaptureSession *session = crd_capture_lookup_socket(st.st_dev, st.st_ino);
    if (!session) return NOT_CAPTURE_SOCKET;
    opening_capture_socket = TRUE;
    GError *error = NULL;
    GUnixFDList *fds = NULL;
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    /* No lock is held here; the session reference keeps its data alive. */
    GVariant *reply = g_dbus_connection_call_with_unix_fd_list_sync(crd_capture_session_connection(session),
        PORTAL_NAME, PORTAL_PATH, SCREENCAST_INTERFACE, "OpenPipeWireRemote",
        g_variant_new("(oa{sv})", crd_capture_session_path(session), &options), G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE, CAPTURE_TIMEOUT_MS, NULL, &fds, NULL, &error);
    int result = -1, failure = EIO;
    if (reply) {
        gint handle = -1, count = 0;
        g_variant_get(reply, "(h)", &handle);
        const gint *descriptors = fds ? g_unix_fd_list_peek_fds(fds, &count) : NULL;
        struct stat fresh;
        if (handle >= 0 && handle < count && !fstat(descriptors[handle], &fresh) && S_ISSOCK(fresh.st_mode)) {
            /* Our own close-on-exec copy at or above the caller's minimum; the
             * list keeps and later closes its own descriptor. */
            result = real(descriptors[handle], F_DUPFD_CLOEXEC, minimum);
            if (result < 0) failure = errno;
        }
    } else if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT)) {
        failure = ETIMEDOUT;
    }
    opening_capture_socket = FALSE;
    if (result >= 0) {
        g_message("crd-monitor: opened a fresh portal PipeWire connection for video capture");
    } else {
        g_warning("crd-monitor: could not open an independent portal PipeWire connection; "
                  "this capture stream fails instead of sharing the original socket");
        if (error) g_debug("crd-monitor: portal request detail: %s", error->message);
    }
    g_clear_error(&error);
    if (reply) g_variant_unref(reply);
    g_clear_object(&fds);
    crd_capture_session_unref(session);
    if (result < 0) errno = failure;
    return result;
}

/* Next definitions after this library, resolved once rather than through the
 * loader on every call. */
static _Atomic(void *) next_fcntl, next_fcntl64;
static _Atomic(void *) next_call, next_call_with_fds, next_call_with_fds_finish;

static int forward_fcntl(void *caller, _Atomic(void *) *slot, const char *symbol,
                         int fd, int command, va_list args) {
    FcntlFunction real = (FcntlFunction)crd_next_symbol(slot, symbol);
    if (!real) { errno = ENOSYS; return -1; }
    switch (command) {
    case F_GETFD: case F_GETFL: case F_GETOWN:
    case F_GETSIG: case F_GETLEASE: case F_GETPIPE_SZ: case F_GET_SEALS:
        return real(fd, command);
    case F_GETLK: case F_SETLK: case F_SETLKW:
    case F_OFD_GETLK: case F_OFD_SETLK: case F_OFD_SETLKW:
    case F_GETOWN_EX: case F_SETOWN_EX:
    case F_GET_RW_HINT: case F_SET_RW_HINT:
    case F_GET_FILE_RW_HINT: case F_SET_FILE_RW_HINT:
        return real(fd, command, va_arg(args, void *));
    case F_DUPFD: case F_SETFD: case F_SETFL: case F_SETOWN:
    case F_SETSIG: case F_SETLEASE: case F_NOTIFY: case F_SETPIPE_SZ: case F_ADD_SEALS:
        return real(fd, command, va_arg(args, int));
    case F_DUPFD_CLOEXEC: {
        int argument = va_arg(args, int);
        /* GLib's own fd-list copies and libpipewire internals retain normal
         * dup semantics. Only callers in the genuine host's own image or
         * libraries are adapted, and never in a post-fork child. The helper
         * makes its own CLOEXEC copy at or above the caller's minimum. */
        if (argument >= 0 && !opening_capture_socket && crd_host_caller(caller)) {
            int fresh = new_capture_socket(real, fd, argument);
            if (fresh != NOT_CAPTURE_SOCKET) return fresh;
        }
        return real(fd, command, argument);
    }
    default:
        /* Unknown commands may take a pointer or a full machine word. Like
         * glibc's own Linux fcntl64, forward the whole word unchanged. */
        return real(fd, command, va_arg(args, void *));
    }
}

int fcntl(int fd, int command, ...) {
    va_list args; va_start(args, command);
    int result = forward_fcntl(__builtin_return_address(0), &next_fcntl, "fcntl", fd, command, args);
    va_end(args); return result;
}
int fcntl64(int fd, int command, ...) {
    va_list args; va_start(args, command);
    int result = forward_fcntl(__builtin_return_address(0), &next_fcntl64, "fcntl64", fd, command, args);
    va_end(args); return result;
}

/* Each OpenPipeWireRemote request owns a reference to its own session. When
 * its reply is ready the reference moves onto that request's GAsyncResult, so
 * a finish called later, outside the callback, or in another order still finds
 * exactly the session that made the request. */
typedef struct {
    CaptureSession *session;
    GAsyncReadyCallback callback;
    gpointer data;
} CaptureRequest;
static void capture_ready(GObject *source, GAsyncResult *result, gpointer data) {
    CaptureRequest request = *(CaptureRequest *)data;
    g_free(data);
    crd_capture_attach_result(result, request.session);
    request.callback(source, result, request.data);
}

GVariant *g_dbus_connection_call_with_unix_fd_list_finish(GDBusConnection *connection,
        GUnixFDList **fds, GAsyncResult *result, GError **error) {
    typedef GVariant *(*Function)(GDBusConnection *, GUnixFDList **, GAsyncResult *, GError **);
    Function real = (Function)crd_next_symbol(&next_call_with_fds_finish,
        "g_dbus_connection_call_with_unix_fd_list_finish");
    GVariant *reply = real(connection, fds, result, error);
    /* Ordinary processes and post-fork children only delegate; they do no
     * registry work, even on state inherited from the host. */
    if (!crd_host_process()) return reply;
    CaptureSession *session = crd_capture_steal_result(result);
    if (!session) return reply;
    if (reply && fds && *fds && g_variant_is_of_type(reply, G_VARIANT_TYPE("(h)"))) {
        gint handle = -1, count = 0;
        g_variant_get(reply, "(h)", &handle);
        const gint *descriptors = g_unix_fd_list_peek_fds(*fds, &count);
        struct stat st;
        if (handle >= 0 && handle < count && !fstat(descriptors[handle], &st) && S_ISSOCK(st.st_mode)) {
            if (crd_capture_register_socket(session, st.st_dev, st.st_ino))
                g_message("crd-monitor: registered portal socket for independent video connections");
            else
                g_message("crd-monitor: portal session closed before its PipeWire socket was delivered; not registered");
        }
    }
    crd_capture_session_unref(session);
    return reply;
}

/* Forget a session when the portal reports Session.Closed or when the host
 * closes it itself (the portal sends no Closed signal in that case). The
 * D-Bus connection is part of the match, so other connections' sessions with
 * the same path are unaffected. */
static void observe_session_end(GDBusConnection *connection, GDBusMessage *message, gboolean incoming) {
    const char *path = g_dbus_message_get_path(message);
    if (!connection || !path || g_strcmp0(g_dbus_message_get_interface(message), SESSION_INTERFACE)) return;
    GDBusMessageType type = g_dbus_message_get_message_type(message);
    const char *member = g_dbus_message_get_member(message);
    gboolean closed = incoming && type == G_DBUS_MESSAGE_TYPE_SIGNAL && !g_strcmp0(member, "Closed");
    gboolean closing = !incoming && type == G_DBUS_MESSAGE_TYPE_METHOD_CALL && !g_strcmp0(member, "Close") &&
                       !g_strcmp0(g_dbus_message_get_destination(message), PORTAL_NAME);
    if (closed || closing) crd_capture_close_session(connection, path);
}

static char *read_token(void) {
    const char *path = token_path();
    if (!path) return NULL;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) || st.st_uid != getuid() || (st.st_mode & 077) ||
        !S_ISREG(st.st_mode) || st.st_size < 1 || st.st_size > 4096) {
        close(fd); return NULL;
    }
    char *value = g_malloc(st.st_size + 1);
    ssize_t count = read(fd, value, st.st_size);
    close(fd);
    if (count != st.st_size) { g_free(value); return NULL; }
    value[count] = 0;
    return value;
}

static void save_token(const char *value) {
    const char *path = token_path();
    if (!path || !value || !*value) return;
    GError *error = NULL;
    if (!g_file_set_contents_full(path, value, -1,
            G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE,
            0600, &error)) {
        g_warning("crd-monitor: permission token could not be saved: %s", error->message);
        g_clear_error(&error);
    } else {
        g_message("crd-monitor: persistent portal permission saved");
    }
}

static GDBusMessage *observe_response(GDBusConnection *connection,
        GDBusMessage *message, gboolean incoming, gpointer data) {
    (void)connection; (void)data;
    if (!incoming || g_dbus_message_get_message_type(message) != G_DBUS_MESSAGE_TYPE_SIGNAL ||
        g_strcmp0(g_dbus_message_get_interface(message), "org.freedesktop.portal.Request") ||
        g_strcmp0(g_dbus_message_get_member(message), "Response")) return message;
    g_mutex_lock(&lock);
    gboolean matches = start_path && !g_strcmp0(start_path, g_dbus_message_get_path(message));
    g_mutex_unlock(&lock);
    GVariant *body = g_dbus_message_get_body(message);
    if (!matches || !body || !g_variant_is_of_type(body, G_VARIANT_TYPE("(ua{sv})"))) return message;
    guint code; GVariant *results;
    g_variant_get(body, "(u@a{sv})", &code, &results);
    if (code == 0) {
        const char *token = NULL;
        if (g_variant_lookup(results, "restore_token", "&s", &token)) save_token(token);
        else g_message("crd-monitor: session approved; portal returned no persistent token");
    } else g_message("crd-monitor: portal permission was not granted (response %u)", code);
    g_variant_unref(results);
    return message;
}

static GDBusMessage *observe_messages(GDBusConnection *connection,
        GDBusMessage *message, gboolean incoming, gpointer data) {
    /* A filter inherited across fork() is not the child's own. */
    if (!crd_host_process()) return message;
    observe_session_end(connection, message, incoming);
    return observe_response(connection, message, incoming, data);
}

static void connection_closed(GDBusConnection *connection, gboolean remote, GError *error, gpointer data) {
    (void)remote; (void)error; (void)data;
    if (crd_host_process()) crd_capture_close_connection(connection);
}

/* Installed once per connection. Neither the filter nor the handler holds a
 * reference to anything, so no reference cycle is created. */
static void ensure_observer(GDBusConnection *connection) {
    g_mutex_lock(&lock);
    if (!g_object_get_data(G_OBJECT(connection), "crd-monitor-filter")) {
        guint id = g_dbus_connection_add_filter(connection, observe_messages, NULL, NULL);
        g_object_set_data(G_OBJECT(connection), "crd-monitor-filter", GUINT_TO_POINTER(id));
        g_signal_connect(connection, "closed", G_CALLBACK(connection_closed), NULL);
    }
    g_mutex_unlock(&lock);
}

static GVariant *transform(GDBusConnection *connection, const char *destination,
        const char *object_path, const char *interface, const char *method,
        GVariant *parameters) {
    if (g_strcmp0(destination, "org.freedesktop.portal.Desktop") ||
        g_strcmp0(object_path, "/org/freedesktop/portal/desktop") ||
        !parameters || !interface || !method) return NULL;
    gboolean devices = !strcmp(interface, "org.freedesktop.portal.RemoteDesktop") && !strcmp(method, "SelectDevices");
    gboolean sources = !strcmp(interface, "org.freedesktop.portal.ScreenCast") && !strcmp(method, "SelectSources");
    gboolean start = !strcmp(interface, "org.freedesktop.portal.RemoteDesktop") && !strcmp(method, "Start");
    if (!devices && !sources && !start) return NULL;
    const char *signature = start ? "(osa{sv})" : "(oa{sv})";
    if (!g_variant_is_of_type(parameters, G_VARIANT_TYPE(signature))) return NULL;
    if (connection) ensure_observer(connection);
    GVariant *options = g_variant_get_child_value(parameters, start ? 2 : 1);
    if (start) {
        const char *token = NULL;
        const char *unique = connection ? g_dbus_connection_get_unique_name(connection) : ":1.42";
        if (unique && g_variant_lookup(options, "handle_token", "&s", &token)) {
            char *sender = g_strdup(unique + 1);
            for (char *p = sender; *p; p++) if (*p == '.') *p = '_';
            g_mutex_lock(&lock);
            g_free(start_path);
            start_path = g_strdup_printf("/org/freedesktop/portal/desktop/request/%s/%s", sender, token);
            g_mutex_unlock(&lock);
            g_free(sender);
        }
        g_variant_unref(options);
        return NULL;
    }
    GVariantDict dict;
    g_variant_dict_init(&dict, options);
    if (devices) {
        g_variant_dict_insert(&dict, "persist_mode", "u", 2u);
        char *token = read_token();
        if (token) {
            g_variant_dict_insert(&dict, "restore_token", "s", token);
            g_free(token);
            g_message("crd-monitor: restoring saved portal permission");
        } else g_message("crd-monitor: requesting initial persistent portal permission");
    } else {
        /* Physical monitor only: no virtual monitor and no separate session. */
        g_variant_dict_insert(&dict, "types", "u", 1u);
        g_variant_dict_insert(&dict, "multiple", "b", TRUE);
        g_message("crd-monitor: selecting physical monitors as separate video streams");
    }
    GVariant *session = g_variant_get_child_value(parameters, 0);
    GVariant *result = g_variant_ref_sink(g_variant_new("(@o@a{sv})", session, g_variant_dict_end(&dict)));
    g_variant_unref(options);
    return result;
}

void g_dbus_connection_call_with_unix_fd_list(GDBusConnection *connection,
        const gchar *destination, const gchar *object_path, const gchar *interface,
        const gchar *method, GVariant *parameters, const GVariantType *reply_type,
        GDBusCallFlags flags, gint timeout, GUnixFDList *fd_list,
        GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data) {
    typedef void (*Function)(GDBusConnection *, const gchar *, const gchar *, const gchar *,
        const gchar *, GVariant *, const GVariantType *, GDBusCallFlags, gint,
        GUnixFDList *, GCancellable *, GAsyncReadyCallback, gpointer);
    Function real = (Function)crd_next_symbol(&next_call_with_fds, "g_dbus_connection_call_with_unix_fd_list");
    gboolean host = crd_host_process();
    if (host && !opening_capture_socket && callback && G_IS_DBUS_CONNECTION(connection) &&
        !g_strcmp0(destination, PORTAL_NAME) &&
        !g_strcmp0(object_path, PORTAL_PATH) &&
        !g_strcmp0(interface, SCREENCAST_INTERFACE) &&
        !g_strcmp0(method, "OpenPipeWireRemote") && parameters &&
        g_variant_is_of_type(parameters, G_VARIANT_TYPE("(oa{sv})"))) {
        ensure_observer(connection);
        GVariant *session = g_variant_get_child_value(parameters, 0);
        CaptureRequest *request = g_new(CaptureRequest, 1);
        request->session = crd_capture_session_acquire(connection, g_variant_get_string(session, NULL));
        request->callback = callback; request->data = user_data;
        g_variant_unref(session);
        callback = capture_ready; user_data = request;
    }
    GVariant *changed = host ? transform(connection, destination, object_path, interface, method, parameters) : NULL;
    real(connection, destination, object_path, interface, method, changed ? changed : parameters,
        reply_type, flags, timeout, fd_list, cancellable, callback, user_data);
    if (changed) g_variant_unref(changed);
}

void g_dbus_connection_call(GDBusConnection *connection,
        const gchar *destination, const gchar *object_path, const gchar *interface,
        const gchar *method, GVariant *parameters, const GVariantType *reply_type,
        GDBusCallFlags flags, gint timeout, GCancellable *cancellable,
        GAsyncReadyCallback callback, gpointer user_data) {
    typedef void (*Function)(GDBusConnection *, const gchar *, const gchar *, const gchar *,
        const gchar *, GVariant *, const GVariantType *, GDBusCallFlags, gint,
        GCancellable *, GAsyncReadyCallback, gpointer);
    Function real = (Function)crd_next_symbol(&next_call, "g_dbus_connection_call");
    GVariant *changed = crd_host_process() ?
        transform(connection, destination, object_path, interface, method, parameters) : NULL;
    real(connection, destination, object_path, interface, method, changed ? changed : parameters,
        reply_type, flags, timeout, cancellable, callback, user_data);
    if (changed) g_variant_unref(changed);
}

#ifdef SELF_TEST
static GVariant *request(const char *method, const char *interface, GVariant *p) {
    return transform(NULL, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop", interface, method, p);
}
int main(void) {
    crd_test_host_identity();
    crd_test_physical_resolution();
    const char *rd = "org.freedesktop.portal.RemoteDesktop";
    const char *sc = "org.freedesktop.portal.ScreenCast";
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&b, "{sv}", "types", g_variant_new_uint32(4));
    g_variant_builder_add(&b, "{sv}", "cursor_mode", g_variant_new_uint32(4));
    GVariant *p = g_variant_ref_sink(g_variant_new("(oa{sv})", "/session/test", &b));
    GVariant *r = request("SelectSources", sc, p);
    GVariant *o = g_variant_get_child_value(r, 1); guint v = 0;
    g_assert(g_variant_lookup(o,"types","u",&v)); g_assert_cmpuint(v,==,1);
    g_assert(g_variant_lookup(o,"cursor_mode","u",&v)); g_assert_cmpuint(v,==,4);
    gboolean multiple = FALSE;
    g_assert(g_variant_lookup(o,"multiple","b",&multiple)); g_assert_true(multiple);
    g_variant_unref(o); g_variant_unref(r);
    g_assert_null(request("SelectDevices", "unrelated.interface", p));
    GVariant *bad = g_variant_ref_sink(g_variant_new("(s)", "invalid"));
    g_assert_null(request("SelectDevices", rd, bad)); g_variant_unref(bad);
    r = request("SelectDevices", rd, p); o = g_variant_get_child_value(r,1);
    g_assert(g_variant_lookup(o,"persist_mode","u",&v)); g_assert_cmpuint(v,==,2);
    g_variant_unref(o); g_variant_unref(r);
    g_variant_builder_init(&b,G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&b,"{sv}","handle_token",g_variant_new_string("test_start"));
    GVariant *s = g_variant_ref_sink(g_variant_new("(osa{sv})","/session/test","",&b));
    request("Start",rd,s);
    GDBusMessage *message = g_dbus_message_new_signal(start_path,"org.freedesktop.portal.Request","Response");
    g_variant_builder_init(&b,G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&b,"{sv}","restore_token",g_variant_new_string("test-only-token"));
    g_dbus_message_set_body(message,g_variant_new("(ua{sv})",0u,&b));
    observe_response(NULL,message,TRUE,NULL); g_object_unref(message);
    r=request("SelectDevices",rd,p); o=g_variant_get_child_value(r,1);
    const char *saved=NULL;
    g_assert(g_variant_lookup(o,"restore_token","&s",&saved));
    g_assert_cmpstr(saved,==,"test-only-token");
    g_variant_unref(o); g_variant_unref(r); g_variant_unref(p); g_variant_unref(s);
    g_print("PASS: physical monitor, unchanged cursor, isolation, malformed request, permission persistence and restore\n");
    return 0;
}
#endif
