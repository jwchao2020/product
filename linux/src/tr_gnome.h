#pragma once
#include "tr_capture.h"
#include "tr_input.h"
#include <stdatomic.h>

#ifdef TAILREMOTE_HAS_GNOME
bool tr_gnome_active(void);
int tr_gnome_displays(tr_display_t *out, int max);
void tr_gnome_bind(tr_capture_t *cap, tr_input_t *in, atomic_bool *connected);
void *tr_gnome_capture(void *arg);
void tr_gnome_move(tr_input_t *in, double x, double y);
void tr_gnome_button(tr_input_t *in, unsigned index, unsigned code, bool down);
void tr_gnome_wheel(tr_input_t *in, double dx, double dy);
void tr_gnome_key(tr_input_t *in, unsigned code, bool down);
void tr_gnome_release(tr_input_t *in);
void tr_pipewire_init(void);
#else
static inline bool tr_gnome_active(void) { return false; }
#endif
