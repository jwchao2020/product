#include "tr_x11_image.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#ifdef TAILREMOTE_HAS_XCB_SHM
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xcb/shm.h>

static bool supports_shm(xcb_connection_t *c) {
    const char *setting = getenv("TAILREMOTE_X11_SHM");
    if (setting && !strcmp(setting, "0")) return false;
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(c, &xcb_shm_id);
    if (!ext || !ext->present) return false;
    xcb_shm_query_version_reply_t *v = xcb_shm_query_version_reply(c, xcb_shm_query_version(c), NULL);
    /* MIT-SHM 1.2 lets the server provide a private, anonymous file descriptor. */
    bool ok = v && (v->major_version > 1 || (v->major_version == 1 && v->minor_version >= 2));
    free(v);
    return ok;
}

static void release_segment(tr_x11_image_t *img, xcb_connection_t *c) {
    if (img->segment && !xcb_connection_has_error(c))
        free(xcb_request_check(c, xcb_shm_detach_checked(c, img->segment)));
    if (img->mapping) munmap(img->mapping, img->size);
    img->mapping = NULL;
    img->segment = 0;
    img->size = 0;
}

static bool prepare_segment(tr_x11_image_t *img, xcb_connection_t *c, uint32_t bytes) {
    if (img->mapping && img->size == bytes) return true;
    if (!img->mapping && !supports_shm(c)) return false;
    release_segment(img, c);

    xcb_shm_seg_t id = xcb_generate_id(c);
    if (id == XCB_NONE || id == UINT32_MAX) return false;
    xcb_shm_create_segment_cookie_t req = xcb_shm_create_segment(c, id, bytes, 0);
    xcb_shm_create_segment_reply_t *reply = xcb_shm_create_segment_reply(c, req, NULL);
    if (!reply) return false;
    img->segment = id;
    int *fds = xcb_shm_create_segment_reply_fds(c, reply);
    struct stat st;
    if (fds && reply->nfd == 1 && fstat(fds[0], &st) == 0 && st.st_size >= bytes) {
        void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fds[0], 0);
        if (p != MAP_FAILED) {
            img->mapping = p;
            img->size = bytes;
        }
    }
    /* XCB stores the descriptor array in the reply. The mapping owns no fd. */
    for (int i = 0; fds && i < reply->nfd; ++i) close(fds[i]);
    free(reply);
    return img->mapping != NULL;
}

static bool read_segment(tr_x11_image_t *img, xcb_connection_t *c, xcb_window_t root,
                         const tr_display_t *area, uint32_t bytes) {
    if (!prepare_segment(img, c, bytes)) return false;
    xcb_shm_get_image_cookie_t req = xcb_shm_get_image(c, root, area->x, area->y,
        area->width, area->height, UINT32_MAX, XCB_IMAGE_FORMAT_Z_PIXMAP, img->segment, 0);
    xcb_shm_get_image_reply_t *reply = xcb_shm_get_image_reply(c, req, NULL);
    bool ok = reply && (reply->depth == 24 || reply->depth == 32) && reply->size == bytes;
    free(reply);
    return ok;
}
#endif

uint8_t *tr_x11_image_read(tr_x11_image_t *img, xcb_connection_t *c, xcb_window_t root,
                           const tr_display_t *area) {
    free(img->reply);
    img->reply = NULL;
    /* X11 coordinates are signed 16-bit, sizes unsigned. The plain XCB data
     * length is a signed int, so both transports must fit that limit. */
    if (area->x < 0 || area->x > INT16_MAX || area->y < 0 || area->y > INT16_MAX ||
        area->width <= 0 || area->width > UINT16_MAX || area->height <= 0 ||
        area->height > UINT16_MAX || (int64_t)area->width * area->height > INT_MAX / 4 ||
        xcb_connection_has_error(c) || xcb_get_setup(c)->image_byte_order != XCB_IMAGE_ORDER_LSB_FIRST)
        return NULL;
    int bytes = area->width * area->height * 4;
#ifdef TAILREMOTE_HAS_XCB_SHM
    if (!img->shm_disabled) {
        if (read_segment(img, c, root, area, bytes)) return img->mapping;
        /* If both reads fail during a resize, the rectangle may be stale.
         * Retry a previously available mapping after refreshing the layout. */
        img->shm_disabled = !img->mapping;
        release_segment(img, c);
    }
#endif
    xcb_get_image_cookie_t req = xcb_get_image(c, XCB_IMAGE_FORMAT_Z_PIXMAP, root,
        area->x, area->y, area->width, area->height, UINT32_MAX);
    xcb_get_image_reply_t *reply = xcb_get_image_reply(c, req, NULL);
    if (!reply || (reply->depth != 24 && reply->depth != 32) ||
        xcb_get_image_data_length(reply) != bytes) {
        free(reply);
        return NULL;
    }
    img->shm_disabled = true; /* Plain XCB worked. Avoid repeated failed probes. */
    img->reply = reply;
    return xcb_get_image_data(reply);
}

bool tr_x11_image_uses_shm(const tr_x11_image_t *img) {
    return img->mapping != NULL;
}

void tr_x11_image_destroy(tr_x11_image_t *img, xcb_connection_t *c) {
#ifdef TAILREMOTE_HAS_XCB_SHM
    release_segment(img, c);
#else
    (void)c;
#endif
    free(img->reply);
    *img = (tr_x11_image_t){0};
}
