#include "capture/tr_capture_internal.h"
#include "capture/tr_capture_session.h"
#include "tr_input_wayland_internal.h"
#include "tr_x11.h"

#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>
#ifdef TAILREMOTE_HAS_XDAMAGE
#include <X11/extensions/Xdamage.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "FAIL: %s\n", #expr); exit(1); } } while (0)

static atomic_int frames;
static atomic_int_fast64_t last_pts;
static atomic_uint color;
static atomic_int refinements;
static atomic_uint pointer_areas;

/* The background is black here. Find the synthetic Xvfb cursor on either
 * side of the screen without assuming a particular pointer shape. */
static unsigned cursor_areas(const tr_frame_t *frame) {
    unsigned seen = 0;
    for (int y = 70; y < 146; y++) {
        const uint8_t *row = frame->shm_data + y * frame->stride;
        for (int x = 0; x < 384; x++)
            if (row[4*x] || row[4*x+1] || row[4*x+2]) seen |= x < 192 ? 1u : 2u;
    }
    return seen;
}

static void count_frame(const tr_frame_t *frame, void *unused) {
    (void)unused;
    CHECK(frame->width == 384 && frame->height == 216 && frame->shm_data);
    CHECK(frame->stride == 384 * 4 && frame->shm_size == 216 * frame->stride);
    if (frame->is_settle) atomic_fetch_add(&refinements, 1);
    atomic_store(&pointer_areas, cursor_areas(frame));
    atomic_store(&color, frame->shm_data[0]);
    atomic_store(&last_pts, frame->pts_us);
    atomic_fetch_add(&frames, 1);
}

static int64_t animate(Display *d, int count) {
    static unsigned step;
    int target = atomic_load(&frames) + count;
    while (atomic_load(&frames) < target) {
        XSetForeground(d, DefaultGC(d, 0), ++step % 128);
        XFillRectangle(d, DefaultRootWindow(d), DefaultGC(d, 0), 0, 0, 8, 8);
        XFlush(d);
        usleep(2000);
    }
    return atomic_load(&last_pts);
}

/* Ensure explicit wakes, one-pixel updates and cursor motion beat the 500 ms
 * heartbeat. The timeout allows for scheduling noise on a loaded worker. */
#define EXPECT_WITHIN(ms, expr) do { \
    for (int i = 0; i < (ms) && !(expr); ++i) usleep(1000); \
    CHECK(expr); \
} while (0)
#define EXPECT_SOON(expr) EXPECT_WITHIN(200, expr)

static void check_idle(Display *d, tr_capture_t *cap) {
#ifdef TAILREMOTE_HAS_XDAMAGE
    int event, error;
    if (XDamageQueryExtension(d, &event, &error)) {
        usleep(200000);
        int idle = atomic_load(&frames);
        usleep(640000);
        int delta = atomic_load(&frames) - idle;
        CHECK(delta >= 1 && delta <= 2);
        CHECK(atomic_load(&refinements) > 0);
    }
#endif
    XSetForeground(d, DefaultGC(d, 0), 0xe9);
    XDrawPoint(d, DefaultRootWindow(d), DefaultGC(d, 0), 0, 0);
    XFlush(d);
    EXPECT_SOON(atomic_load(&color) == 0xe9);
    usleep(170000);
    int before = atomic_load(&frames);
    tr_capture_request_settle(cap);
    EXPECT_SOON(atomic_load(&frames) > before);

    XWarpPointer(d, None, DefaultRootWindow(d), 0, 0, 0, 0, 72, 108);
    XSync(d, False);
    atomic_store(&cap->show_cursor, true);
    atomic_store(&cap->cursor_dirty, true);
    tr_capture_request_settle(cap);
    EXPECT_SOON(atomic_load(&pointer_areas) == 1);
    usleep(170000);
    XWarpPointer(d, None, DefaultRootWindow(d), 0, 0, 0, 0, 300, 108);
    XSync(d, False);
    EXPECT_SOON(atomic_load(&pointer_areas) == 2);
    atomic_store(&cap->show_cursor, false);
    atomic_store(&cap->cursor_dirty, true);
    tr_capture_request_settle(cap);
    EXPECT_SOON(atomic_load(&pointer_areas) == 0);
}

static atomic_uint key_color;

static void count_monitor(const tr_frame_t *f, void *unused) {
    (void)unused;
    CHECK(f->shm_data && f->shm_size == (size_t)f->width * f->height * 4);
    CHECK(f->shm_data[0] != 0xfe); /* Never publish the replacement monitor. */
    if (f->shm_data[0] == 0x47) CHECK(f->width == 128 && f->height == 128);
    else CHECK(f->width == 192 && f->height == 216);
    if (f->force_keyframe) atomic_store(&key_color, f->shm_data[0]);
    atomic_store(&color, f->shm_data[0]);
    atomic_fetch_add(&frames, 1);
}

static bool pointer_at(Display *d, int x, int y, bool pressed) {
    Window root, child;
    int rx, ry, wx, wy;
    unsigned mask;
    CHECK(XQueryPointer(d, DefaultRootWindow(d), &root, &child, &rx, &ry, &wx, &wy, &mask));
    return rx == x && ry == y && !!(mask & Button1Mask) == pressed;
}

static bool key_down(Display *d, unsigned evdev) {
    char keys[32];
    XQueryKeymap(d, keys);
    unsigned code = evdev + 8;
    return keys[code / 8] & (1u << (code % 8));
}

static int presses(Display *d) {
    XEvent ev;
    int count = 0;
    while (XCheckMaskEvent(d, ButtonPressMask, &ev)) count++;
    return count;
}

static void check_other_monitor(Display *d) {
    Window root = DefaultRootWindow(d);
    XSelectInput(d, root, ButtonPressMask | ButtonReleaseMask);
    XRRMonitorInfo right = {.name=XInternAtom(d, "right", False), .x=192,
                            .width=192, .height=216, .mwidth=50, .mheight=55};
    XRRSetMonitor(d, root, &right);
    XSync(d, False);
    tr_capture_t cap = {.display_id="right", .target_fps=60, .on_frame=count_monitor,
                        .wake_fd=eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
    CHECK(cap.wake_fd >= 0);
    tr_input_t input = {.lock=PTHREAD_MUTEX_INITIALIZER, .target_output_name="right"};
    CHECK(tr_x11_input_open(&input));
    tr_capture_bind_session(&cap, &input, NULL);
    int before = atomic_load(&frames);
    CHECK(pthread_create(&cap.thread, NULL, tr_x11_capture, &cap) == 0);
    EXPECT_SOON(atomic_load(&frames) > before);
#ifdef TAILREMOTE_HAS_XDAMAGE
    int event, error;
    if (XDamageQueryExtension(d, &event, &error)) {
        usleep(200000);
        before = atomic_load(&frames);
        for (int i = 0; i < 40; ++i) {
            XSetForeground(d, DefaultGC(d, 0), i);
            XFillRectangle(d, root, DefaultGC(d, 0), 0, 0, 192, 216);
            XFlush(d);
            usleep(5000);
        }
        CHECK(atomic_load(&frames) - before <= 1);
    }
#endif
    /* The first damage in this batch is outside the selected monitor. */
    XSetForeground(d, DefaultGC(d, 0), 0xd7);
    XDrawPoint(d, root, DefaultGC(d, 0), 0, 0);
    XDrawPoint(d, root, DefaultGC(d, 0), 192, 0);
    XFlush(d);
    EXPECT_SOON(atomic_load(&color) == 0xd7);

    /* Leave a drag, a key with an implied modifier and a fractional scroll
     * active across unplug. Capture must release them without more commands. */
    tr_x11_move(&input, 0.5, 0.5);
    tr_x11_wheel(&input, 0, 75);
    tr_x11_button(&input, 0, true);
    tr_x11_key(&input, 30, true, TR_MOD_SHIFT);
    EXPECT_SOON(pointer_at(d, 288, 108, true) && key_down(d, 30) && key_down(d, TR_KEY_LEFTSHIFT));
    CHECK(presses(d) == 1);

    /* Another monitor takes the exact same coordinates. The old rectangle
     * remains readable, and Xvfb sends no RandR event for this transition. */
    XRRDeleteMonitor(d, root, right.name);
    XRRMonitorInfo other = right;
    other.name = XInternAtom(d, "other", False);
    XRRSetMonitor(d, root, &other);
    XSetForeground(d, DefaultGC(d, 0), 0xfe);
    XFillRectangle(d, root, DefaultGC(d, 0), 192, 0, 192, 216);
    XSync(d, False);
    tr_capture_request_settle(&cap);
    EXPECT_SOON(pointer_at(d, 288, 108, false) && !key_down(d, 30) && !key_down(d, TR_KEY_LEFTSHIFT));
    tr_x11_move(&input, 0.25, 0.25);
    tr_x11_button(&input, 0, true);
    tr_x11_wheel(&input, 0, 100);
    tr_x11_key(&input, 30, true, TR_MOD_SHIFT);
    before = atomic_load(&frames);
    usleep(550000);
    CHECK(atomic_load(&frames) == before);
    CHECK(pointer_at(d, 288, 108, false) && !key_down(d, 30) && !key_down(d, TR_KEY_LEFTSHIFT));
    CHECK(presses(d) == 0);

    /* Reattach the original monitor at a new origin, then change its mode.
     * Both transitions must resume the same capture with a keyframe. */
    right.x = 0;
    XSetForeground(d, DefaultGC(d, 0), 0x76);
    XDrawPoint(d, root, DefaultGC(d, 0), right.x, right.y);
    XRRSetMonitor(d, root, &right);
    XSync(d, False);
    EXPECT_WITHIN(1000, atomic_load(&key_color) == 0x76);
    /* The old cursor position is on the replacement monitor. */
    tr_x11_button(&input, 0, true);
    tr_x11_wheel(&input, 0, 100);
    tr_x11_move(&input, 0.5, 0.5);
    tr_x11_wheel(&input, 0, 25);
    tr_x11_key(&input, 31, true, TR_MOD_SHIFT);
    tr_x11_key(&input, 30, false, 0); /* Late release from before unplug. */
    EXPECT_SOON(pointer_at(d, 96, 108, false) && key_down(d, 31) && key_down(d, TR_KEY_LEFTSHIFT));
    CHECK(presses(d) == 0);
    tr_x11_key(&input, 31, false, 0);
    tr_x11_wheel(&input, 0, 75);
    tr_x11_button(&input, 0, true);
    EXPECT_SOON(pointer_at(d, 96, 108, true) && !key_down(d, 31) && !key_down(d, TR_KEY_LEFTSHIFT));
    CHECK(presses(d) == 2);
    tr_x11_button(&input, 0, false);

    XRRDeleteMonitor(d, root, right.name);
    right.x = 32;
    right.y = 16;
    right.width = right.height = 128;
    XSetForeground(d, DefaultGC(d, 0), 0x47);
    XDrawPoint(d, root, DefaultGC(d, 0), right.x, right.y);
    XRRSetMonitor(d, root, &right);
    XSync(d, False);
    EXPECT_WITHIN(1000, atomic_load(&key_color) == 0x47);
    tr_x11_move(&input, 0.5, 0.5);
    EXPECT_SOON(pointer_at(d, 96, 80, false));

    XRRDeleteMonitor(d, root, right.name);
    XSync(d, False);
    /* Attempt input immediately, before the next capture heartbeat. */
    tr_x11_button(&input, 0, true);
    tr_x11_wheel(&input, 0, 100);
    tr_x11_key(&input, 30, true, 0);
    tr_capture_request_settle(&cap);
    usleep(120000);
    CHECK(presses(d) == 0 && !key_down(d, 30));
    atomic_store(&cap.stop_req, true);
    tr_capture_request_settle(&cap);
    CHECK(pthread_join(cap.thread, NULL) == 0);
    close(cap.wake_fd);
    tr_x11_input_close(&input);
    pthread_mutex_destroy(&input.lock);
    XRRDeleteMonitor(d, root, other.name);
}

int main(void) {
    /* Only accept the dedicated Xvfb test screen. */
    const char *auth = getenv("XAUTHORITY");
    CHECK(auth && strstr(auth, "/xvfb-run."));
    tr_display_t d;
    CHECK(tr_x11_active() && tr_x11_displays(&d, 1) == 1);
    CHECK(!strcmp(d.id, "screen") && d.width == 384 && d.height == 216);
    Display *display = XOpenDisplay(NULL);
    CHECK(display);
    atomic_bool connected = false;
    tr_capture_t cap = {.display_id = "screen", .target_fps = 60, .on_frame = count_frame,
                        .wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
    CHECK(cap.wake_fd >= 0);
    tr_capture_bind_session(&cap, NULL, &connected);
    CHECK(pthread_create(&cap.thread, NULL, tr_x11_capture, &cap) == 0);
    usleep(100000);
    CHECK(atomic_load(&frames) == 0);

    atomic_store(&connected, true);
    tr_capture_request_settle(&cap);
    animate(display, 3);
    check_idle(display, &cap);
    tr_capture_set_fps(&cap, 30);
    tr_capture_set_fps(&cap, 0);
    CHECK(atomic_load(&cap.target_fps) == 30);
    /* Ignore the frame already in flight and the wakeup on the FPS change. */
    int64_t start = animate(display, 3);
    CHECK(animate(display, 5) - start >= 160000);

    atomic_store(&connected, false);
    usleep(100000);
    int paused = atomic_load(&frames);
    tr_capture_set_fps(&cap, 120);
    usleep(100000);
    CHECK(atomic_load(&frames) == paused);
    atomic_store(&connected, true);
    tr_capture_request_settle(&cap);
    start = animate(display, 3);
    /* At least one interval must be shorter than a 30 Hz period, even on a
     * busy test machine where full 120 Hz throughput may not be possible. */
    bool faster = false;
    for (int i = 0; i < 10; ++i) {
        int64_t end = animate(display, 1);
        if (end - start < 30000) faster = true;
        start = end;
    }
    CHECK(faster);

    atomic_store(&connected, false);
    usleep(50000);
    atomic_store(&cap.stop_req, true);
    tr_capture_request_settle(&cap);
    CHECK(pthread_join(cap.thread, NULL) == 0);
    close(cap.wake_fd);
    check_other_monitor(display);
    XCloseDisplay(display);
    return 0;
}
