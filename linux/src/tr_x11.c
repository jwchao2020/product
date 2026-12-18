#include "tr_x11.h"
#include "capture/tr_capture_internal.h"
#include "tr_input_wayland_internal.h"

#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrandr.h>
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

static int monitors(Display *d, tr_display_t *out, int max) {
    int n = 0, count = 0;
    XRRMonitorInfo *list = XRRGetMonitors(d, DefaultRootWindow(d), True, &n);
    if (!list) return -1;
    for (int i = 0; i < n && count < max; i++) {
        XRRMonitorInfo m = list[i];
        if (m.width <= 0 || m.height <= 0) continue;
        char *name = XGetAtomName(d, m.name);
        if (!name) continue;
        tr_display_t *o = &out[count++];
        *o = (tr_display_t){.x=m.x, .y=m.y, .width=m.width, .height=m.height,
                            .primary=m.primary, .scale=1.0f, .refresh_hz=60};
        snprintf(o->id, sizeof(o->id), "%s", name);
        snprintf(o->name, sizeof(o->name), "%s", name);
        XFree(name);
    }
    XRRFreeMonitors(list);
    return count;
}

int tr_x11_displays(tr_display_t *out, int max) {
    if (!out || max < 1) return -1;
    Display *d = open_display();
    if (!d) return -1;
    int n = monitors(d, out, max);
    XCloseDisplay(d);
    return n;
}

static bool lookup(Display *d, const char *id, tr_display_t *area) {
    tr_display_t list[TR_MAX_OUTPUTS];
    int n = monitors(d, list, TR_MAX_OUTPUTS);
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

/* XFixes returns premultiplied ARGB. Clip the hotspot at monitor edges. */
static void composite_cursor(Display *d, const tr_display_t *area, uint8_t *pixels) {
    XFixesCursorImage *im = XFixesGetCursorImage(d);
    if (!im) return;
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
    XFree(im);
}

static int64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

void *tr_x11_capture(void *arg) {
    tr_capture_t *cap = arg;
    Display *d = open_display();
    if (!d) return NULL;
    int event, error;
    bool cursor = XFixesQueryExtension(d, &event, &error);
    // XCB gives request-local errors if the root changes during a resize.
    xcb_connection_t *c = xcb_connect(NULL, NULL);
    tr_display_t area;
    int64_t check = 0;
    int64_t period = 1000000 / cap->target_fps;
    while (!atomic_load(&cap->stop_req) && !xcb_connection_has_error(c)) {
        int64_t start = now_us();
        if (start >= check) {
            if (!lookup(d, cap->display_id, &area)) break;
            check = start + 500000;
        }
        xcb_get_image_cookie_t req = xcb_get_image(c, XCB_IMAGE_FORMAT_Z_PIXMAP,
            DefaultRootWindow(d), area.x, area.y, area.width, area.height, UINT32_MAX);
        xcb_get_image_reply_t *img = xcb_get_image_reply(c, req, NULL);
        size_t bytes = (size_t)area.width * area.height * 4;
        if (img && (img->depth == 24 || img->depth == 32) &&
            (size_t)xcb_get_image_data_length(img) == bytes) {
            uint8_t *data = xcb_get_image_data(img);
            if (cursor && atomic_load(&cap->show_cursor)) composite_cursor(d, &area, data);
            tr_frame_t f = {.width=area.width, .height=area.height, .stride=area.width * 4,
                .drm_format=0x34325258u, /* DRM_FORMAT_XRGB8888 */
                .dmabuf_fd=-1, .shm_data=data, .shm_size=bytes, .pts_us=start};
            cap->on_frame(&f, cap->userdata);
        }
        free(img);
        int64_t left = period - (now_us() - start);
        if (left > 0) {
            struct pollfd fd = {.fd=cap->wake_fd, .events=POLLIN};
            if (poll(&fd, 1, (left + 999)/1000) > 0) {
                uint64_t value;
                if (read(fd.fd, &value, sizeof(value)) < 0 && errno != EAGAIN) break;
            }
        }
    }
    xcb_disconnect(c);
    XCloseDisplay(d);
    return NULL;
}

struct tr_x11_input {
    Display *d;
    tr_display_t area;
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

static int coord(double n, int size) {
    return n <= 0 ? 0 : n >= 1 ? size - 1 : (int)(n * size);
}

void tr_x11_move(tr_input_t *in, double x, double y) {
    if (!isfinite(x) || !isfinite(y)) return;
    pthread_mutex_lock(&in->lock);
    struct tr_x11_input *p = in->x11;
    tr_display_t *a = &p->area;
    if (now_us() >= p->check) {
        if (!lookup(p->d, in->target_output_name, a)) {
            pthread_mutex_unlock(&in->lock);
            return;
        }
        p->check = now_us() + 500000;
    }
    XTestFakeMotionEvent(p->d, DefaultScreen(p->d), a->x + coord(x, a->width),
                         a->y + coord(y, a->height), CurrentTime);
    XFlush(p->d);
    pthread_mutex_unlock(&in->lock);
}

static const unsigned buttons[] = {1,2,3,8,9};
void tr_x11_button(tr_input_t *in, unsigned b, bool down) {
    if (b >= sizeof(buttons)/sizeof(*buttons)) return;
    pthread_mutex_lock(&in->lock);
    Display *d = in->x11->d;
    if (down) in->held_buttons |= 1u << b;
    else in->held_buttons &= ~(1u << b);
    XTestFakeButtonEvent(d, buttons[b], down, CurrentTime);
    XFlush(d);
    pthread_mutex_unlock(&in->lock);
}

void tr_x11_wheel(tr_input_t *in, double dx, double dy) {
    pthread_mutex_lock(&in->lock);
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

void tr_x11_release(tr_input_t *in) {
    pthread_mutex_lock(&in->lock);
    for (unsigned i = 1; i <= 247; i++) key(in, i, false);
    for (unsigned i = 0; i < 5; i++)
        if (in->held_buttons & (1u << i))
            XTestFakeButtonEvent(in->x11->d, buttons[i], False, CurrentTime);
    in->x11->implied = 0;
    in->held_buttons = 0;
    XFlush(in->x11->d);
    pthread_mutex_unlock(&in->lock);
}
