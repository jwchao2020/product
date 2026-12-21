#pragma once

#include "tr_capture.h"
#include "tr_input.h"
#include <stdatomic.h>

/* Bind before starting capture. Both objects belong to the host session and
 * remain valid until its capture thread has been joined. */
void tr_capture_bind_session(tr_capture_t *cap, tr_input_t *input, atomic_bool *connected);
void tr_capture_set_fps(tr_capture_t *cap, int fps);
