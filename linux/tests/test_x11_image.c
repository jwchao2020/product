#include "tr_x11_image.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef TAILREMOTE_HAS_XCB_SHM
#include <xcb/shm.h>
#endif

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "FAIL: %s\n", #expr); exit(1); } } while (0)

static void paint(xcb_connection_t *c, xcb_window_t root, uint32_t color) {
    xcb_gcontext_t gc = xcb_generate_id(c);
    xcb_create_gc(c, gc, root, XCB_GC_FOREGROUND, &color);
    xcb_rectangle_t rect = {.x=5, .y=7, .width=240, .height=160};
    xcb_poly_fill_rectangle(c, root, gc, 1, &rect);
    xcb_free_gc(c, gc);
}

int main(void) {
    /* Restrict painting to the disposable screen launched by xvfb-run. */
    const char *auth = getenv("XAUTHORITY");
    CHECK(auth && strstr(auth, "/xvfb-run."));
    xcb_connection_t *c = xcb_connect(NULL, NULL);
    CHECK(!xcb_connection_has_error(c));
    xcb_screen_t *screen = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    CHECK(screen && screen->width_in_pixels == 384 && screen->height_in_pixels == 216);
    xcb_window_t root = screen->root;
    tr_x11_image_t img = {0};
    tr_display_t area = {.x=5, .y=7, .width=65, .height=63};
    bool expect_shm = false;
#ifdef TAILREMOTE_HAS_XCB_SHM
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(c, &xcb_shm_id);
    if (ext && ext->present) {
        xcb_shm_query_version_reply_t *v = xcb_shm_query_version_reply(c, xcb_shm_query_version(c), NULL);
        CHECK(v);
        expect_shm = v->major_version > 1 || (v->major_version == 1 && v->minor_version >= 2);
        free(v);
    }
#endif
    unsetenv("TAILREMOTE_X11_SHM");
    paint(c, root, 0x123456);
    uint8_t *first = tr_x11_image_read(&img, c, root, &area);
    CHECK(first && first[0] == 0x56 && first[1] == 0x34 && first[2] == 0x12);
    CHECK(tr_x11_image_uses_shm(&img) == expect_shm);
    first[0] = 0; /* Local cursor compositing must not persist in the next frame. */
    uint8_t *pixels = tr_x11_image_read(&img, c, root, &area);
    CHECK(pixels && pixels[0] == 0x56);
    if (expect_shm) CHECK(first == pixels);

    paint(c, root, 0xabcdef);
    for (int i = 0; i < 8; ++i) {
        area.width = i % 2 ? 12 : 240;
        area.height = i % 2 ? 32 : 160;
        pixels = tr_x11_image_read(&img, c, root, &area);
        CHECK(pixels && pixels[4 * (area.width * area.height - 1)] == 0xef);
        CHECK(tr_x11_image_uses_shm(&img) == expect_shm);
    }
#ifdef TAILREMOTE_HAS_XCB_SHM
    if (expect_shm) {
        /* A stale rectangle can temporarily be outside the resized root. */
        area.x = 380;
        CHECK(!tr_x11_image_read(&img, c, root, &area));
        area.x = 5;
        pixels = tr_x11_image_read(&img, c, root, &area);
        CHECK(pixels && pixels[0] == 0xef && tr_x11_image_uses_shm(&img));
        /* Lose our own segment server-side and require same-frame fallback. */
        CHECK(!xcb_request_check(c, xcb_shm_detach_checked(c, img.segment)));
        pixels = tr_x11_image_read(&img, c, root, &area);
        CHECK(pixels && pixels[0] == 0xef && !tr_x11_image_uses_shm(&img));
    }
#endif
    tr_x11_image_destroy(&img, c);
    CHECK(setenv("TAILREMOTE_X11_SHM", "0", 1) == 0);
    pixels = tr_x11_image_read(&img, c, root, &area);
    CHECK(pixels && pixels[0] == 0xef && !tr_x11_image_uses_shm(&img));
    area.width = 0;
    CHECK(!tr_x11_image_read(&img, c, root, &area));
    area.width = area.height = UINT16_MAX;
    CHECK(!tr_x11_image_read(&img, c, root, &area));
    tr_x11_image_destroy(&img, c);
    CHECK(!xcb_connection_has_error(c));
    xcb_disconnect(c);
    return 0;
}
