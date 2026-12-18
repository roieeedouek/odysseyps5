#pragma once
#include <math.h>

// Pure render-size calculation for temporal upscalers (DLSS, FSR 2/3.1/4, XeSS).
// - Native AA / DLAA (scale >= 0.999): exact display size (no 60-line snap that would shrink 1280x800 or exceed 2560x1600).
// - Upscaling modes (Quality 66.7%, Balanced 58.8%, Performance 50%, XeSS 58.8%/50%/43.5%):
//   snap height to `snap_h` (default 60 lines = 1/15 of Switch's 900p, preserving Cap Kingdom mist division),
//   clamped strictly below vh, then derive width from the same effective scale (rh / vh) snapped to 16 px
//   (clamped strictly below vw) so pixel aspect ratio stays uniform 1:1.
static inline void temporal_render_size_calc(double vw, double vh, double scale, double snap_h,
                                             double *rw, double *rh) {
    if (scale >= 0.999) {
        *rw = fmax(16.0, floor(vw + 0.5));
        *rh = fmax(16.0, floor(vh + 0.5));
        return;
    }
    if (snap_h < 2.0) snap_h = 2.0;
    double h = floor(vh * scale / snap_h + 0.5) * snap_h;
    double max_h = floor((vh - 1.0) / snap_h) * snap_h;
    if (max_h >= snap_h) {
        if (h < snap_h) h = snap_h;
        if (h > max_h) h = max_h;
    } else {
        h = fmax(16.0, floor(vh * scale / 2.0) * 2.0);
        if (h >= vh) h = fmax(16.0, floor(vh) - 2.0);
    }
    double eff = vh > 0 ? h / vh : scale;
    double w = floor(vw * eff / 16.0 + 0.5) * 16.0;
    double max_w = floor((vw - 1.0) / 16.0) * 16.0;
    if (max_w >= 16.0) {
        if (w < 16.0) w = 16.0;
        if (w > max_w) w = max_w;
    } else {
        w = fmax(16.0, floor(vw * eff / 2.0) * 2.0);
        if (w >= vw) w = fmax(16.0, floor(vw) - 2.0);
    }
    *rw = w;
    *rh = h;
}
