#pragma once
#include "tr_capture.h"
#include "tr_input.h"

#ifdef TAILREMOTE_HAS_X11
bool tr_x11_active(void);
int tr_x11_displays(tr_display_t *out, int max_out);
void *tr_x11_capture(void *arg);
bool tr_x11_input_open(tr_input_t *in);
void tr_x11_input_close(tr_input_t *in);
void tr_x11_output(tr_input_t *in, const char *id);
void tr_x11_move(tr_input_t *in, double x, double y);
void tr_x11_button(tr_input_t *in, unsigned button, bool down);
void tr_x11_wheel(tr_input_t *in, double dx, double dy);
void tr_x11_key(tr_input_t *in, unsigned evdev, bool down, uint8_t mods);
void tr_x11_release(tr_input_t *in);
#endif
