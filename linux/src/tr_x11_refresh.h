#pragma once

#include <X11/extensions/Xrandr.h>
#include <limits.h>
#include <stdbool.h>

static inline bool tr_x11_matches_crtc(const XRRMonitorInfo *monitor, const XRRCrtcInfo *crtc) {
    for (int i = 0; i < monitor->noutput; ++i)
        for (int j = 0; j < crtc->noutput; ++j)
            if (monitor->outputs[i] == crtc->outputs[j]) return true;
    return false;
}

static inline int tr_x11_refresh_hz(const XRRMonitorInfo *monitor,
                                    const XRRScreenResources *res, XRRCrtcInfo *const *crtcs) {
    if (!res || !crtcs) return 60;
    int rate = 0;
    for (int i = 0; i < res->ncrtc; ++i) {
        const XRRCrtcInfo *crtc = crtcs[i];
        if (!crtc || !crtc->mode || !tr_x11_matches_crtc(monitor, crtc)) continue;
        for (int j = 0; j < res->nmode; ++j) {
            const XRRModeInfo *mode = &res->modes[j];
            if (mode->id != crtc->mode) continue;
            if (!mode->hTotal || !mode->vTotal || !mode->dotClock) break;
            double hz = (double)mode->dotClock / mode->hTotal / mode->vTotal;
            if (mode->modeFlags & RR_Interlace) hz *= 2;
            if (mode->modeFlags & RR_DoubleScan) hz /= 2;
            /* A logical monitor may span outputs with different refresh rates. */
            if (hz >= 0.5 && hz <= INT_MAX && (!rate || hz < rate)) rate = (int)(hz + 0.5);
            break;
        }
    }
    return rate ? rate : 60;
}
