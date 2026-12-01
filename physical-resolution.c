#define _GNU_SOURCE
#include "physical-resolution.h"
#include <dlfcn.h>
#include <stdatomic.h>
#include <string.h>
#include <pipewire/stream.h>
#include <spa/param/video/raw-utils.h>
#include <spa/pod/builder.h>

#if !defined(__x86_64__) || !defined(__GLIBC__)
#error "The dlsym forwarding shim currently requires x86-64 Linux with glibc."
#endif
#if !__has_attribute(musttail)
#error "A compiler supporting [[gnu::musttail]] is required to preserve dlsym lookup scope."
#endif

/* A physical monitor cannot adopt an arbitrary client-window height. Keep the
 * capture at the portal's real monitor size; the client may scale the image.
 * Only Google's dynamically resolved PipeWire video entry points are adapted. */
typedef int (*ConnectFunction)(struct pw_stream *, enum pw_direction, uint32_t,
                              enum pw_stream_flags, const struct spa_pod **, uint32_t);
typedef int (*UpdateFunction)(struct pw_stream *, const struct spa_pod **, uint32_t);
typedef void *(*LookupFunction)(void *, const char *);
static _Atomic(ConnectFunction) real_connect;
static _Atomic(UpdateFunction) real_update;
static GMutex size_lock;
static GHashTable *stream_sizes;

typedef struct { guint width, height; } Size;
typedef struct {
    const struct spa_pod **values;
    GPtrArray *owned;
    gboolean changed;
} Parameters;

static gboolean fix_rectangle(struct spa_rectangle *rectangle, guint width, guint height) {
    gboolean changed = rectangle->width != width || rectangle->height != height;
    rectangle->width = width; rectangle->height = height;
    return changed;
}

static gboolean fix_size(struct spa_pod *pod, guint width, guint height) {
    if (!spa_pod_is_object(pod) ||
        (SPA_POD_OBJECT_ID(pod) != SPA_PARAM_EnumFormat && SPA_POD_OBJECT_ID(pod) != SPA_PARAM_Format)) return FALSE;
    struct spa_pod_prop *property;
    gboolean changed = FALSE;
    SPA_POD_OBJECT_FOREACH((struct spa_pod_object *)pod, property) {
        if (property->key != SPA_FORMAT_VIDEO_size) continue;
        struct spa_pod *value = &property->value;
        if (value->type == SPA_TYPE_Rectangle && value->size >= sizeof(struct spa_rectangle)) {
            changed |= fix_rectangle(SPA_POD_BODY(value), width, height);
        } else if (spa_pod_is_choice(value) && SPA_POD_CHOICE_VALUE_TYPE(value) == SPA_TYPE_Rectangle &&
                   SPA_POD_CHOICE_VALUE_SIZE(value) == sizeof(struct spa_rectangle)) {
            struct spa_rectangle *rectangles = SPA_POD_CHOICE_VALUES(value);
            for (guint i = 0; i < SPA_POD_CHOICE_N_VALUES(value); i++)
                changed |= fix_rectangle(&rectangles[i], width, height);
        }
    }
    return changed;
}

static Parameters fixed_parameters(const struct spa_pod **params, uint32_t count, guint width, guint height) {
    Parameters output = {.values = g_new(const struct spa_pod *, count), .owned = g_ptr_array_new_with_free_func(g_free)};
    for (guint i = 0; i < count; i++) {
        output.values[i] = params[i];
        if (!params[i] || SPA_POD_SIZE(params[i]) > 65536) continue;
        struct spa_pod *copy = g_memdup2(params[i], SPA_POD_SIZE(params[i]));
        if (fix_size(copy, width, height)) {
            output.values[i] = copy; output.changed = TRUE; g_ptr_array_add(output.owned, copy);
        } else g_free(copy);
    }
    return output;
}

static void free_parameters(Parameters *params) {
    g_free(params->values); g_ptr_array_unref(params->owned);
}

static int physical_connect(struct pw_stream *stream, enum pw_direction direction, uint32_t target,
                            enum pw_stream_flags flags, const struct spa_pod **params, uint32_t count) {
    guint width, height;
    gboolean known = crd_monitor_get_physical_size(target, &width, &height);
    g_mutex_lock(&size_lock);
    if (!stream_sizes) stream_sizes = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    if (known) {
        Size *size = g_new(Size, 1); size->width = width; size->height = height;
        g_hash_table_replace(stream_sizes, stream, size);
    } else g_hash_table_remove(stream_sizes, stream);
    g_mutex_unlock(&size_lock);
    ConnectFunction real = atomic_load(&real_connect);
    if (!known || !params || count > 64) return real(stream, direction, target, flags, params, count);
    Parameters fixed = fixed_parameters(params, count, width, height);
    int result = real(stream, direction, target, flags, fixed.values, count);
    free_parameters(&fixed);
    return result;
}

static int physical_update(struct pw_stream *stream, const struct spa_pod **params, uint32_t count) {
    guint width = 0, height = 0;
    g_mutex_lock(&size_lock);
    Size *size = stream_sizes ? g_hash_table_lookup(stream_sizes, stream) : NULL;
    if (size) { width = size->width; height = size->height; }
    g_mutex_unlock(&size_lock);
    UpdateFunction real = atomic_load(&real_update);
    if (!width || !height || !params || count > 64) return real(stream, params, count);
    Parameters fixed = fixed_parameters(params, count, width, height);
    if (fixed.changed) g_message("crd-monitor: retaining physical capture resolution %ux%u", width, height);
    int result = real(stream, fixed.values, count);
    free_parameters(&fixed);
    return result;
}

void *dlsym(void *handle, const char *name) {
    LookupFunction real = (LookupFunction)dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.2.5");
    if (handle != RTLD_DEFAULT && handle != RTLD_NEXT &&
        (!strcmp(name, "pw_stream_connect") || !strcmp(name, "pw_stream_update_params"))) {
        Dl_info caller;
        const char prefix[] = "/opt/google/chrome-remote-desktop/";
        if (dladdr(__builtin_return_address(0), &caller) && caller.dli_fname &&
            !strncmp(caller.dli_fname, prefix, sizeof(prefix) - 1)) {
            void *function = real(handle, name);
            if (!function) return NULL;
            if (!strcmp(name, "pw_stream_connect")) {
                atomic_store(&real_connect, (ConnectFunction)function);
                return (void *)physical_connect;
            }
            atomic_store(&real_update, (UpdateFunction)function);
            return (void *)physical_update;
        }
    }
    /* Preserve the original caller address for RTLD_NEXT/DEFAULT lookups. A
     * normal nested call would change their symbol-lookup scope. */
    [[gnu::musttail]] return real(handle, name);
}

#ifdef SELF_TEST
void crd_test_physical_resolution(void) {
    char buffer[1024];
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    struct spa_rectangle requested = {1920, 985};
    struct spa_fraction fps = {30, 1};
    const struct spa_pod *format = spa_pod_builder_add_object(&builder,
        SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&requested),
        SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&fps));
    const struct spa_pod *input[] = {format};
    Parameters fixed = fixed_parameters(input, 1, 1920, 1080);
    struct spa_video_info_raw original = {0}, actual = {0};
    g_assert_cmpint(spa_format_video_raw_parse(format, &original), >=, 0);
    g_assert_cmpint(spa_format_video_raw_parse(fixed.values[0], &actual), >=, 0);
    g_assert_cmpuint(original.size.height, ==, 985);
    g_assert_cmpuint(actual.size.width, ==, 1920);
    g_assert_cmpuint(actual.size.height, ==, 1080);
    g_assert_cmpuint(actual.framerate.num, ==, 30);
    g_assert_cmpuint(actual.framerate.denom, ==, 1);
    free_parameters(&fixed);
    g_print("PASS: physical monitor resolution preserved without mutating caller data or frame rate\n");
}
#endif
