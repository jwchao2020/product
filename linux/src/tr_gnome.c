#include "tr_gnome.h"
#include "capture/tr_capture_internal.h"
#include "tr_input_wayland_internal.h"

#include <gio/gio.h>
#include <linux/input-event-codes.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>

#define MUTTER "org.gnome.Mutter."
#define ROOT "/org/gnome/Mutter/"
#define RD MUTTER "RemoteDesktop"
#define SC MUTTER "ScreenCast"
#define DC MUTTER "DisplayConfig"
#define PROPS "org.freedesktop.DBus.Properties"

bool tr_gnome_active(void) {
    const char *desk = getenv("XDG_CURRENT_DESKTOP");
    const char *type = getenv("XDG_SESSION_TYPE");
    const char *wl = getenv("WAYLAND_DISPLAY");
    return wl && *wl && (!type || !strcmp(type, "wayland")) && desk &&
           (strstr(desk, "GNOME") || strstr(desk, "gnome")) && !getenv("HYPRLAND_INSTANCE_SIGNATURE");
}

static GVariant *call(GDBusConnection *bus, const char *name, const char *path,
                      const char *iface, const char *method, GVariant *args, const char *reply) {
    g_autoptr(GError) error = NULL;
    GVariant *v = g_dbus_connection_call_sync(bus, name, path, iface, method, args,
        G_VARIANT_TYPE(reply), G_DBUS_CALL_FLAGS_NO_AUTO_START, 2500, NULL, &error);
    if (!v) fprintf(stderr, "[gnome] %s: %s\n", method, error->message);
    return v;
}

static void read_layout(GVariant *layouts, tr_display_t *d) {
    GVariantIter iter;
    g_variant_iter_init(&iter, layouts);
    int x, y;
    double scale;
    guint transform;
    gboolean primary;
    GVariant *ids, *props;
    while (g_variant_iter_next(&iter, "(iidub@a(ssss)@a{sv})",
                               &x, &y, &scale, &transform, &primary, &ids, &props)) {
        GVariantIter outputs;
        const char *name;
        g_variant_iter_init(&outputs, ids);
        while (g_variant_iter_next(&outputs, "(&s&s&s&s)", &name, NULL, NULL, NULL)) {
            if (strcmp(name, d->id)) continue;
            d->x = x;
            d->y = y;
            d->scale = scale;
            d->primary = primary;
            if (transform & 1) {
                int w = d->width;
                d->width = d->height;
                d->height = w;
            }
        }
        g_variant_unref(ids);
        g_variant_unref(props);
    }
}

int tr_gnome_displays(tr_display_t *out, int max) {
    if (!out || max <= 0) return -1;
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!bus) return -1;
    g_autoptr(GVariant) state = call(bus, DC, ROOT "DisplayConfig", DC,
        "GetCurrentState", NULL, "(ua((ssss)a(siiddada{sv})a{sv})a(iiduba(ssss)a{sv})a{sv})");
    if (!state) return -1;
    g_autoptr(GVariant) monitors = g_variant_get_child_value(state, 1);
    g_autoptr(GVariant) layouts = g_variant_get_child_value(state, 2);
    int n = 0;
    for (gsize i = 0; i < g_variant_n_children(monitors) && n < max; i++) {
        g_autoptr(GVariant) mon = g_variant_get_child_value(monitors, i);
        g_autoptr(GVariant) spec = g_variant_get_child_value(mon, 0);
        g_autoptr(GVariant) modes = g_variant_get_child_value(mon, 1);
        const char *connector;
        g_variant_get_child(spec, 0, "&s", &connector);
        for (gsize j = 0; j < g_variant_n_children(modes); j++) {
            g_autoptr(GVariant) mode = g_variant_get_child_value(modes, j);
            g_autoptr(GVariant) props = g_variant_get_child_value(mode, 6);
            gboolean active = FALSE;
            if (!g_variant_lookup(props, "is-current", "b", &active) || !active) continue;
            tr_display_t *d = &out[n++];
            *d = (tr_display_t){.scale=1};
            snprintf(d->id, sizeof(d->id), "%s", connector);
            snprintf(d->name, sizeof(d->name), "%s", connector);
            double hz;
            g_variant_get_child(mode, 1, "i", &d->width);
            g_variant_get_child(mode, 2, "i", &d->height);
            g_variant_get_child(mode, 3, "d", &hz);
            d->refresh_hz = lround(hz);
            read_layout(layouts, d);
            break;
        }
    }
    return n;
}

typedef struct tr_gnome_session {
    GDBusConnection *bus;
    char *remote, *stream;
    guint node, added, closed;
    bool ended, closed_by_mutter, dirty;
    int width, height;
    struct pw_stream *pw;
    struct spa_video_info_raw format;
    uint8_t *pixels;
    tr_frame_t frame;
    unsigned buttons[5];
} session_t;

static void signal_cb(GDBusConnection *bus, const gchar *sender, const gchar *path,
                      const gchar *iface, const gchar *name, GVariant *params, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)iface;
    session_t *s = data;
    if (!strcmp(name, "Closed")) s->ended = s->closed_by_mutter = true;
    else g_variant_get(params, "(u)", &s->node);
}

static GVariant *property(session_t *s, const char *name, const char *path,
                          const char *iface, const char *key) {
    g_autoptr(GVariant) result = call(s->bus, name, path, PROPS, "Get",
                                      g_variant_new("(ss)", iface, key), "(v)");
    GVariant *value = NULL;
    if (result) g_variant_get(result, "(v)", &value);
    return value;
}

struct seat_info {
    struct wl_seat *seat;
    uint32_t capabilities;
};

static void capabilities(void *data, struct wl_seat *seat, uint32_t flags) {
    (void)seat;
    ((struct seat_info *)data)->capabilities = flags;
}

static void registry_add(void *data, struct wl_registry *r, uint32_t name,
                         const char *iface, uint32_t version) {
    (void)version;
    struct seat_info *info = data;
    static const struct wl_seat_listener listener = {.capabilities = capabilities};
    if (!info->seat && !strcmp(iface, wl_seat_interface.name)) {
        info->seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
        if (info->seat) wl_seat_add_listener(info->seat, &listener, info);
    }
}

static void registry_remove(void *data, struct wl_registry *r, uint32_t name) {
    (void)data; (void)r; (void)name;
}

// Without physical devices Mutter creates a seat capability on first input.
// Let clients bind their new wl_pointer/wl_keyboard before the first real event.
static bool prepare_seat(session_t *s) {
    static const struct wl_registry_listener listener = {registry_add, registry_remove};
    struct seat_info info = {0};
    struct wl_display *d = wl_display_connect(NULL);
    if (!d) return false;
    struct wl_registry *r = wl_display_get_registry(d);
    wl_registry_add_listener(r, &listener, &info);
    bool ready = wl_display_roundtrip(d) >= 0 && wl_display_roundtrip(d) >= 0 && info.seat;
    if (info.seat) wl_seat_destroy(info.seat);
    wl_registry_destroy(r);
    wl_display_disconnect(d);
    if (!ready) return false;
    if (!(info.capabilities & WL_SEAT_CAPABILITY_POINTER)) {
        g_autoptr(GVariant) pointer = call(s->bus, RD, s->remote, RD ".Session",
            "NotifyPointerMotionRelative", g_variant_new("(dd)", 0., 0.), "()");
        if (!pointer) return false;
    }
    if (!(info.capabilities & WL_SEAT_CAPABILITY_KEYBOARD)) {
        // KEY_RESERVED has no text or shortcut binding.
        for (int down = 1; down >= 0; down--) {
            g_autoptr(GVariant) key = call(s->bus, RD, s->remote, RD ".Session",
                "NotifyKeyboardKeycode", g_variant_new("(ub)", (guint)KEY_RESERVED, down), "()");
            if (!key) return false;
        }
    }
    return true;
}

static bool start_mutter(session_t *s, tr_capture_t *cap) {
    g_autoptr(GVariant) rd = call(s->bus, RD, ROOT "RemoteDesktop", RD, "CreateSession", NULL, "(o)");
    if (!rd) return false;
    g_variant_get(rd, "(o)", &s->remote);
    s->closed = g_dbus_connection_signal_subscribe(s->bus, RD, RD ".Session", "Closed",
        s->remote, NULL, G_DBUS_SIGNAL_FLAGS_NONE, signal_cb, s, NULL);
    g_autoptr(GVariant) id = property(s, RD, s->remote, RD ".Session", "SessionId");
    if (!id) return false;
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "remote-desktop-session-id", id);
    g_autoptr(GVariant) sc = call(s->bus, SC, ROOT "ScreenCast", SC, "CreateSession",
        g_variant_new("(a{sv})", &options), "(o)");
    if (!sc) return false;
    const char *cast;
    g_variant_get(sc, "(&o)", &cast);
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "cursor-mode",
                          g_variant_new_uint32(atomic_load(&cap->show_cursor) ? 1 : 0));
    g_autoptr(GVariant) stream = call(s->bus, SC, cast, SC ".Session", "RecordMonitor",
        g_variant_new("(sa{sv})", cap->display_id, &options), "(o)");
    if (!stream) return false;
    g_variant_get(stream, "(o)", &s->stream);
    g_autoptr(GVariant) params = property(s, SC, s->stream, SC ".Stream", "Parameters");
    if (!params || !g_variant_lookup(params, "size", "(ii)", &s->width, &s->height) ||
        s->width <= 0 || s->height <= 0) return false;
    s->added = g_dbus_connection_signal_subscribe(s->bus, SC, SC ".Stream", "PipeWireStreamAdded",
        s->stream, NULL, G_DBUS_SIGNAL_FLAGS_NONE, signal_cb, s, NULL);
    g_autoptr(GVariant) started = call(s->bus, RD, s->remote, RD ".Session", "Start", NULL, "()");
    return started && prepare_seat(s);
}

static void state_changed(void *data, enum pw_stream_state old, enum pw_stream_state state,
                          const char *error) {
    session_t *s = data;
    if (s->ended) return;
    if (state == PW_STREAM_STATE_ERROR ||
        (state == PW_STREAM_STATE_UNCONNECTED && old != PW_STREAM_STATE_UNCONNECTED)) {
        fprintf(stderr, "[gnome] PipeWire: %s\n", error ? error : "disconnected");
        s->ended = true;
    }
}

static void format_changed(void *data, uint32_t id, const struct spa_pod *param) {
    session_t *s = data;
    if (id != SPA_PARAM_Format || !param) return;
    if (spa_format_video_raw_parse(param, &s->format) < 0) {
        s->ended = true;
        return;
    }
    uint8_t buf[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    const struct spa_pod *buffers = spa_pod_builder_add_object(&b,
        SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_MemFd));
    pw_stream_update_params(s->pw, &buffers, 1);
}

static void process(void *data) {
    session_t *s = data;
    struct pw_buffer *buf = pw_stream_dequeue_buffer(s->pw);
    if (!buf) return;
    struct spa_buffer *b = buf->buffer;
    uint32_t w = s->format.size.width, h = s->format.size.height;
    if (!b || !b->n_datas || !w || !h || w > 16384 || h > 16384) goto done;
    struct spa_data *d = &b->datas[0];
    struct spa_chunk *chunk = d->chunk;
    if (!d->data || !chunk || !chunk->size || (chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) || chunk->stride < (int32_t)(w * 4)) goto done;
    size_t len = (size_t)chunk->stride * (h-1) + w * 4;
    if (chunk->offset > d->maxsize || len > d->maxsize - chunk->offset || len > chunk->size) goto done;
    // Mutter may send only damage. Retain the last frame for late IDR requests.
    if (s->frame.shm_size != len) {
        uint8_t *pixels = realloc(s->pixels, len);
        if (!pixels) goto done;
        s->pixels = pixels;
    }
    memcpy(s->pixels, (uint8_t *)d->data + chunk->offset, len);
    bool rgb = s->format.format == SPA_VIDEO_FORMAT_RGBx || s->format.format == SPA_VIDEO_FORMAT_RGBA;
    s->frame = (tr_frame_t){.width=w, .height=h, .stride=chunk->stride,
        .drm_format=rgb ? 0x34324258u : 0x34325258u, .dmabuf_fd=-1,
        .shm_data=s->pixels, .shm_size=len};
    s->dirty = true;
done:
    pw_stream_queue_buffer(s->pw, buf);
}

static bool connect_video(session_t *s, struct pw_loop *loop) {
    static const struct pw_stream_events events = {
        PW_VERSION_STREAM_EVENTS, .state_changed=state_changed,
        .param_changed=format_changed, .process=process
    };
    s->pw = pw_stream_new_simple(loop, "共产 GNOME", pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture",
        PW_KEY_MEDIA_ROLE, "Screen", NULL), &events, s);
    if (!s->pw) return false;
    uint8_t buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    const struct spa_pod *format = spa_pod_builder_add_object(&b,
        SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(5, SPA_VIDEO_FORMAT_BGRx,
            SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA));
    return pw_stream_connect(s->pw, PW_DIRECTION_INPUT, s->node,
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, &format, 1) >= 0;
}

void tr_gnome_bind(tr_capture_t *cap, tr_input_t *in, atomic_bool *connected) {
    cap->gnome_input = in;
    cap->connected = connected;
}

static void release_locked(tr_input_t *in);

void *tr_gnome_capture(void *arg) {
    tr_capture_t *cap = arg;
    tr_input_t *in = cap->gnome_input;
    while (!atomic_load(cap->connected)) {
        if (atomic_load(&cap->stop_req)) return NULL;
        g_usleep(10000);
    }
    tr_pipewire_init();
    session_t s = {.node=PW_ID_ANY};
    g_autoptr(GMainContext) ctx = g_main_context_new();
    g_main_context_push_thread_default(ctx);
    struct pw_loop *loop = pw_loop_new(NULL);
    if (!loop) goto out;
    pw_loop_enter(loop);
    s.bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!s.bus || !start_mutter(&s, cap)) goto stop;
    gint64 deadline = g_get_monotonic_time() + 8000000;
    gint64 last = 0;
    while (!atomic_load(&cap->stop_req) && atomic_load(cap->connected) && !s.ended) {
        while (g_main_context_iteration(ctx, FALSE)) {}
        if (s.ended) break;
        if (!s.pw && s.node != PW_ID_ANY && !connect_video(&s, loop)) break;
        int rc = pw_loop_iterate(loop, 8);
        if (s.ended || (rc < 0 && rc != -EINTR)) break;
        gint64 now = g_get_monotonic_time();
        if (!s.pixels) {
            if (now < deadline) continue;
            fprintf(stderr, "[gnome] PipeWire video timeout (node %u)\n", s.node);
            break;
        }
        if (!last) {
            pthread_mutex_lock(&in->lock);
            in->remote = &s;
            pthread_mutex_unlock(&in->lock);
        }
        if (now-last < 1000000 / cap->target_fps) continue;
        if (!s.dirty && now-last < 250000 && !atomic_load(&cap->settle_req)) continue;
        atomic_store(&cap->settle_req, false);
        s.frame.pts_us = last = now;
        cap->on_frame(&s.frame, cap->userdata);
        s.dirty = false;
    }
stop:
    pthread_mutex_lock(&in->lock);
    release_locked(in);
    in->remote = NULL;
    pthread_mutex_unlock(&in->lock);
    if (s.added) g_dbus_connection_signal_unsubscribe(s.bus, s.added);
    if (s.closed) g_dbus_connection_signal_unsubscribe(s.bus, s.closed);
    s.ended = true;
    if (s.pw) {
        pw_stream_disconnect(s.pw);
        pw_stream_destroy(s.pw);
    }
    pw_loop_leave(loop);
    pw_loop_destroy(loop);
    if (s.remote && !s.closed_by_mutter) {
        g_autoptr(GVariant) stopped = call(s.bus, RD, s.remote, RD ".Session", "Stop", NULL, "()");
    }
    g_clear_object(&s.bus);
    g_free(s.remote);
    g_free(s.stream);
    free(s.pixels);
out:
    atomic_store(&cap->active, false);
    g_main_context_pop_thread_default(ctx);
    return NULL;
}

// Input is bound only to this viewer's live Mutter stream. D-Bus preserves order.
static void notify(session_t *s, const char *method, GVariant *args) {
    g_dbus_connection_call(s->bus, RD, s->remote, RD ".Session", method, args, NULL,
                            G_DBUS_CALL_FLAGS_NO_AUTO_START, 1500, NULL, NULL, NULL);
}

void tr_gnome_move(tr_input_t *in, double x, double y) {
    if (!isfinite(x) || !isfinite(y)) return;
    pthread_mutex_lock(&in->lock);
    session_t *s = in->remote;
    if (s) notify(s, "NotifyPointerMotionAbsolute", g_variant_new("(sdd)", s->stream,
                  CLAMP(x, 0., 1.) * (s->width - 1), CLAMP(y, 0., 1.) * (s->height - 1)));
    pthread_mutex_unlock(&in->lock);
}

void tr_gnome_button(tr_input_t *in, unsigned index, unsigned code, bool down) {
    pthread_mutex_lock(&in->lock);
    session_t *s = in->remote;
    if (s && code && index < 5) {
        s->buttons[index] = down ? code : 0;
        notify(s, "NotifyPointerButton", g_variant_new("(ib)", (int)code, down));
    }
    pthread_mutex_unlock(&in->lock);
}

void tr_gnome_wheel(tr_input_t *in, double dx, double dy) {
    if (!isfinite(dx) || !isfinite(dy)) return;
    pthread_mutex_lock(&in->lock);
    if (in->remote) notify(in->remote, "NotifyPointerAxis", g_variant_new("(ddu)",
        CLAMP(dx/10, -100., 100.), CLAMP(dy/10, -100., 100.), 2u));
    pthread_mutex_unlock(&in->lock);
}

static void send_key(tr_input_t *in, unsigned code, bool down) {
    tr_input_key_bitset_set(in->pressed_keys, code, down);
    notify(in->remote, "NotifyKeyboardKeycode", g_variant_new("(ub)", code, down));
}

void tr_gnome_key(tr_input_t *in, unsigned code, bool down) {
    if (!code || code >= 256) return;
    pthread_mutex_lock(&in->lock);
    if (in->remote && tr_input_key_bitset_get(in->pressed_keys, code) != down)
        send_key(in, code, down);
    pthread_mutex_unlock(&in->lock);
}

static void release_locked(tr_input_t *in) {
    session_t *s = in->remote;
    if (!s) return;
    for (unsigned i = 1; i < 256; i++)
        if (tr_input_key_bitset_get(in->pressed_keys, i)) send_key(in, i, false);
    for (unsigned i = 0; i < 5; i++) {
        if (s->buttons[i]) notify(s, "NotifyPointerButton", g_variant_new("(ib)", (int)s->buttons[i], FALSE));
        s->buttons[i] = 0;
    }
}

void tr_gnome_release(tr_input_t *in) {
    pthread_mutex_lock(&in->lock);
    release_locked(in);
    pthread_mutex_unlock(&in->lock);
}
