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
#include "physical-resolution.h"

/* Only the explicitly preloaded host process is affected. Authentication,
 * transport, and input injection remain implemented by the Google binary. */
static GMutex lock;
static char *start_path;
static GDBusConnection *capture_connection;
static char *capture_session;
static dev_t capture_device;
static ino_t capture_inode;
static gboolean capture_socket_known;
static GHashTable *physical_sizes;
static _Thread_local gboolean opening_capture_socket;
static _Thread_local GAsyncResult *finishing_capture_request;
static const char *token_path(void) { return g_getenv("CRD_MONITOR_TOKEN_FILE"); }

gboolean crd_monitor_get_physical_size(guint32 node, guint *width, guint *height) {
    g_mutex_lock(&lock);
    guint *size = physical_sizes ? g_hash_table_lookup(physical_sizes, GUINT_TO_POINTER(node)) : NULL;
    if (size) { *width = size[0]; *height = size[1]; }
    g_mutex_unlock(&lock);
    return size != NULL;
}

static void remember_physical_sizes(GVariant *results) {
    GVariant *streams = g_variant_lookup_value(results, "streams", G_VARIANT_TYPE("a(ua{sv})"));
    if (!streams) return;
    GVariantIter iter;
    g_variant_iter_init(&iter, streams);
    guint32 node; GVariant *properties;
    while (g_variant_iter_next(&iter, "(u@a{sv})", &node, &properties)) {
        gint width, height;
        if (g_variant_lookup(properties, "size", "(ii)", &width, &height) && width > 0 && height > 0) {
            guint *size = g_new(guint, 2); size[0] = width; size[1] = height;
            g_mutex_lock(&lock);
            if (!physical_sizes) physical_sizes = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
            g_hash_table_replace(physical_sizes, GUINT_TO_POINTER(node), size);
            g_mutex_unlock(&lock);
            g_message("crd-monitor: physical monitor capture size registered as %ux%u", width, height);
        }
        g_variant_unref(properties);
    }
    g_variant_unref(streams);
}

/* A dup() of a PipeWire protocol socket is not an independent connection.
 * WebRTC opens one protocol context per monitor and again on reconnect. Give
 * each of those contexts a new portal-authorized socket, preserving the portal
 * session, selected physical monitors, and the original access controls. */
static int new_capture_socket(int original) {
    struct stat st;
    if (fstat(original, &st)) return -2;
    g_mutex_lock(&lock);
    gboolean matches = capture_socket_known && st.st_dev == capture_device && st.st_ino == capture_inode;
    GDBusConnection *connection = matches && capture_connection ? g_object_ref(capture_connection) : NULL;
    char *session = matches ? g_strdup(capture_session) : NULL;
    g_mutex_unlock(&lock);
    if (!connection || !session) {
        g_clear_object(&connection); g_free(session); return -2;
    }
    opening_capture_socket = TRUE;
    GError *error = NULL;
    GUnixFDList *fds = NULL;
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    GVariant *reply = g_dbus_connection_call_with_unix_fd_list_sync(connection,
        "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.ScreenCast", "OpenPipeWireRemote",
        g_variant_new("(oa{sv})", session, &options), G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE, 10000, NULL, &fds, NULL, &error);
    int result = -1;
    if (reply && fds) {
        gint handle;
        g_variant_get(reply, "(h)", &handle);
        result = g_unix_fd_list_get(fds, handle, &error);
    }
    if (result >= 0) g_message("crd-monitor: opened a fresh portal PipeWire connection for video capture");
    else g_warning("crd-monitor: could not open a fresh portal PipeWire connection: %s", error ? error->message : "no descriptor");
    g_clear_error(&error);
    if (reply) g_variant_unref(reply);
    g_clear_object(&fds);
    g_object_unref(connection);
    g_free(session);
    opening_capture_socket = FALSE;
    if (result < 0) errno = EIO;
    return result;
}

typedef int (*FcntlFunction)(int, int, ...);
static int forward_fcntl(void *caller, const char *symbol, int fd, int command, va_list args) {
    FcntlFunction real = (FcntlFunction)dlsym(RTLD_NEXT, symbol);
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
        if (argument >= 0 && !opening_capture_socket) {
            Dl_info info;
            /* GLib's own fd-list copies and libpipewire internals retain normal
             * dup semantics. Only Google's WebRTC caller is adapted. */
            const char prefix[] = "/opt/google/chrome-remote-desktop/";
            if (dladdr(caller, &info) && info.dli_fname &&
                !strncmp(info.dli_fname, prefix, sizeof(prefix) - 1)) {
                int fresh = new_capture_socket(fd);
                if (fresh != -2) {
                    if (fresh >= 0 && fresh < argument) {
                        int moved = real(fresh, F_DUPFD_CLOEXEC, argument);
                        close(fresh); fresh = moved;
                    }
                    return fresh;
                }
            }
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
    int result = forward_fcntl(__builtin_return_address(0), "fcntl", fd, command, args);
    va_end(args); return result;
}
int fcntl64(int fd, int command, ...) {
    va_list args; va_start(args, command);
    int result = forward_fcntl(__builtin_return_address(0), "fcntl64", fd, command, args);
    va_end(args); return result;
}

typedef struct {
    GAsyncReadyCallback callback;
    gpointer data;
} CaptureCallback;
static void capture_ready(GObject *source, GAsyncResult *result, gpointer data) {
    CaptureCallback *call = data;
    GAsyncResult *previous = finishing_capture_request;
    finishing_capture_request = result;
    call->callback(source, result, call->data);
    finishing_capture_request = previous;
    g_free(call);
}

GVariant *g_dbus_connection_call_with_unix_fd_list_finish(GDBusConnection *connection,
        GUnixFDList **fds, GAsyncResult *result, GError **error) {
    typedef GVariant *(*Function)(GDBusConnection *, GUnixFDList **, GAsyncResult *, GError **);
    Function real = (Function)dlsym(RTLD_NEXT, "g_dbus_connection_call_with_unix_fd_list_finish");
    GVariant *reply = real(connection, fds, result, error);
    if (!opening_capture_socket && result == finishing_capture_request && reply && fds && *fds &&
        g_variant_is_of_type(reply, G_VARIANT_TYPE("(h)"))) {
        gint handle, count;
        g_variant_get(reply, "(h)", &handle);
        const gint *descriptors = g_unix_fd_list_peek_fds(*fds, &count);
        struct stat st;
        if (handle >= 0 && handle < count && !fstat(descriptors[handle], &st) && S_ISSOCK(st.st_mode)) {
            g_mutex_lock(&lock);
            capture_device = st.st_dev; capture_inode = st.st_ino; capture_socket_known = TRUE;
            g_mutex_unlock(&lock);
            g_message("crd-monitor: registered portal socket for independent video connections");
        }
    }
    return reply;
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
        remember_physical_sizes(results);
        const char *token = NULL;
        if (g_variant_lookup(results, "restore_token", "&s", &token)) save_token(token);
        else g_message("crd-monitor: session approved; portal returned no persistent token");
    } else g_message("crd-monitor: portal permission was not granted (response %u)", code);
    g_variant_unref(results);
    return message;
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
    if (connection) {
        g_mutex_lock(&lock);
        if (!g_object_get_data(G_OBJECT(connection), "crd-monitor-filter")) {
            guint id = g_dbus_connection_add_filter(connection, observe_response, NULL, NULL);
            g_object_set_data(G_OBJECT(connection), "crd-monitor-filter", GUINT_TO_POINTER(id));
        }
        g_mutex_unlock(&lock);
    }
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
    Function real = (Function)dlsym(RTLD_NEXT, "g_dbus_connection_call_with_unix_fd_list");
    if (!opening_capture_socket && callback &&
        !g_strcmp0(destination, "org.freedesktop.portal.Desktop") &&
        !g_strcmp0(object_path, "/org/freedesktop/portal/desktop") &&
        !g_strcmp0(interface, "org.freedesktop.portal.ScreenCast") &&
        !g_strcmp0(method, "OpenPipeWireRemote") && parameters &&
        g_variant_is_of_type(parameters, G_VARIANT_TYPE("(oa{sv})"))) {
        GVariant *session = g_variant_get_child_value(parameters, 0);
        g_mutex_lock(&lock);
        if (!capture_connection) capture_connection = g_object_ref(connection);
        g_free(capture_session); capture_session = g_variant_dup_string(session, NULL);
        g_mutex_unlock(&lock);
        g_variant_unref(session);
        CaptureCallback *call = g_new(CaptureCallback, 1);
        call->callback = callback; call->data = user_data;
        callback = capture_ready; user_data = call;
    }
    GVariant *changed = transform(connection, destination, object_path, interface, method, parameters);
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
    Function real = (Function)dlsym(RTLD_NEXT, "g_dbus_connection_call");
    GVariant *changed = transform(connection, destination, object_path, interface, method, parameters);
    real(connection, destination, object_path, interface, method, changed ? changed : parameters,
        reply_type, flags, timeout, cancellable, callback, user_data);
    if (changed) g_variant_unref(changed);
}

#ifdef SELF_TEST
static GVariant *request(const char *method, const char *interface, GVariant *p) {
    return transform(NULL, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop", interface, method, p);
}
int main(void) {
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
    GVariantBuilder streams, properties;
    g_variant_builder_init(&streams, G_VARIANT_TYPE("a(ua{sv})"));
    g_variant_builder_init(&properties, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&properties, "{sv}", "size", g_variant_new("(ii)", 1920, 1080));
    g_variant_builder_add(&streams, "(ua{sv})", 42u, &properties);
    g_variant_builder_add(&b, "{sv}", "streams", g_variant_builder_end(&streams));
    g_dbus_message_set_body(message,g_variant_new("(ua{sv})",0u,&b));
    observe_response(NULL,message,TRUE,NULL); g_object_unref(message);
    guint width = 0, height = 0;
    g_assert_true(crd_monitor_get_physical_size(42u, &width, &height));
    g_assert_cmpuint(width, ==, 1920); g_assert_cmpuint(height, ==, 1080);
    g_assert_false(crd_monitor_get_physical_size(43u, &width, &height));
    r=request("SelectDevices",rd,p); o=g_variant_get_child_value(r,1);
    const char *saved=NULL;
    g_assert(g_variant_lookup(o,"restore_token","&s",&saved));
    g_assert_cmpstr(saved,==,"test-only-token");
    g_variant_unref(o); g_variant_unref(r); g_variant_unref(p); g_variant_unref(s);
    g_print("PASS: physical monitor, unchanged cursor, isolation, malformed request, permission persistence and restore\n");
    return 0;
}
#endif
