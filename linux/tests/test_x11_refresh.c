#include "tr_x11_refresh.h"

#include <stdio.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "FAIL: %s\n", #expr); return 1; } } while (0)

int main(void) {
    RROutput outputs[] = {11, 22, 33};
    XRRMonitorInfo monitor = {.outputs=&outputs[2], .noutput=1};
    XRRModeInfo modes[] = {
        {.id=42, .dotClock=120010000, .hTotal=1000, .vTotal=1000},
        {.id=43, .dotClock=89970000, .hTotal=1000, .vTotal=1000},
    };
    XRRCrtcInfo a = {.mode=43, .outputs=outputs, .noutput=1};
    XRRCrtcInfo b = {.mode=42, .outputs=&outputs[1], .noutput=2};
    XRRCrtcInfo *crtcs[] = {NULL, &a, &b};
    XRRScreenResources res = {.ncrtc=3, .nmode=2, .modes=modes};

    CHECK(tr_x11_refresh_hz(&monitor, &res, crtcs) == 120);
    monitor.outputs = outputs;
    CHECK(tr_x11_refresh_hz(&monitor, &res, crtcs) == 90);
    modes[1].modeFlags = RR_Interlace;
    CHECK(tr_x11_refresh_hz(&monitor, &res, crtcs) == 180);
    modes[1].modeFlags = RR_DoubleScan;
    CHECK(tr_x11_refresh_hz(&monitor, &res, crtcs) == 45);

    monitor.noutput = 3;
    CHECK(tr_x11_refresh_hz(&monitor, &res, crtcs) == 45);
    a.mode = None;
    CHECK(tr_x11_refresh_hz(&monitor, &res, crtcs) == 120);
    modes[0].hTotal = 0;
    CHECK(tr_x11_refresh_hz(&monitor, &res, crtcs) == 60);
    b.mode = 99;
    CHECK(tr_x11_refresh_hz(&monitor, &res, crtcs) == 60);
    b.mode = 43;
    monitor.noutput = 1;
    CHECK(tr_x11_refresh_hz(&monitor, &res, crtcs) == 60);
    CHECK(tr_x11_refresh_hz(&monitor, NULL, NULL) == 60);
    CHECK(tr_x11_refresh_hz(&monitor, &res, NULL) == 60);
    return 0;
}
