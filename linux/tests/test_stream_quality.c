#include "../src/host/tr_stream_quality.h"

#include <stdio.h>
#include <stdlib.h>

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); exit(1); \
} } while (0)

static void check_size(const tr_stream_quality_t *q, int fps, uint32_t width, uint32_t height) {
    tr_capture_limits_t limits = tr_capture_fit_resolve_hevc(NULL, 186);
    uint32_t w, h;
    CHECK(tr_quality_fps(q, 120) == fps);
    CHECK(tr_quality_fps(q, 30) <= 30);
    tr_quality_fit(q, 3840, 2160, fps, &limits, 0, 0, &w, &h);
    CHECK(w == width && h == height);
    tr_quality_fit(q, 2160, 3840, fps, &limits, 0, 0, &w, &h);
    CHECK(w == height && h == width);
    tr_quality_fit(q, 3840, 2160, fps, &limits, 640, 360, &w, &h);
    CHECK(w == 640 && h == 360);
    tr_quality_fit(q, 448, 252, fps, &limits, 0, 0, &w, &h);
    CHECK(w == 448 && h == 252);
    limits = tr_capture_fit_resolve_h264("64001f");
    tr_quality_fit(q, 3840, 2160, fps, &limits, 0, 0, &w, &h);
    int64_t blocks = ((w + 15) / 16) * ((h + 15) / 16);
    CHECK(blocks <= limits.max_blocks_per_frame && blocks * fps <= limits.max_blocks_per_second);
}

int main(void) {
    tr_stream_quality_t q = {0};
    /* No feedback on a quiet screen. Neither the startup rate nor zero counts. */
    CHECK(!tr_quality_update(&q, 12000000, 0));
    CHECK(!tr_quality_update(&q, 12000000, 60000));
    q.has_feedback = true;
    CHECK(!tr_quality_update(&q, 0, 61000));
    CHECK(!tr_quality_update(&q, 900000, 62000));
    CHECK(!tr_quality_update(&q, 18000000, 63499));
    check_size(&q, 120, 3840, 2160);

    /* The last, more severe drop was too brief to justify going to 540p. */
    CHECK(!tr_quality_update(&q, 2500000, 64000));
    CHECK(!tr_quality_update(&q, 2500000, 65499));
    CHECK(tr_quality_update(&q, 900000, 65500));
    check_size(&q, 30, 1280, 720);
    CHECK(!tr_quality_update(&q, 900000, 66000));
    CHECK(tr_quality_update(&q, 900000, 67500));
    check_size(&q, 20, 960, 540);

    /* Hysteresis around 1.5 Mbps. A brief recovery restarts the timer. */
    CHECK(!tr_quality_update(&q, 1700000, 68000));
    CHECK(!tr_quality_update(&q, 1700000, 76000));
    CHECK(!tr_quality_update(&q, 20000000, 77000));
    CHECK(!tr_quality_update(&q, 1600000, 81999));
    check_size(&q, 20, 960, 540);
    for (int step = 0; step < 4; ++step) {
        uint64_t now = 82000 + step * 5100;
        CHECK(!tr_quality_update(&q, 20000000, now));
        CHECK(!tr_quality_update(&q, 20000000, now + 4999));
        CHECK(tr_quality_update(&q, 20000000, now + 5000));
        CHECK(q.level == 3u - (unsigned)step);
        if (step == 1) check_size(&q, 30, 1920, 1080);
        if (step == 2) check_size(&q, 60, 2560, 1440);
    }
    check_size(&q, 120, 3840, 2160);

    tr_quality_limit(&q, 3000000);
    check_size(&q, 30, 1280, 720);
    tr_quality_limit(&q, 50000000);
    CHECK(!tr_quality_update(&q, 3000000, 120000));
    check_size(&q, 30, 1280, 720);
    q = (tr_stream_quality_t){.disabled = true, .has_feedback = true};
    tr_quality_limit(&q, 3000000);
    CHECK(!tr_quality_update(&q, 800000, 1));
    CHECK(!tr_quality_update(&q, 800000, 10000));
    CHECK(tr_quality_fps(&q, 30) == 30);
    check_size(&q, 120, 3840, 2160);
    return 0;
}
