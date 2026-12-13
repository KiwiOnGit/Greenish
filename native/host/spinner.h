// Shutdown spinner: the iOS activity wheel a real iPhone shows centred on black while iOS powers off or restarts.
// iOS 6 userland never draws it (backboardd exits first; the device draws it below userland), so the host draws it
// itself. Header-only, no host deps: every host gets it through Display::present().
// 20 pt across (40 px at 2x): 12 rounded blades, 1.6 pt wide, tips 4 and 10 pt from the middle. White on black;
// the leading blade is full white and the ones behind it fade evenly to ~10%, one blade clockwise per step.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace host {

constexpr int kSpinnerBlades = 12;
constexpr int kSpinnerStepMs = 1000 / kSpinnerBlades;   // one turn a second, one blade per step

// Draw step `step` of the wheel into a w x h 0xAARRGGBB frame (stride w), black background. scale: pixels per point.
inline void draw_spinner(uint32_t* px, int w, int h, int step, float scale) {
    std::fill(px, px + (size_t)w * h, 0xff000000u);
    const float s = scale > 0 ? scale : 1;
    // A blade is a capsule: half width 0.8 pt, round tips at 4 and 10 pt out, so its axis runs 4.8 to 9.2 pt.
    const float hw = 0.8f * s, r0 = 4.8f * s, r1 = 9.2f * s;
    const float cx = w * 0.5f, cy = h * 0.5f;
    const int lead = ((step % kSpinnerBlades) + kSpinnerBlades) % kSpinnerBlades;
    float sx[kSpinnerBlades], sy[kSpinnerBlades], op[kSpinnerBlades];
    for (int i = 0; i < kSpinnerBlades; i++) {
        float a = i * (float)(2 * M_PI / kSpinnerBlades);   // blade 0 at 12 o'clock, clockwise
        sx[i] = std::sin(a);
        sy[i] = -std::cos(a);
        int behind = (lead - i + kSpinnerBlades) % kSpinnerBlades;   // 0 = leading blade
        op[i] = 1.0f - behind * (0.9f / (kSpinnerBlades - 1));       // 1.0 down to 0.1
    }
    const float R = r1 + hw + 2;
    const int x0 = std::max(0, (int)(cx - R)), x1 = std::min(w - 1, (int)(cx + R));
    const int y0 = std::max(0, (int)(cy - R)), y1 = std::min(h - 1, (int)(cy + R));
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++) {
            float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
            float v = 0;
            for (int i = 0; i < kSpinnerBlades; i++) {
                float u = std::clamp(dx * sx[i] + dy * sy[i], r0, r1);   // nearest point on the blade's axis
                float ex = dx - u * sx[i], ey = dy - u * sy[i];
                float cov = std::clamp(hw + 0.5f - std::sqrt(ex * ex + ey * ey), 0.0f, 1.0f);
                v = std::max(v, cov * op[i]);   // blades never overlap
            }
            if (v > 0) {
                uint32_t g = (uint32_t)std::lround(v * 255);
                px[(size_t)y * w + x] = 0xff000000u | g << 16 | g << 8 | g;
            }
        }
}

}  // namespace host
