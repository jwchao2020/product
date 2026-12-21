#pragma once

#include "tr_capture.h"
#include <xcb/xcb.h>

/* Zero-initialize one image per capture connection. Destroy before disconnect. */
typedef struct {
    xcb_get_image_reply_t *reply;
    uint8_t *mapping;
    size_t size;
    uint32_t segment;
    bool shm_disabled;
} tr_x11_image_t;

/* The writable XRGB8888 pixels remain valid until the next read or destroy. */
uint8_t *tr_x11_image_read(tr_x11_image_t *img, xcb_connection_t *c, xcb_window_t root,
                           const tr_display_t *area);
bool tr_x11_image_uses_shm(const tr_x11_image_t *img);
void tr_x11_image_destroy(tr_x11_image_t *img, xcb_connection_t *c);
