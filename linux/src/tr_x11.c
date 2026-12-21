#include "tr_x11.h"
#include "tr_x11_image.h"
#include "tr_x11_refresh.h"
#include "capture/tr_capture_internal.h"
#include "tr_input_wayland_internal.h"

#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>
#include <X11/extensions/Xfixes.h>
#ifdef TAILREMOTE_HAS_XDAMAGE
#include <X11/extensions/Xdamage.h>
#endif
#include <xcb/xcb.h>

static pthread_once_t x_once = PTHREAD_ONCE_INIT;
static void init_x(void) { XInitThreads(); }

bool tr_x11_active(void) {
    const char *type = getenv("XDG_SESSION_TYPE");
    const char *wl = getenv("WAYLAND_DISPLAY");
    const char *x = getenv("DISPLAY");
    if (!x || !*x || (type && !strcmp(type, "wayland"))) return false;
    if (wl && *wl && (!type || strcmp(type, "x11"))) return false;
    pthread_once(&x_once, init_x);
    return true;
}

static Display *open_display(void) {
    Display *d = XOpenDisplay(NULL);
    int major, minor;
    if (d && (!XRRQueryVersion(d, &major, &minor) || major * 100 + minor < 105)) {
        XCloseDisplay(d);
        return NULL;
    }
    return d;
}

static int monitors(Display *d, tr_display_t *out, int max, bool with_refresh) {
    int n = 0, count = 0;
    XRRMonitorInfo *list = XRRGetMonitors(d, DefaultRootWindow(d), True, &n);
    if (!list) return -1;
    /* Only the display list needs mode information. Geometry polling stays cheap. */
    XRRScreenResources *res = with_refresh ? XRRGetScreenResourcesCurrent(d, DefaultRootWindow(d)) : NULL;
    XRRCrtcInfo **crtcs = res && res->ncrtc > 0 ? calloc(res->ncrtc, sizeof(*crtcs)) : NULL;
    if (crtcs) {
        for (int i = 0; i < res->ncrtc; ++i)
            crtcs[i] = XRRGetCrtcInfo(d, res, res->crtcs[i]);
    }
    for (int i = 0; i < n && count < max; i++) {
        XRRMonitorInfo m = list[i];
        if (m.width <= 0 || m.height <= 0) continue;
        char *name = XGetAtomName(d, m.name);
        if (!name) continue;
        tr_display_t *o = &out[count++];
        *o = (tr_display_t){.x=m.x, .y=m.y, .width=m.width, .height=m.height,
                            .primary=m.primary, .scale=1.0f,
                            .refresh_hz=tr_x11_refresh_hz(&m, res, crtcs)};
        snprintf(o->id, sizeof(o->id), "%s", name);
        snprintf(o->name, sizeof(o->name), "%s", name);
        XFree(name);
    }
    if (crtcs) {
        for (int i = 0; i < res->ncrtc; ++i)
            if (crtcs[i]) XRRFreeCrtcInfo(crtcs[i]);
        free(crtcs);
    }
    if (res) XRRFreeScreenResources(res);
    XRRFreeMonitors(list);
    return count;
}

int tr_x11_displays(tr_display_t *out, int max) {
    if (!out || max < 1) return -1;
    Display *d = open_display();
    if (!d) return -1;
    int n = monitors(d, out, max, true);
    XCloseDisplay(d);
    return n;
}

static bool lookup(Display *d, const char *id, tr_display_t *area) {
    tr_display_t list[TR_MAX_OUTPUTS];
    int n = monitors(d, list, TR_MAX_OUTPUTS, false);
    for (int i = 0; i < n; ++i) {
        if (*id ? !strcmp(id, list[i].id) : list[i].primary) {
            *area = list[i];
            return true;
        }
    }
    if (n <= 0 || *id) return false;
    *area = list[0];
    return true;
}

/* A RandR monitor can disappear without resizing the root or sending an event
 * (notably XRRDeleteMonitor). A successful root read alone is not sufficient:
 * those coordinates may now belong to a different output. Validate the frame
 * before publishing it, matching the pinned atom without fetching names or
 * display modes on the hot path. */
static bool still_selected(Display *d, Atom name, const tr_display_t *area) {
    int n = 0;
    XRRMonitorInfo *list = XRRGetMonitors(d, DefaultRootWindow(d), True, &n);
    if (!list) return false;
    bool ok = false;
    for (int i = 0; i < n; ++i) {
        const XRRMonitorInfo *m = &list[i];
        if (m->name != name) continue;
        ok = m->x == area->x && m->y == area->y &&
             m->width == area->width && m->height == area->height;
        break;
    }
    XRRFreeMonitors(list);
    return ok;
}

static int watch_layout(Display *d) {
    int base, error;
    if (!XRRQueryExtension(d, &base, &error)) return 0;
    XRRSelectInput(d, DefaultRootWindow(d), RRScreenChangeNotifyMask |
                   RROutputChangeNotifyMask | RRCrtcChangeNotifyMask | RRResourceChangeNotifyMask);
    return base;
}

static bool layout_event(int base, const XEvent *ev) {
    return base && (ev->type == base + RRScreenChangeNotify || ev->type == base + RRNotify);
}

static bool intersects(const tr_display_t *area, int x, int y, int width, int height) {
    return x < area->x + area->width && x + width > area->x &&
           y < area->y + area->height && y + height > area->y;
}

/* Some GPU renderers change pixels without reporting damage. Sample the raw
 * image before adding the pointer. This can only speed up capture, never
 * suppress a notification, a small edit or a periodic refresh. */
typedef struct {
    uint32_t samples[18][32];
    int64_t active_until;
} motion_probe_t;

static bool probe_changed(motion_probe_t *probe, const uint8_t *pixels, int width, int height) {
    bool changed = false;
    for (int y = 0; y < 18; ++y) {
        int row = (2 * y + 1) * height / 36;
        for (int x = 0; x < 32; ++x) {
            int col = (2 * x + 1) * width / 64;
            uint32_t pixel;
            memcpy(&pixel, pixels + 4 * ((size_t)row * width + col), sizeof(pixel));
            pixel &= 0xffffff;
            changed |= pixel != probe->samples[y][x];
            probe->samples[y][x] = pixel;
        }
    }
    return changed;
}

/* A hardware cursor can move without damaging the root window. */
typedef struct {
    bool visible;
    int x, y;
    unsigned long serial;
} cursor_state_t;

static bool cursor_changed(cursor_state_t *prev, const tr_display_t *area,
                           const XFixesCursorImage *im) {
    cursor_state_t cur = {0};
    if (im && intersects(area, im->x - im->xhot, im->y - im->yhot, im->width, im->height))
        cur = (cursor_state_t){true, im->x, im->y, im->cursor_serial};
    bool changed = cur.visible != prev->visible || cur.x != prev->x ||
                   cur.y != prev->y || cur.serial != prev->serial;
    *prev = cur;
    return changed;
}

/* XFixes returns premultiplied ARGB. Clip the hotspot at monitor edges. */
static void composite_cursor(const XFixesCursorImage *im, const tr_display_t *area, uint8_t *pixels) {
    for (int y = 0; y < im->height; y++) {
        int dy = im->y - im->yhot - area->y + y;
        if (dy < 0 || dy >= area->height) continue;
        for (int x = 0; x < im->width; x++) {
            int dx = im->x - im->xhot - area->x + x;
            if (dx < 0 || dx >= area->width) continue;
            uint32_t c = im->pixels[(size_t)y * im->width + x];
            uint8_t *p = pixels + 4 * ((size_t)dy * area->width + dx);
            for (int k = 0; k < 3; k++)
                p[k] = ((c >> (8*k)) & 255) + p[k] * (255 - (c >> 24)) / 255;
        }
    }
}

#ifdef TAILREMOTE_HAS_XDAMAGE
/* Coalesce all drawing between two captures into one outstanding event. */
typedef struct {
    Damage handle;
    int event_base;
    int randr_base;
    XserverRegion parts;
} damage_watch_t;

static void damage_start(Display *d, damage_watch_t *watch, bool have_fixes) {
    const char *setting = getenv("TAILREMOTE_X11_DAMAGE");
    if (setting && !strcmp(setting, "0")) return;
    int error, major, minor;
    if (!XDamageQueryExtension(d, &watch->event_base, &error) ||
        !XDamageQueryVersion(d, &major, &minor)) return;
    watch->handle = XDamageCreate(d, DefaultRootWindow(d), XDamageReportNonEmpty);
    /* Wake an idle capture even if hotplug does not damage the old area. */
    watch->randr_base = watch_layout(d);
    if (have_fixes && XFixesQueryVersion(d, &major, &minor) && major >= 2)
        watch->parts = XFixesCreateRegion(d, NULL, 0);
    XFlush(d);
}

static bool damage_pending(Display *d, damage_watch_t *watch, const tr_display_t *area) {
    if (!watch->handle) return true;
    /* FetchRegion may queue new events. Do not starve commands and stop
     * requests if a different monitor is being repainted continuously. */
    for (int remaining = XPending(d); remaining > 0; --remaining) {
        XEvent ev;
        XNextEvent(d, &ev);
        if (layout_event(watch->randr_base, &ev)) return true;
        if (ev.type != watch->event_base + XDamageNotify) continue;
        const XDamageNotifyEvent *damage = (const XDamageNotifyEvent *)&ev;
        if (damage->damage != watch->handle) continue;
        bool full = area->x == 0 && area->y == 0 && area->width == damage->geometry.width &&
                    area->height == damage->geometry.height;
        if (full || !watch->parts) {
            /* The image read uses another connection. Finish clearing damage
             * first so a draw racing that read will trigger a new event. */
            XDamageSubtract(d, watch->handle, None, None);
            XSync(d, False);
            return true;
        }
        /* Activity on another monitor should not wake this monitor's encoder.
         * The first event's rectangle alone can miss coalesced changes. */
        XDamageSubtract(d, watch->handle, None, watch->parts);
        int n = 0;
        XRectangle *rects = XFixesFetchRegion(d, watch->parts, &n);
        bool dirty = !rects;
        for (int i = 0; !dirty && i < n; ++i)
            dirty = intersects(area, rects[i].x, rects[i].y, rects[i].width, rects[i].height);
        if (rects) XFree(rects);
        if (dirty) return true;
    }
    return false;
}
#endif

static int64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

static void input_capture_area(tr_input_t *in, Atom selected, const tr_display_t *area);

void *tr_x11_capture(void *arg) {
    tr_capture_t *cap = arg;
    tr_input_t *input = cap->session_input;
    input_capture_area(input, None, NULL);
    if (!tr_capture_wait_connected(cap)) return NULL;
    Display *d = open_display();
    if (!d) return NULL;
    int event, error;
    bool cursor = XFixesQueryExtension(d, &event, &error);
    /* XCB gives request-local errors if the root changes during a resize. */
    xcb_connection_t *c = xcb_connect(NULL, NULL);
    tr_x11_image_t image = {0};
    tr_display_t area = {0};
    Atom selected = None;
    cursor_state_t pointer = {0};
    motion_probe_t motion = {0};
    int64_t last = 0;
    int last_fps = 0;
    bool refine = false, reported_shm = false;
    bool damage_enabled = false;
#ifdef TAILREMOTE_HAS_XDAMAGE
    damage_watch_t watch = {0};
    damage_start(d, &watch, cursor);
    damage_enabled = watch.handle != None;
#endif
    while (!atomic_load(&cap->stop_req) && !xcb_connection_has_error(c)) {
        if (cap->connected && !atomic_load(cap->connected)) {
            input_capture_area(input, None, NULL);
            tr_x11_image_destroy(&image, c);
            if (!tr_capture_wait_connected(cap)) break;
            last = 0;
        }
        if (!last) {
            /* Resolve the default only once. Never fall back to another
             * monitor, even if the primary output changes while unplugged. */
            tr_display_t next;
            if (!lookup(d, area.id[0] ? area.id : cap->display_id, &next)) {
                if (!tr_capture_wait(cap, -1, 250000)) break;
                continue;
            }
            area = next;
            selected = XInternAtom(d, area.id, True);
            motion.active_until = 0;
        }
        int64_t start = now_us();
        int fps = atomic_load(&cap->target_fps);
        int64_t period = 1000000 / fps;
        /* Coalesce events until the frame budget allows the next read. */
        if (last && start - last < period) {
            if (!tr_capture_wait(cap, -1, last + period - start)) break;
            continue;
        }
        bool refresh = !last || last_fps != fps;
        refresh |= atomic_exchange(&cap->settle_req, false);
        refresh |= atomic_exchange(&cap->cursor_dirty, false);
        bool show = cursor && atomic_load(&cap->show_cursor);
        XFixesCursorImage *im = show ? XFixesGetCursorImage(d) : NULL;
        refresh |= cursor_changed(&pointer, &area, im);
#ifdef TAILREMOTE_HAS_XDAMAGE
        refresh |= damage_pending(d, &watch, &area);
#endif
        /* Refine text once after activity. Keep a 2 Hz heartbeat for video
         * sources that do not reliably generate damage events. */
        int64_t due = last + (refine ? 100000 : 500000);
        if (damage_enabled && !refresh && start >= motion.active_until && start < due) {
            if (im) XFree(im);
            int64_t cursor_period = period > 16666 ? period : 16666;
            if (show && start + cursor_period < due) due = start + cursor_period;
            /* Xlib may already have buffered notifications before ppoll. */
            bool queued = XEventsQueued(d, QueuedAlready) > 0;
            if (queued && start + period < due) due = start + period;
            int64_t left = due - now_us();
            if (left > 0 && !tr_capture_wait(cap, queued ? -1 : ConnectionNumber(d), left)) break;
            continue;
        }
        uint8_t *data = tr_x11_image_read(&image, c, DefaultRootWindow(d), &area);
        if (data && still_selected(d, selected, &area)) {
            if (!last) input_capture_area(input, selected, &area);
            bool shm = tr_x11_image_uses_shm(&image);
            if (!last || shm != reported_shm) {
                fprintf(stderr, "[x11] capture=%s updates=%s\n", shm ? "MIT-SHM" : "XCB",
                        damage_enabled ? "XDamage" : "poll");
                reported_shm = shm;
            }
            if (damage_enabled && probe_changed(&motion, data, area.width, area.height) && !refresh)
                motion.active_until = start + 150000;
            refresh |= start < motion.active_until;
            if (pointer.visible) composite_cursor(im, &area, data);
            tr_frame_t f = {.width=area.width, .height=area.height, .stride=area.width * 4,
                .drm_format=0x34325258u, /* DRM_FORMAT_XRGB8888 */
                .dmabuf_fd=-1, .shm_data=data, .shm_size=(size_t)area.width * area.height * 4,
                .pts_us=start, .is_settle=damage_enabled && refine && !refresh,
                .force_keyframe=!last};
            cap->on_frame(&f, cap->userdata);
            refine = refresh;
            last = start;
            last_fps = fps;
        } else {
            /* Discard any stale pixels and rebuild for the original output.
             * Back off on failed reads to avoid spinning during mode changes. */
            int64_t retry_us = data ? period : 100000;
            if (last) input_capture_area(input, None, NULL);
            tr_x11_image_destroy(&image, c);
            last = 0;
            if (im) XFree(im);
            if (!tr_capture_wait(cap, -1, retry_us)) break;
            continue;
        }
        if (im) XFree(im);
    }
    input_capture_area(input, None, NULL);
    tr_x11_image_destroy(&image, c);
#ifdef TAILREMOTE_HAS_XDAMAGE
    if (watch.handle) XDamageDestroy(d, watch.handle);
    if (watch.parts) XFixesDestroyRegion(d, watch.parts);
#endif
    xcb_disconnect(c);
    XCloseDisplay(d);
    return NULL;
}

struct tr_x11_input {
    Display *d;
    tr_display_t area;
    Atom selected;
    int randr_base;
    bool paused, available;
    int64_t check;
    double wheel[2];
    unsigned implied;
};

bool tr_x11_input_open(tr_input_t *in) {
    Display *d = open_display();
    int event, error, major, minor;
    if (!d) return false;
    if (XTestQueryExtension(d, &event, &error, &major, &minor))
        in->x11 = calloc(1, sizeof(*in->x11));
    if (!in->x11) {
        XCloseDisplay(d);
        return false;
    }
    in->x11->d = d;
    in->x11->randr_base = watch_layout(d);
    return true;
}

void tr_x11_input_close(tr_input_t *in) {
    XCloseDisplay(in->x11->d);
    free(in->x11);
}

void tr_x11_output(tr_input_t *in, const char *id) {
    pthread_mutex_lock(&in->lock);
    snprintf(in->target_output_name, sizeof(in->target_output_name), "%s", id ? id : "");
    in->x11->check = 0;
    pthread_mutex_unlock(&in->lock);
}

static void release_locked(tr_input_t *in);

static void input_capture_area(tr_input_t *in, Atom selected, const tr_display_t *area) {
    if (!in || !in->x11) return;
    pthread_mutex_lock(&in->lock);
    struct tr_x11_input *p = in->x11;
    p->paused = !area;
    p->check = 0;
    p->selected = selected;
    if (area) p->area = *area;
    else release_locked(in);
    pthread_mutex_unlock(&in->lock);
}

/* Motion is frequent. Invalidate its short cache on RandR changes, and
 * recheck every press and scroll even for silent logical monitor changes.
 * Session input must match the most recent validated capture rectangle.
 * Standalone input has no capture thread, so resolve its output directly. */
static bool input_ready(tr_input_t *in, bool motion) {
    struct tr_x11_input *p = in->x11;
    if (p->paused) return false;
    for (int pending = XPending(p->d); pending > 0; --pending) {
        XEvent ev;
        XNextEvent(p->d, &ev);
        if (layout_event(p->randr_base, &ev)) p->check = 0;
    }
    int64_t now = now_us();
    if (motion && now < p->check) return p->available;
    p->check = now + 16666;
    bool valid = p->selected ? still_selected(p->d, p->selected, &p->area)
                             : lookup(p->d, in->target_output_name, &p->area);
    if (!valid && p->available) release_locked(in);
    p->available = valid;
    return valid;
}

static bool pointer_ready(tr_input_t *in) {
    if (!input_ready(in, false)) return false;
    struct tr_x11_input *p = in->x11;
    Window root, child;
    int x, y, wx, wy;
    unsigned mask;
    return XQueryPointer(p->d, DefaultRootWindow(p->d), &root, &child, &x, &y, &wx, &wy, &mask) &&
           intersects(&p->area, x, y, 1, 1);
}

static int coord(double n, int size) {
    return n <= 0 ? 0 : n >= 1 ? size - 1 : (int)(n * size);
}

void tr_x11_move(tr_input_t *in, double x, double y) {
    if (!isfinite(x) || !isfinite(y)) return;
    pthread_mutex_lock(&in->lock);
    struct tr_x11_input *p = in->x11;
    tr_display_t *a = &p->area;
    if (input_ready(in, true)) {
        XTestFakeMotionEvent(p->d, DefaultScreen(p->d), a->x + coord(x, a->width),
                             a->y + coord(y, a->height), CurrentTime);
        XFlush(p->d);
    }
    pthread_mutex_unlock(&in->lock);
}

static const unsigned buttons[] = {1,2,3,8,9};
void tr_x11_button(tr_input_t *in, unsigned b, bool down) {
    if (b >= sizeof(buttons)/sizeof(*buttons)) return;
    pthread_mutex_lock(&in->lock);
    Display *d = in->x11->d;
    if (down ? pointer_ready(in) : (in->held_buttons & (1u << b))) {
        if (down) in->held_buttons |= 1u << b;
        else in->held_buttons &= ~(1u << b);
        XTestFakeButtonEvent(d, buttons[b], down, CurrentTime);
        XFlush(d);
    }
    pthread_mutex_unlock(&in->lock);
}

void tr_x11_wheel(tr_input_t *in, double dx, double dy) {
    pthread_mutex_lock(&in->lock);
    if (!pointer_ready(in)) {
        pthread_mutex_unlock(&in->lock);
        return;
    }
    Display *d = in->x11->d;
    for (int axis = 0; axis < 2; axis++) {
        double delta = axis ? dx : dy;
        if (!isfinite(delta)) continue;
        double *acc = &in->x11->wheel[axis];
        *acc += fmax(-10, fmin(10, delta / 100));
        while (fabs(*acc) >= 1) {
            int b = 4 + 2 * axis + (*acc > 0);
            XTestFakeButtonEvent(d, b, True, CurrentTime);
            XTestFakeButtonEvent(d, b, False, CurrentTime);
            *acc += *acc > 0 ? -1 : 1;
        }
    }
    XFlush(d);
    pthread_mutex_unlock(&in->lock);
}

// Standard Xorg evdev keycodes start at 8.
static void key(tr_input_t *in, unsigned code, bool down) {
    if (tr_input_key_bitset_get(in->pressed_keys, code) == down) return;
    tr_input_key_bitset_set(in->pressed_keys, code, down);
    XTestFakeKeyEvent(in->x11->d, code + 8, down, CurrentTime);
}

void tr_x11_key(tr_input_t *in, unsigned code, bool down, uint8_t mods) {
    if (!code || code > 247) return;
    static const unsigned pairs[][2] = {
        {TR_KEY_LEFTSHIFT, TR_KEY_RIGHTSHIFT}, {TR_KEY_LEFTCTRL, TR_KEY_RIGHTCTRL},
        {TR_KEY_LEFTALT, TR_KEY_RIGHTALT}, {TR_KEY_LEFTMETA, TR_KEY_RIGHTMETA}
    };
    pthread_mutex_lock(&in->lock);
    /* Ignore a delayed key-up for a press already released on unplug. It
     * must not clear an implied modifier from a newer chord. */
    if (down ? !input_ready(in, false) : !tr_input_key_bitset_get(in->pressed_keys, code)) {
        pthread_mutex_unlock(&in->lock);
        return;
    }
    bool modifier = false;
    for (int i = 0; i < 4; i++)
        if (code == pairs[i][0] || code == pairs[i][1]) {
            modifier = true;
            in->x11->implied &= ~(1u << i);
        }
    if (down && !modifier) {
        for (int i = 0; i < 4; i++) {
            if (!(mods & (1 << i))) {
                in->x11->implied &= ~(1u << i);
                key(in, pairs[i][0], false);
                key(in, pairs[i][1], false);
            } else if (!tr_input_key_bitset_get(in->pressed_keys, pairs[i][1]) &&
                       !tr_input_key_bitset_get(in->pressed_keys, pairs[i][0])) {
                in->x11->implied |= 1u << i;
                key(in, pairs[i][0], true);
            }
        }
    }
    key(in, code, down);
    // Touch clients can send only a modifier mask, with no modifier key-up.
    if (!down && !modifier) {
        for (int i = 0; i < 4; i++)
            if (in->x11->implied & (1u << i)) key(in, pairs[i][0], false);
        in->x11->implied = 0;
    }
    XFlush(in->x11->d);
    pthread_mutex_unlock(&in->lock);
}

static void release_locked(tr_input_t *in) {
    for (unsigned i = 1; i <= 247; i++) key(in, i, false);
    for (unsigned i = 0; i < 5; i++)
        if (in->held_buttons & (1u << i))
            XTestFakeButtonEvent(in->x11->d, buttons[i], False, CurrentTime);
    in->x11->implied = 0;
    in->x11->wheel[0] = in->x11->wheel[1] = 0;
    in->held_buttons = 0;
    XFlush(in->x11->d);
}

void tr_x11_release(tr_input_t *in) {
    pthread_mutex_lock(&in->lock);
    release_locked(in);
    pthread_mutex_unlock(&in->lock);
}
