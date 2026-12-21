#pragma once

#include "tr_capture_fit.h"

/* Ordered from native to most constrained. Each bitrate is the lower edge of
 * that level. Zero dimensions let the negotiated decoder limits decide. */
typedef struct {
    uint32_t min_bps, long_edge, short_edge;
    int fps;
} tr_quality_level_t;

static const tr_quality_level_t tr_quality_levels[] = {
    {14000000u,    0,    0, 120},
    { 6000000u, 2560, 1440,  60},
    { 3500000u, 1920, 1080,  30},
    { 1500000u, 1280,  720,  30},
    {       0u,  960,  540,  20},
};

typedef struct {
    unsigned level;
    unsigned pending;
    int direction;
    uint64_t since_ms;
    bool disabled;
    bool has_feedback;
} tr_stream_quality_t;

static inline unsigned tr_quality_for_rate(uint32_t bps) {
    unsigned i = 0;
    while (bps < tr_quality_levels[i].min_bps) ++i;
    return i;
}

/* A user limit applies immediately. Removing it should not override known
 * congestion. Without any feedback yet, the limit is our only constraint. */
static inline void tr_quality_limit(tr_stream_quality_t *q, uint32_t max_bps) {
    unsigned level = q->disabled || !max_bps ? 0 : tr_quality_for_rate(max_bps);
    if (!q->has_feedback || level > q->level) q->level = level;
    q->direction = 0;
}

/* Use the last WebRTC bandwidth estimate, never the measured bytes/sec of
 * an idle desktop. Tick on video frames even if the estimate hasn't changed. */
static inline bool tr_quality_update(tr_stream_quality_t *q, uint32_t bps, uint64_t now_ms) {
    if (q->disabled || !q->has_feedback || !bps) return false;
    unsigned desired = tr_quality_for_rate(bps);
    int direction = 0;
    if (desired > q->level) {
        direction = 1;
    } else if (desired < q->level) {
        uint32_t threshold = tr_quality_levels[q->level - 1].min_bps;
        if (bps >= threshold + threshold / 5) direction = -1;
    }
    if (direction != q->direction || now_ms < q->since_ms) {
        q->direction = direction;
        q->since_ms = now_ms;
        q->pending = desired;
    } else if (direction > 0 && desired < q->pending) {
        /* Only cross thresholds that were low for the full interval. */
        q->pending = desired;
    }
    if (!direction || now_ms - q->since_ms < (direction > 0 ? 1500u : 5000u)) return false;
    q->level = direction > 0 ? q->pending : q->level - 1;
    q->direction = 0;
    return true;
}

static inline int tr_quality_fps(const tr_stream_quality_t *q, int requested) {
    int cap = tr_quality_levels[q->level].fps;
    if (requested <= 0) requested = 60;
    return requested < cap ? requested : cap;
}

static inline void tr_quality_fit(const tr_stream_quality_t *q, uint32_t w, uint32_t h,
                                  int fps, const tr_capture_limits_t *limits,
                                  uint32_t max_w, uint32_t max_h,
                                  uint32_t *out_w, uint32_t *out_h) {
    const tr_quality_level_t *level = &tr_quality_levels[q->level];
    uint32_t cap_w = w >= h ? level->long_edge : level->short_edge;
    uint32_t cap_h = w >= h ? level->short_edge : level->long_edge;
    if (cap_w && (!max_w || cap_w < max_w)) max_w = cap_w;
    if (cap_h && (!max_h || cap_h < max_h)) max_h = cap_h;
    tr_capture_fit_size(w, h, fps, limits, max_w, max_h, out_w, out_h);
}
