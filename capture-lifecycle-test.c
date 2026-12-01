/* Hermetic socket/session lifecycle test for the preload library.
 *
 * Built by test_capture_lifecycle.py into a test-only host prefix and run with
 * the test build of portal-monitor.so preloaded, so this executable is the
 * "Google" caller of fcntl(). A private dbus-daemon (GTestDBus) and an
 * in-process fake portal thread are used; no real session bus, portal or
 * desktop is contacted. Every OpenPipeWireRemote reply is a fresh socketpair
 * whose peer end carries the marker "<session path>#<request number>\n".
 *
 * Fake portal behaviour, selected by the session path's last element:
 *   hold_*  the first reply is held until the Release control call;
 *   fail_*  every request after the first returns a portal error;
 *   hang_*  every request after the first is never answered. */
#define _GNU_SOURCE
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define PORTAL_NAME "org.freedesktop.portal.Desktop"
#define PORTAL_PATH "/org/freedesktop/portal/desktop"
#define SCREENCAST "org.freedesktop.portal.ScreenCast"
#define CONTROL "local.crd.CaptureTest"
#define SESSION(name) "/org/freedesktop/portal/desktop/session/1_1/" name

static const char introspection[] =
    "<node>"
    " <interface name='" SCREENCAST "'>"
    "  <method name='OpenPipeWireRemote'>"
    "   <arg type='o' name='session_handle' direction='in'/>"
    "   <arg type='a{sv}' name='options' direction='in'/>"
    "   <arg type='h' name='fd' direction='out'/>"
    "  </method>"
    " </interface>"
    " <interface name='" CONTROL "'>"
    "  <method name='Release'><arg type='o' name='session' direction='in'/></method>"
    "  <method name='CloseSession'><arg type='o' name='session' direction='in'/></method>"
    " </interface>"
    "</node>";

/* ---- Fake portal (runs on its own thread and main context) ---- */

static struct {
    GMainContext *context;
    GMainLoop *loop;
    char *address;
    GHashTable *counts; /* path -> requests seen */
    GHashTable *held;   /* path -> unanswered first invocation */
    GPtrArray *hung;    /* never-answered invocations */
    GArray *ends;       /* portal-side socket ends, kept open */
    GMutex mutex;
    GCond cond;
    gboolean ready;
} portal;

static void reply_with_socket(GDBusMethodInvocation *invocation, const char *path, guint number) {
    int pair[2];
    g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair), ==, 0);
    char *marker = g_strdup_printf("%s#%u\n", path, number);
    gssize length = (gssize)strlen(marker);
    g_assert_cmpint(write(pair[0], marker, length), ==, length);
    g_free(marker);
    g_array_append_val(portal.ends, pair[0]);
    GError *error = NULL;
    GUnixFDList *list = g_unix_fd_list_new();
    gint handle = g_unix_fd_list_append(list, pair[1], &error);
    g_assert_no_error(error);
    close(pair[1]);
    g_dbus_method_invocation_return_value_with_unix_fd_list(invocation, g_variant_new("(h)", handle), list);
    g_object_unref(list);
}

static void portal_method(GDBusConnection *connection, const char *sender, const char *object_path,
                          const char *interface, const char *method, GVariant *parameters,
                          GDBusMethodInvocation *invocation, gpointer data) {
    (void)object_path; (void)data;
    const char *path = NULL;
    g_variant_get_child(parameters, 0, "&o", &path);
    if (!strcmp(interface, SCREENCAST)) {
        guint number = GPOINTER_TO_UINT(g_hash_table_lookup(portal.counts, path));
        g_hash_table_insert(portal.counts, g_strdup(path), GUINT_TO_POINTER(number + 1));
        if (number > 0 && strstr(path, "/fail_"))
            g_dbus_method_invocation_return_dbus_error(invocation, "org.freedesktop.portal.Error.Failed", "test failure");
        else if (number > 0 && strstr(path, "/hang_"))
            g_ptr_array_add(portal.hung, invocation);
        else if (number == 0 && strstr(path, "/hold_"))
            g_hash_table_insert(portal.held, g_strdup(path), invocation);
        else
            reply_with_socket(invocation, path, number);
        return;
    }
    if (!strcmp(method, "Release")) {
        GDBusMethodInvocation *held = g_hash_table_lookup(portal.held, path);
        g_assert_nonnull(held);
        g_hash_table_remove(portal.held, path);
        reply_with_socket(held, path, 0);
    } else {
        /* Like xdg-desktop-portal: Closed is sent to the session's owner. The
         * signal precedes this method's reply on the same bus connection. */
        GError *error = NULL;
        g_dbus_connection_emit_signal(connection, sender, path, "org.freedesktop.portal.Session", "Closed",
            g_variant_new("(@a{sv})", g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0)), &error);
        g_assert_no_error(error);
    }
    g_dbus_method_invocation_return_value(invocation, NULL);
}

static gpointer portal_thread(gpointer data) {
    (void)data;
    g_main_context_push_thread_default(portal.context);
    GError *error = NULL;
    GDBusConnection *connection = g_dbus_connection_new_for_address_sync(portal.address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, NULL, &error);
    g_assert_no_error(error);
    GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(introspection, &error);
    g_assert_no_error(error);
    static const GDBusInterfaceVTable vtable = {.method_call = portal_method};
    for (guint i = 0; node->interfaces[i]; i++) {
        guint id = g_dbus_connection_register_object(connection, PORTAL_PATH, node->interfaces[i],
                                                     &vtable, NULL, NULL, &error);
        g_assert_no_error(error);
        g_assert_cmpuint(id, >, 0);
    }
    GVariant *owner = g_dbus_connection_call_sync(connection, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", PORTAL_NAME, 4u /* DO_NOT_QUEUE */),
        G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &error);
    g_assert_no_error(error);
    guint32 code = 0;
    g_variant_get(owner, "(u)", &code);
    g_assert_cmpuint(code, ==, 1 /* PRIMARY_OWNER */);
    g_variant_unref(owner);

    g_mutex_lock(&portal.mutex);
    portal.ready = TRUE;
    g_cond_signal(&portal.cond);
    g_mutex_unlock(&portal.mutex);
    g_main_loop_run(portal.loop);

    for (guint i = 0; i < portal.hung->len; i++)
        g_dbus_method_invocation_return_dbus_error(g_ptr_array_index(portal.hung, i),
            "org.freedesktop.portal.Error.Failed", "test shutdown");
    g_assert_cmpuint(g_hash_table_size(portal.held), ==, 0);
    for (guint i = 0; i < portal.ends->len; i++) close(g_array_index(portal.ends, int, i));
    g_dbus_connection_close_sync(connection, NULL, NULL);
    g_object_unref(connection);
    g_dbus_node_info_unref(node);
    g_main_context_pop_thread_default(portal.context);
    return NULL;
}

static gboolean quit_portal(gpointer data) {
    (void)data;
    g_main_loop_quit(portal.loop);
    return G_SOURCE_REMOVE;
}

/* ---- Client side: behaves like Google's host ---- */

typedef struct {
    GDBusConnection *connection;
    const char *path;
    gboolean finish_in_callback;
    gboolean done;
    GAsyncResult *result; /* kept for a deferred finish */
    int fd;               /* set when finished inside the callback */
} Pending;

static int finish_open(GDBusConnection *connection, GAsyncResult *result) {
    GUnixFDList *fds = NULL;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_with_unix_fd_list_finish(connection, &fds, result, &error);
    g_assert_no_error(error);
    gint handle = -1;
    g_variant_get(reply, "(h)", &handle);
    int fd = g_unix_fd_list_get(fds, handle, &error);
    g_assert_no_error(error);
    g_variant_unref(reply);
    g_object_unref(fds);
    return fd;
}

static void opened(GObject *source, GAsyncResult *result, gpointer data) {
    Pending *pending = data;
    g_assert_true((gpointer)source == (gpointer)pending->connection);
    if (pending->finish_in_callback) pending->fd = finish_open(pending->connection, result);
    else pending->result = g_object_ref(result);
    pending->done = TRUE;
}

static void start_open(Pending *pending, GDBusConnection *connection, const char *path, gboolean in_callback) {
    *pending = (Pending){.connection = connection, .path = path, .finish_in_callback = in_callback, .fd = -1};
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_dbus_connection_call_with_unix_fd_list(connection, PORTAL_NAME, PORTAL_PATH, SCREENCAST,
        "OpenPipeWireRemote", g_variant_new("(oa{sv})", path, &options), G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL, opened, pending);
}

static gboolean tick(gpointer data) { (void)data; return G_SOURCE_CONTINUE; }

static void wait_for(gboolean *flag) {
    gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
    guint source = g_timeout_add(100, tick, NULL);
    while (!*flag) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(NULL, TRUE);
    }
    g_source_remove(source);
}

static int open_now(GDBusConnection *connection, const char *path) {
    Pending pending;
    start_open(&pending, connection, path, TRUE);
    wait_for(&pending.done);
    return pending.fd;
}

static int finish_deferred(Pending *pending) {
    g_assert_true(pending->done);
    g_assert_nonnull(pending->result);
    int fd = finish_open(pending->connection, pending->result);
    g_clear_object(&pending->result);
    return fd;
}

static void control(GDBusConnection *connection, const char *method, const char *path) {
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(connection, PORTAL_NAME, PORTAL_PATH, CONTROL, method,
        g_variant_new("(o)", path), G_VARIANT_TYPE_UNIT, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &error);
    g_assert_no_error(error);
    g_variant_unref(reply);
}

static ino_t inode_of(int fd) {
    struct stat st;
    g_assert_cmpint(fstat(fd, &st), ==, 0);
    g_assert_true(S_ISSOCK(st.st_mode));
    return st.st_ino;
}

/* Reads one marker line and checks it names path; returns the request number. */
static guint expect_marker(int fd, const char *path) {
    struct pollfd poller = {.fd = fd, .events = POLLIN};
    g_assert_cmpint(poll(&poller, 1, 5000), ==, 1);
    char buffer[512];
    ssize_t count = read(fd, buffer, sizeof(buffer) - 1);
    g_assert_cmpint(count, >, 0);
    buffer[count] = 0;
    char *end = strchr(buffer, '\n');
    g_assert_nonnull(end);
    *end = 0;
    char *hash = strrchr(buffer, '#');
    g_assert_nonnull(hash);
    *hash = 0;
    g_assert_cmpstr(buffer, ==, path);
    return (guint)strtoul(hash + 1, NULL, 10);
}

/* The Google caller receives a new, independent portal socket for path. */
static int expect_fresh(int original, int minimum, const char *path) {
    int fresh = fcntl(original, F_DUPFD_CLOEXEC, minimum);
    g_assert_cmpint(fresh, >=, minimum);
    g_assert_cmpuint(inode_of(fresh), !=, inode_of(original));
    g_assert_true(fcntl(fresh, F_GETFD) & FD_CLOEXEC);
    g_assert_cmpint(fcntl(original, F_GETFD), !=, -1);
    g_assert_cmpuint(expect_marker(fresh, path), >, 0);
    return fresh;
}

/* An untracked descriptor keeps ordinary F_DUPFD_CLOEXEC semantics. */
static void expect_plain_dup(int original, int minimum) {
    int copy = fcntl(original, F_DUPFD_CLOEXEC, minimum);
    g_assert_cmpint(copy, >=, minimum);
    g_assert_cmpuint(inode_of(copy), ==, inode_of(original));
    g_assert_true(fcntl(copy, F_GETFD) & FD_CLOEXEC);
    close(copy);
}

static GHashTable *open_sockets(void) {
    GHashTable *inodes = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
    GDir *directory = g_dir_open("/proc/self/fd", 0, NULL);
    g_assert_nonnull(directory);
    const char *name;
    while ((name = g_dir_read_name(directory))) {
        struct stat st;
        if (!fstat(atoi(name), &st) && S_ISSOCK(st.st_mode)) {
            gint64 inode = (gint64)st.st_ino;
            g_hash_table_add(inodes, g_memdup2(&inode, sizeof(inode)));
        }
    }
    g_dir_close(directory);
    return inodes;
}

/* A tracked socket whose fresh request fails yields -1/errno, never a dup of
 * the shared original, and leaves no new socket descriptor behind. */
static gint64 expect_failure(int original, int expected_errno) {
    GHashTable *before = open_sockets();
    gint64 start = g_get_monotonic_time();
    errno = 0;
    int result = fcntl(original, F_DUPFD_CLOEXEC, 0);
    int saved = errno;
    gint64 elapsed = g_get_monotonic_time() - start;
    g_assert_cmpint(result, ==, -1);
    g_assert_cmpint(saved, ==, expected_errno);
    GHashTable *after = open_sockets();
    GHashTableIter iter;
    gpointer key;
    g_hash_table_iter_init(&iter, after);
    while (g_hash_table_iter_next(&iter, &key, NULL)) g_assert_true(g_hash_table_contains(before, key));
    g_hash_table_unref(before);
    g_hash_table_unref(after);
    return elapsed;
}

static GDBusConnection *connect_client(void) {
    GError *error = NULL;
    GDBusConnection *connection = g_dbus_connection_new_for_address_sync(portal.address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, NULL, &error);
    g_assert_no_error(error);
    return connection;
}

int main(void) {
    GTestDBus *bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(bus);
    portal.address = g_strdup(g_test_dbus_get_bus_address(bus));
    g_assert_nonnull(portal.address);
    portal.context = g_main_context_new();
    portal.loop = g_main_loop_new(portal.context, FALSE);
    portal.counts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    portal.held = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    portal.hung = g_ptr_array_new();
    portal.ends = g_array_new(FALSE, FALSE, sizeof(int));
    GThread *thread = g_thread_new("fake-portal", portal_thread, NULL);
    g_mutex_lock(&portal.mutex);
    while (!portal.ready) g_cond_wait(&portal.cond, &portal.mutex);
    g_mutex_unlock(&portal.mutex);

    GDBusConnection *first = connect_client(), *second = connect_client();

    /* Sessions A and B on different connections. B is requested before A
     * finishes, B's reply arrives first, and both finishes are deferred
     * outside their callbacks, B before A. */
    Pending a, b;
    start_open(&a, first, SESSION("hold_a"), FALSE);
    start_open(&b, second, SESSION("hold_b"), FALSE);
    control(second, "Release", b.path);
    wait_for(&b.done);
    g_assert_false(a.done);
    control(first, "Release", a.path);
    wait_for(&a.done);
    int fd_b = finish_deferred(&b);
    int fd_a = finish_deferred(&a);
    g_assert_cmpuint(expect_marker(fd_a, a.path), ==, 0);
    g_assert_cmpuint(expect_marker(fd_b, b.path), ==, 0);

    /* Each fresh socket comes from its own session, honouring the minimum. */
    int fresh_a = expect_fresh(fd_a, 0, a.path);
    int fresh_b = expect_fresh(fd_b, 300, b.path);
    /* Returned fresh sockets are not themselves tracked. */
    expect_plain_dup(fresh_a, 0);
    /* Other commands and non-Google callers (GLib's fd-list copy) are unchanged. */
    int ordinary = fcntl(fd_a, F_DUPFD, 0);
    g_assert_cmpint(ordinary, >=, 0);
    g_assert_cmpuint(inode_of(ordinary), ==, inode_of(fd_a));
    g_assert_false(fcntl(ordinary, F_GETFD) & FD_CLOEXEC);
    close(ordinary);
    GError *error = NULL;
    GUnixFDList *list = g_unix_fd_list_new();
    gint slot = g_unix_fd_list_append(list, fd_a, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(inode_of(g_unix_fd_list_peek_fds(list, NULL)[slot]), ==, inode_of(fd_a));
    g_object_unref(list);

    /* A second request on session A (finished inside its callback) adds a
     * second live socket identity; both identities stay usable. */
    int fd_a2 = open_now(first, a.path);
    g_assert_cmpuint(inode_of(fd_a2), !=, inode_of(fd_a));
    g_assert_cmpuint(expect_marker(fd_a2, a.path), >, 0);
    int fresh_a2 = expect_fresh(fd_a2, 64, a.path);
    int fresh_a3 = expect_fresh(fd_a, 0, a.path);

    /* A reply still in flight when its session closes is delivered to the
     * caller but never registered. */
    Pending c;
    start_open(&c, first, SESSION("hold_c"), FALSE);
    control(first, "CloseSession", c.path);
    control(first, "Release", c.path);
    wait_for(&c.done);
    int fd_c = finish_deferred(&c);
    expect_plain_dup(fd_c, 0);

    int fd_e = open_now(first, SESSION("plain_e"));
    int fd_g = open_now(first, SESSION("plain_g"));

    /* Closed for B's path on the wrong connection does not affect B. */
    control(first, "CloseSession", b.path);
    close(expect_fresh(fd_b, 0, b.path));
    /* Session.Closed for A removes both A identities only. */
    control(first, "CloseSession", a.path);
    expect_plain_dup(fd_a, 0);
    expect_plain_dup(fd_a2, 0);
    close(expect_fresh(fd_b, 0, b.path));
    close(expect_fresh(fd_e, 0, SESSION("plain_e")));
    /* The host closing its own session (no Closed signal) also forgets it.
     * The fake portal has no session object, so the call's error is ignored. */
    GVariant *ignored = g_dbus_connection_call_sync(first, PORTAL_NAME, SESSION("plain_g"),
        "org.freedesktop.portal.Session", "Close", NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
    if (ignored) g_variant_unref(ignored);
    expect_plain_dup(fd_g, 0);

    /* Closing B's connection forgets B and keeps E on the other connection. */
    g_dbus_connection_close_sync(second, NULL, &error);
    g_assert_no_error(error);
    while (g_main_context_iteration(NULL, FALSE)) {}
    expect_plain_dup(fd_b, 0);
    close(expect_fresh(fd_e, 0, SESSION("plain_e")));

    /* Portal failure and timeout fail honestly and promptly. */
    int fd_f = open_now(first, SESSION("fail_f"));
    expect_failure(fd_f, EIO);
    int fd_h = open_now(first, SESSION("hang_h"));
    gint64 elapsed = expect_failure(fd_h, ETIMEDOUT);
    g_assert_cmpint(elapsed, >=, G_USEC_PER_SEC);
    g_assert_cmpint(elapsed, <, 5 * G_USEC_PER_SEC);
    /* The session stays usable for ordinary descriptor operations. */
    g_assert_cmpint(fcntl(fd_h, F_GETFD), !=, -1);

    int descriptors[] = {fd_a, fd_b, fresh_a, fresh_b, fd_a2, fresh_a2, fresh_a3, fd_c, fd_e, fd_g, fd_f, fd_h};
    for (guint i = 0; i < G_N_ELEMENTS(descriptors); i++) g_assert_cmpint(close(descriptors[i]), ==, 0);
    g_dbus_connection_close_sync(first, NULL, NULL);
    while (g_main_context_iteration(NULL, FALSE)) {}
    g_object_unref(first);
    g_object_unref(second);
    g_main_context_invoke(portal.context, quit_portal, NULL);
    g_thread_join(thread);
    g_test_dbus_down(bus);
    g_object_unref(bus);
    g_print("PASS: per-request session contexts across connections, out-of-order and deferred finishes, "
            "per-session fresh sockets, multiple identities, session/connection cleanup, closed in-flight "
            "replies, bounded failure and timeout, minimum descriptor and CLOEXEC\n");
    return 0;
}
