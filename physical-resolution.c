#define _GNU_SOURCE
#include "physical-resolution.h"
#include "host-identity.h"
#include <dlfcn.h>
#include <stdatomic.h>
#include <string.h>
#include <pipewire/stream.h>
#include <spa/param/format.h>
#include <spa/param/video/raw-utils.h>
#include <spa/pod/builder.h>
#include <spa/pod/iter.h>

#if !defined(__x86_64__) || !defined(__GLIBC__)
#error "The dlsym forwarding shim currently requires x86-64 Linux with glibc."
#endif
#if !__has_attribute(musttail)
#error "A compiler supporting [[gnu::musttail]] is required to preserve dlsym lookup scope."
#endif

/* A physical monitor cannot adopt an arbitrary client-window size, and the
 * portal's reported stream size is in compositor (logical) coordinates, which
 * can differ from the buffer pixels the producer actually delivers (for
 * example with display scaling). Neither value is a safe fixed constraint.
 *
 * Google's WebRTC capturer requests a fixed SPA_FORMAT_VIDEO_size in its video
 * EnumFormat parameters both on connect (a saved client-window size on
 * reconnect) and on resize. This adapter is stateless: in each such video
 * EnumFormat it turns only a fixed size (a plain Rectangle or a Choice_None)
 * into a Range of 1x1..16384x16384, keeping the requested size as the default.
 * The producer's own fixed size then wins negotiation. 16384 is WebRTC's
 * kMaxScreenCastDimension, its maximum safe capture dimension. Existing
 * Range/Step/Enum size choices, negotiated SPA_PARAM_Format values, non-video
 * and all other parameters are passed through untouched. The client may scale
 * the received image. Only Google's dynamically resolved PipeWire video entry
 * points are adapted. */
#define CRD_MAX_CAPTURE_DIMENSION 16384u
#define CRD_MAX_PARAMS 64u
#define CRD_MAX_PARAM_SIZE 65536u

typedef int (*ConnectFunction)(struct pw_stream *, enum pw_direction, uint32_t,
                              enum pw_stream_flags, const struct spa_pod **, uint32_t);
typedef int (*UpdateFunction)(struct pw_stream *, const struct spa_pod **, uint32_t);
static _Atomic(ConnectFunction) real_connect;
static _Atomic(UpdateFunction) real_update;

typedef struct {
    const struct spa_pod **values; /* NULL when nothing was adapted */
    GPtrArray *owned;
} Parameters;

static gboolean is_video_enum_format(const struct spa_pod *pod) {
    if (!spa_pod_is_object(pod) || SPA_POD_OBJECT_TYPE(pod) != SPA_TYPE_OBJECT_Format ||
        SPA_POD_OBJECT_ID(pod) != SPA_PARAM_EnumFormat) return FALSE;
    const struct spa_pod_prop *media = spa_pod_find_prop(pod, NULL, SPA_FORMAT_mediaType);
    uint32_t type = 0;
    return media && spa_pod_get_id(&media->value, &type) == 0 && type == SPA_MEDIA_TYPE_video;
}

/* A plain Rectangle or a Choice_None of Rectangles is a fixed size. */
static gboolean fixed_rectangle(const struct spa_pod *value, struct spa_rectangle *rectangle) {
    if (spa_pod_is_choice(value)) {
        if (SPA_POD_CHOICE_TYPE(value) != SPA_CHOICE_None ||
            SPA_POD_CHOICE_VALUE_TYPE(value) != SPA_TYPE_Rectangle ||
            SPA_POD_CHOICE_VALUE_SIZE(value) != sizeof(struct spa_rectangle) ||
            SPA_POD_CHOICE_N_VALUES(value) < 1) return FALSE;
        value = SPA_POD_CHOICE_CHILD(value);
    }
    return spa_pod_get_rectangle(value, rectangle) == 0;
}

static uint32_t default_dimension(uint32_t value) {
    return CLAMP(value, 1u, CRD_MAX_CAPTURE_DIMENSION);
}

/* Returns a newly allocated adapted copy, or NULL when the parameter must be
 * passed through unchanged. The input is never modified. */
static struct spa_pod *adaptive_copy(const struct spa_pod *pod) {
    if (!pod || SPA_POD_SIZE(pod) > CRD_MAX_PARAM_SIZE || !is_video_enum_format(pod)) return NULL;
    const struct spa_pod_object *object = (const struct spa_pod_object *)pod;
    const struct spa_pod_prop *property;
    struct spa_rectangle size;
    guint conversions = 0;
    SPA_POD_OBJECT_FOREACH(object, property)
        if (property->key == SPA_FORMAT_VIDEO_size && fixed_rectangle(&property->value, &size)) conversions++;
    if (!conversions) return NULL;
    /* A Range of three rectangles is 48 bytes; a fixed value is at least 16. */
    uint32_t capacity = SPA_POD_SIZE(pod) + 64 * conversions;
    void *buffer = g_malloc(capacity);
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, capacity);
    struct spa_pod_frame frame, choice;
    spa_pod_builder_push_object(&builder, &frame, object->body.type, object->body.id);
    SPA_POD_OBJECT_FOREACH(object, property) {
        spa_pod_builder_prop(&builder, property->key, property->flags);
        if (property->key == SPA_FORMAT_VIDEO_size && fixed_rectangle(&property->value, &size)) {
            spa_pod_builder_push_choice(&builder, &choice, SPA_CHOICE_Range, 0);
            spa_pod_builder_rectangle(&builder, default_dimension(size.width), default_dimension(size.height));
            spa_pod_builder_rectangle(&builder, 1, 1);
            spa_pod_builder_rectangle(&builder, CRD_MAX_CAPTURE_DIMENSION, CRD_MAX_CAPTURE_DIMENSION);
            spa_pod_builder_pop(&builder, &choice);
        } else {
            spa_pod_builder_raw_padded(&builder, &property->value, SPA_POD_SIZE(&property->value));
        }
    }
    struct spa_pod *result = spa_pod_builder_pop(&builder, &frame);
    if (!result || (void *)result != buffer || builder.state.offset > capacity) {
        g_free(buffer);
        return NULL;
    }
    return result;
}

static Parameters adaptive_parameters(const struct spa_pod **params, uint32_t count) {
    Parameters output = {0};
    for (uint32_t i = 0; i < count; i++) {
        struct spa_pod *copy = adaptive_copy(params[i]);
        if (!copy) continue;
        if (!output.values) {
            output.values = g_memdup2(params, count * sizeof(*params));
            output.owned = g_ptr_array_new_with_free_func(g_free);
        }
        output.values[i] = copy;
        g_ptr_array_add(output.owned, copy);
    }
    return output;
}

static void free_parameters(Parameters *params) {
    g_free(params->values);
    if (params->owned) g_ptr_array_unref(params->owned);
}

static int physical_connect(struct pw_stream *stream, enum pw_direction direction, uint32_t target,
                            enum pw_stream_flags flags, const struct spa_pod **params, uint32_t count) {
    ConnectFunction real = atomic_load(&real_connect);
    if (!params || !count || count > CRD_MAX_PARAMS) return real(stream, direction, target, flags, params, count);
    Parameters adapted = adaptive_parameters(params, count);
    if (adapted.values) g_message("crd-monitor: video stream connects with producer-negotiated capture size");
    int result = real(stream, direction, target, flags, adapted.values ? adapted.values : params, count);
    free_parameters(&adapted);
    return result;
}

static int physical_update(struct pw_stream *stream, const struct spa_pod **params, uint32_t count) {
    UpdateFunction real = atomic_load(&real_update);
    if (!params || !count || count > CRD_MAX_PARAMS) return real(stream, params, count);
    Parameters adapted = adaptive_parameters(params, count);
    if (adapted.values) g_message("crd-monitor: client resize keeps producer-negotiated capture size");
    int result = real(stream, adapted.values ? adapted.values : params, count);
    free_parameters(&adapted);
    return result;
}

/* Returns the adapter for a host lookup of a PipeWire video entry point
 * through an explicit handle, or NULL for every other lookup. Kept out of
 * line so the identity checks' locals never live in the musttail frame. */
static __attribute__((noinline)) void *adapted_lookup(CrdLookupFunction real, void *handle,
                                                      const char *name, const void *caller) {
    gboolean is_connect = !strcmp(name, "pw_stream_connect");
    if (!is_connect && strcmp(name, "pw_stream_update_params")) return NULL;
    if (!crd_host_caller(caller)) return NULL;
    /* An explicit handle's lookup scope does not depend on the caller. */
    void *function = real(handle, name);
    if (!function) return NULL;
    if (is_connect) {
        atomic_store(&real_connect, (ConnectFunction)function);
        return (void *)physical_connect;
    }
    atomic_store(&real_update, (UpdateFunction)function);
    return (void *)physical_update;
}

void *dlsym(void *handle, const char *name) {
    CrdLookupFunction real = crd_real_dlsym();
    if (__builtin_expect(!real, 0)) return NULL;
    if (handle != RTLD_DEFAULT && handle != RTLD_NEXT) {
        void *adapted = adapted_lookup(real, handle, name, __builtin_return_address(0));
        /* A failed host lookup falls through so dlerror() reports it. */
        if (adapted) return adapted;
    }
    /* Preserve the original caller address for RTLD_NEXT/DEFAULT lookups. A
     * normal nested call would change their symbol-lookup scope. */
    [[gnu::musttail]] return real(handle, name);
}

#ifdef SELF_TEST
#include <spa/param/buffers.h>
/* Test-only: some SPA releases' compare.h (pulled in by filter.h) has an
 * unused parameter that trips -Werror=unused-parameter. Suppress only that
 * warning, only for this vendor header. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include <spa/pod/filter.h>
#pragma GCC diagnostic pop

/* Stub "real" PipeWire functions: record exactly what the wrappers forward. */
typedef struct {
    guint calls;
    struct pw_stream *stream;
    enum pw_direction direction;
    uint32_t target;
    enum pw_stream_flags flags;
    uint32_t count;
    const struct spa_pod **pointers;
    GPtrArray *copies;
} Recorded;
static Recorded recorded;

static void record(struct pw_stream *stream, const struct spa_pod **params, uint32_t count) {
    recorded.calls++;
    recorded.stream = stream;
    recorded.count = count;
    g_free(recorded.pointers);
    recorded.pointers = params && count ? g_memdup2(params, count * sizeof(*params)) : NULL;
    if (recorded.copies) g_ptr_array_unref(recorded.copies);
    recorded.copies = g_ptr_array_new_with_free_func(g_free);
    for (uint32_t i = 0; params && i < count; i++)
        g_ptr_array_add(recorded.copies, params[i] ? g_memdup2(params[i], SPA_POD_SIZE(params[i])) : NULL);
}

static int stub_connect(struct pw_stream *stream, enum pw_direction direction, uint32_t target,
                        enum pw_stream_flags flags, const struct spa_pod **params, uint32_t count) {
    record(stream, params, count);
    recorded.direction = direction; recorded.target = target; recorded.flags = flags;
    return 17;
}

static int stub_update(struct pw_stream *stream, const struct spa_pod **params, uint32_t count) {
    record(stream, params, count);
    return 23;
}

static const struct spa_pod *forwarded(uint32_t i) {
    g_assert_cmpuint(i, <, recorded.count);
    return g_ptr_array_index(recorded.copies, i);
}

static int stream_a_token, stream_b_token;
#define STREAM_A ((struct pw_stream *)&stream_a_token)
#define STREAM_B ((struct pw_stream *)&stream_b_token)
#define TEST_MODIFIER_0 UINT64_C(0x0300000000606014)
#define TEST_MODIFIER_1 UINT64_C(0)

typedef enum { SIZE_FIXED, SIZE_NONE_CHOICE, SIZE_RANGE, SIZE_ENUM, SIZE_STEP } SizeKind;

/* Build a WebRTC-style video format: header, size, frame rate, optional
 * DMA-BUF modifiers (mandatory, don't-fixate), in that order. */
static const struct spa_pod *video_format(struct spa_pod_builder *b, uint32_t id, SizeKind kind,
                                          uint32_t width, uint32_t height, gboolean modifiers) {
    struct spa_pod_frame object, choice;
    struct spa_rectangle size = {width, height}, small = {1, 1}, large = {8192, 8192}, step = {2, 2};
    struct spa_rectangle other = {1280, 720};
    struct spa_fraction rate = {60, 1}, slowest = {0, 1}, fastest = {144, 1};
    spa_pod_builder_push_object(b, &object, SPA_TYPE_OBJECT_Format, id);
    spa_pod_builder_add(b,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format, SPA_POD_Id(SPA_VIDEO_FORMAT_BGRx), 0);
    switch (kind) {
    case SIZE_FIXED:
        spa_pod_builder_add(b, SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&size), 0);
        break;
    case SIZE_NONE_CHOICE:
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_size, 0);
        spa_pod_builder_push_choice(b, &choice, SPA_CHOICE_None, 0);
        spa_pod_builder_rectangle(b, width, height);
        spa_pod_builder_pop(b, &choice);
        break;
    case SIZE_RANGE:
        spa_pod_builder_add(b, SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&size, &small, &large), 0);
        break;
    case SIZE_ENUM:
        spa_pod_builder_add(b, SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_ENUM_Rectangle(3, &size, &size, &other), 0);
        break;
    case SIZE_STEP:
        spa_pod_builder_add(b, SPA_FORMAT_VIDEO_size,
            SPA_POD_CHOICE_STEP_Rectangle(&size, &small, &large, &step), 0);
        break;
    }
    spa_pod_builder_add(b, SPA_FORMAT_VIDEO_framerate,
        SPA_POD_CHOICE_RANGE_Fraction(&rate, &slowest, &fastest), 0);
    if (modifiers) {
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier,
            SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE);
        spa_pod_builder_push_choice(b, &choice, SPA_CHOICE_Enum, 0);
        spa_pod_builder_long(b, (int64_t)TEST_MODIFIER_0);
        spa_pod_builder_long(b, (int64_t)TEST_MODIFIER_0);
        spa_pod_builder_long(b, (int64_t)TEST_MODIFIER_1);
        spa_pod_builder_pop(b, &choice);
    }
    const struct spa_pod *pod = spa_pod_builder_pop(b, &object);
    g_assert_nonnull(pod);
    return pod;
}

static void assert_adaptive_size(const struct spa_pod *pod, uint32_t width, uint32_t height) {
    const struct spa_pod_prop *property = spa_pod_find_prop(pod, NULL, SPA_FORMAT_VIDEO_size);
    g_assert_nonnull(property);
    const struct spa_pod *value = &property->value;
    g_assert_true(spa_pod_is_choice(value));
    g_assert_cmpuint(SPA_POD_CHOICE_TYPE(value), ==, SPA_CHOICE_Range);
    g_assert_cmpuint(SPA_POD_CHOICE_VALUE_TYPE(value), ==, SPA_TYPE_Rectangle);
    g_assert_cmpuint(SPA_POD_CHOICE_VALUE_SIZE(value), ==, sizeof(struct spa_rectangle));
    g_assert_cmpuint(SPA_POD_CHOICE_N_VALUES(value), ==, 3);
    const struct spa_rectangle *values = SPA_POD_CHOICE_VALUES(value);
    g_assert_cmpuint(values[0].width, ==, width);
    g_assert_cmpuint(values[0].height, ==, height);
    g_assert_cmpuint(values[1].width, ==, 1);
    g_assert_cmpuint(values[1].height, ==, 1);
    g_assert_cmpuint(values[2].width, ==, CRD_MAX_CAPTURE_DIMENSION);
    g_assert_cmpuint(values[2].height, ==, CRD_MAX_CAPTURE_DIMENSION);
}

/* Same object type/ID and same properties in order with identical keys and
 * flags; every value except the video size is byte-identical. */
static void assert_same_except_size(const struct spa_pod *original, const struct spa_pod *adapted) {
    g_assert_true(spa_pod_is_object(adapted));
    g_assert_cmpuint(SPA_POD_OBJECT_TYPE(adapted), ==, SPA_POD_OBJECT_TYPE(original));
    g_assert_cmpuint(SPA_POD_OBJECT_ID(adapted), ==, SPA_POD_OBJECT_ID(original));
    const struct spa_pod_object *in = (const struct spa_pod_object *)original;
    const struct spa_pod_object *out = (const struct spa_pod_object *)adapted;
    const struct spa_pod_prop *a, *b = spa_pod_prop_first(&out->body);
    guint sizes = 0;
    SPA_POD_OBJECT_FOREACH(in, a) {
        g_assert_true(spa_pod_prop_is_inside(&out->body, SPA_POD_BODY_SIZE(out), b));
        g_assert_cmpuint(b->key, ==, a->key);
        g_assert_cmpuint(b->flags, ==, a->flags);
        if (a->key == SPA_FORMAT_VIDEO_size) sizes++;
        else {
            g_assert_cmpuint(SPA_POD_SIZE(&b->value), ==, SPA_POD_SIZE(&a->value));
            g_assert_cmpint(memcmp(&a->value, &b->value, SPA_POD_SIZE(&a->value)), ==, 0);
        }
        b = spa_pod_prop_next(b);
    }
    g_assert_false(spa_pod_prop_is_inside(&out->body, SPA_POD_BODY_SIZE(out), b));
    g_assert_cmpuint(sizes, ==, 1);
}

/* Intersect a consumer format with a producer offering a fixed native size,
 * as PipeWire format negotiation does. */
static gboolean producer_accepts(const struct spa_pod *consumer, uint32_t width, uint32_t height,
                                 struct spa_rectangle *chosen) {
    uint8_t producer_buffer[512], result_buffer[2048];
    struct spa_pod_builder producer_builder = SPA_POD_BUILDER_INIT(producer_buffer, sizeof(producer_buffer));
    struct spa_rectangle native = {width, height};
    const struct spa_pod *producer = spa_pod_builder_add_object(&producer_builder,
        SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format, SPA_POD_Id(SPA_VIDEO_FORMAT_BGRx),
        SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&native));
    struct spa_pod_builder result_builder = SPA_POD_BUILDER_INIT(result_buffer, sizeof(result_buffer));
    struct spa_pod *result = NULL;
    if (spa_pod_filter(&result_builder, &result, producer, consumer) < 0 || !result) return FALSE;
    const struct spa_pod_prop *property = spa_pod_find_prop(result, NULL, SPA_FORMAT_VIDEO_size);
    return property && fixed_rectangle(&property->value, chosen);
}

static void test_saved_window_connect_and_native_pixels(void) {
    uint8_t memory[3][1024];
    struct spa_pod_builder b0 = SPA_POD_BUILDER_INIT(memory[0], sizeof(memory[0]));
    struct spa_pod_builder b1 = SPA_POD_BUILDER_INIT(memory[1], sizeof(memory[1]));
    struct spa_pod_builder b2 = SPA_POD_BUILDER_INIT(memory[2], sizeof(memory[2]));
    /* Reconnect with a saved client-window size: DMA-BUF and SHM caps. */
    const struct spa_pod *params[] = {
        video_format(&b0, SPA_PARAM_EnumFormat, SIZE_FIXED, 1280, 657, TRUE),
        video_format(&b1, SPA_PARAM_EnumFormat, SIZE_FIXED, 1280, 657, FALSE),
        /* The portal's logical size, which differs from native 4K pixels. */
        video_format(&b2, SPA_PARAM_EnumFormat, SIZE_NONE_CHOICE, 1920, 1080, FALSE),
    };
    const struct spa_pod *pointers[G_N_ELEMENTS(params)];
    void *snapshots[G_N_ELEMENTS(params)];
    memcpy(pointers, params, sizeof(params));
    for (guint i = 0; i < G_N_ELEMENTS(params); i++) snapshots[i] = g_memdup2(params[i], SPA_POD_SIZE(params[i]));

    struct spa_rectangle chosen = {0};
    g_assert_false(producer_accepts(params[1], 3840, 2160, &chosen));
    g_assert_false(producer_accepts(params[2], 3840, 2160, &chosen));

    guint calls = recorded.calls;
    int result = physical_connect(STREAM_A, PW_DIRECTION_INPUT, 42,
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, params, G_N_ELEMENTS(params));
    g_assert_cmpint(result, ==, 17);
    g_assert_cmpuint(recorded.calls, ==, calls + 1);
    g_assert_true(recorded.stream == STREAM_A);
    g_assert_cmpint(recorded.direction, ==, PW_DIRECTION_INPUT);
    g_assert_cmpuint(recorded.target, ==, 42);
    g_assert_cmpint(recorded.flags, ==, PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS);
    g_assert_cmpuint(recorded.count, ==, G_N_ELEMENTS(params));
    assert_adaptive_size(forwarded(0), 1280, 657);
    assert_adaptive_size(forwarded(1), 1280, 657);
    assert_adaptive_size(forwarded(2), 1920, 1080);
    for (guint i = 0; i < G_N_ELEMENTS(params); i++) {
        g_assert_true(recorded.pointers[i] != params[i]);
        assert_same_except_size(params[i], forwarded(i));
    }
    /* Frame rate and DMA-BUF modifiers (with their flags) are preserved. */
    const struct spa_pod_prop *modifier = spa_pod_find_prop(forwarded(0), NULL, SPA_FORMAT_VIDEO_modifier);
    g_assert_nonnull(modifier);
    g_assert_cmpuint(modifier->flags, ==, SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE);
    g_assert_null(spa_pod_find_prop(forwarded(1), NULL, SPA_FORMAT_VIDEO_modifier));
    g_assert_nonnull(spa_pod_find_prop(forwarded(1), NULL, SPA_FORMAT_VIDEO_framerate));

    /* Native producer pixels now negotiate, whatever the logical size was. */
    g_assert_true(producer_accepts(forwarded(1), 3840, 2160, &chosen));
    g_assert_cmpuint(chosen.width, ==, 3840); g_assert_cmpuint(chosen.height, ==, 2160);
    g_assert_true(producer_accepts(forwarded(2), 3840, 2160, &chosen));
    g_assert_cmpuint(chosen.width, ==, 3840); g_assert_cmpuint(chosen.height, ==, 2160);
    g_assert_true(producer_accepts(forwarded(2), 1920, 1080, &chosen));
    g_assert_cmpuint(chosen.width, ==, 1920); g_assert_cmpuint(chosen.height, ==, 1080);

    /* Caller pointer array and POD bytes are unchanged. */
    for (guint i = 0; i < G_N_ELEMENTS(params); i++) {
        g_assert_true(params[i] == pointers[i]);
        g_assert_cmpint(memcmp(params[i], snapshots[i], SPA_POD_SIZE(params[i])), ==, 0);
        g_free(snapshots[i]);
    }
}

static void test_choices_format_and_unrelated_pass_through(void) {
    uint8_t memory[7][1024];
    struct spa_pod_builder builders[7];
    for (guint i = 0; i < 7; i++) spa_pod_builder_init(&builders[i], memory[i], sizeof(memory[i]));
    struct spa_rectangle rectangle = {1920, 985};
    struct spa_pod_int number = SPA_POD_INIT_Int(5);
    const struct spa_pod *params[] = {
        video_format(&builders[0], SPA_PARAM_EnumFormat, SIZE_RANGE, 1920, 1080, TRUE),
        video_format(&builders[1], SPA_PARAM_EnumFormat, SIZE_ENUM, 1920, 1080, FALSE),
        video_format(&builders[2], SPA_PARAM_EnumFormat, SIZE_STEP, 1920, 1080, FALSE),
        /* A negotiated format is a result, not an EnumFormat request. */
        video_format(&builders[3], SPA_PARAM_Format, SIZE_FIXED, 1920, 985, FALSE),
        /* Audio is never rewritten, even with a rectangle under the video key. */
        spa_pod_builder_add_object(&builders[4], SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_audio),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_AUDIO_rate, SPA_POD_Int(48000),
            SPA_FORMAT_AUDIO_channels, SPA_POD_Int(2),
            SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&rectangle)),
        spa_pod_builder_add_object(&builders[5], SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
            SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(8, 1, 32)),
        (const struct spa_pod *)&number,
        NULL,
    };
    void *snapshots[G_N_ELEMENTS(params)];
    for (guint i = 0; i < G_N_ELEMENTS(params); i++)
        snapshots[i] = params[i] ? g_memdup2(params[i], SPA_POD_SIZE(params[i])) : NULL;

    g_assert_cmpint(physical_connect(STREAM_A, PW_DIRECTION_INPUT, 7, PW_STREAM_FLAG_AUTOCONNECT,
        params, G_N_ELEMENTS(params)), ==, 17);
    g_assert_cmpuint(recorded.count, ==, G_N_ELEMENTS(params));
    for (guint i = 0; i < G_N_ELEMENTS(params); i++) g_assert_true(recorded.pointers[i] == params[i]);
    g_assert_cmpint(physical_update(STREAM_A, params, G_N_ELEMENTS(params)), ==, 23);
    g_assert_cmpuint(recorded.count, ==, G_N_ELEMENTS(params));
    for (guint i = 0; i < G_N_ELEMENTS(params); i++) {
        g_assert_true(recorded.pointers[i] == params[i]);
        if (params[i]) g_assert_cmpint(memcmp(params[i], snapshots[i], SPA_POD_SIZE(params[i])), ==, 0);
        g_free(snapshots[i]);
    }
    /* The selected Format keeps its fixed size. */
    const struct spa_pod_prop *selected = spa_pod_find_prop(forwarded(3), NULL, SPA_FORMAT_VIDEO_size);
    struct spa_rectangle size = {0};
    g_assert_nonnull(selected);
    g_assert_cmpuint(selected->value.type, ==, SPA_TYPE_Rectangle);
    g_assert_true(fixed_rectangle(&selected->value, &size));
    g_assert_cmpuint(size.width, ==, 1920); g_assert_cmpuint(size.height, ==, 985);

    /* A NULL or empty parameter list is forwarded unchanged. */
    g_assert_cmpint(physical_update(STREAM_A, NULL, 0), ==, 23);
    g_assert_cmpuint(recorded.count, ==, 0);
    g_assert_null(recorded.pointers);
}

static void test_repeated_updates_are_stateless(void) {
    uint8_t memory[4][1024];
    struct spa_pod_builder b0 = SPA_POD_BUILDER_INIT(memory[0], sizeof(memory[0]));
    struct spa_pod_builder b1 = SPA_POD_BUILDER_INIT(memory[1], sizeof(memory[1]));
    struct spa_pod_builder b2 = SPA_POD_BUILDER_INIT(memory[2], sizeof(memory[2]));
    struct spa_pod_builder b3 = SPA_POD_BUILDER_INIT(memory[3], sizeof(memory[3]));
    const struct spa_pod *first[] = {video_format(&b0, SPA_PARAM_EnumFormat, SIZE_FIXED, 1920, 1080, TRUE)};
    const struct spa_pod *resized[] = {video_format(&b1, SPA_PARAM_EnumFormat, SIZE_FIXED, 1366, 700, TRUE)};
    const struct spa_pod *ranged[] = {video_format(&b2, SPA_PARAM_EnumFormat, SIZE_RANGE, 800, 600, FALSE)};
    const struct spa_pod *huge[] = {video_format(&b3, SPA_PARAM_EnumFormat, SIZE_FIXED, 20000, 0, FALSE)};

    for (guint round = 0; round < 2; round++) {
        g_assert_cmpint(physical_connect(STREAM_A, PW_DIRECTION_INPUT, 42, PW_STREAM_FLAG_AUTOCONNECT, first, 1), ==, 17);
        assert_adaptive_size(forwarded(0), 1920, 1080);
        /* A later resize follows the new request, not the size seen at connect. */
        g_assert_cmpint(physical_update(STREAM_A, resized, 1), ==, 23);
        assert_adaptive_size(forwarded(0), 1366, 700);
        assert_same_except_size(resized[0], forwarded(0));
        /* An update on a stream never seen at connect behaves identically. */
        g_assert_cmpint(physical_update(STREAM_B, resized, 1), ==, 23);
        g_assert_true(recorded.stream == STREAM_B);
        assert_adaptive_size(forwarded(0), 1366, 700);
        /* After an adapted connect, ranged requests are still left as-is. */
        g_assert_cmpint(physical_update(STREAM_A, ranged, 1), ==, 23);
        g_assert_true(recorded.pointers[0] == ranged[0]);
        g_assert_cmpint(physical_connect(STREAM_B, PW_DIRECTION_INPUT, 43, PW_STREAM_FLAG_AUTOCONNECT, ranged, 1), ==, 17);
        g_assert_true(recorded.pointers[0] == ranged[0]);
        /* Out-of-range defaults are clamped into the advertised range. */
        g_assert_cmpint(physical_update(STREAM_A, huge, 1), ==, 23);
        assert_adaptive_size(forwarded(0), CRD_MAX_CAPTURE_DIMENSION, 1);
    }
}

void crd_test_physical_resolution(void) {
    atomic_store(&real_connect, stub_connect);
    atomic_store(&real_update, stub_update);
    test_saved_window_connect_and_native_pixels();
    test_choices_format_and_unrelated_pass_through();
    test_repeated_updates_are_stateless();
    atomic_store(&real_connect, NULL);
    atomic_store(&real_update, NULL);
    g_free(recorded.pointers);
    if (recorded.copies) g_ptr_array_unref(recorded.copies);
    recorded = (Recorded){0};
    g_print("PASS: fixed video EnumFormat sizes adapt to producer pixels on connect and update; "
            "choices, selected Format, audio, unrelated params, frame rate, modifiers and caller data unchanged; no size state\n");
}
#endif
