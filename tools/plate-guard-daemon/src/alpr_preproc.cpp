#include "alpr_preproc.hpp"
#include <algorithm>
#include <array>

namespace pg {

uint32_t alprIntervalMsForSpeed(double speedKmh) {
    if (speedKmh > 60.0) return 250;
    if (speedKmh > 15.0) return 300;
    return 350;
}

namespace {

inline uint8_t clampU8(int v) {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

} // namespace

void extractNv12RoiRgb(uint32_t srcW,
                       uint32_t srcH,
                       const uint8_t *yPlane,
                       uint32_t yPitch,
                       const uint8_t *uvPlane,
                       uint32_t uvPitch,
                       uint32_t x0,
                       uint32_t y0,
                       uint32_t roiW,
                       uint32_t roiH,
                       std::vector<uint8_t> &outRgb) {
    outRgb.clear();
    if (!yPlane || !srcW || !srcH || x0 + roiW > srcW || y0 + roiH > srcH || roiW == 0 || roiH == 0) {
        return;
    }
    outRgb.resize(static_cast<size_t>(roiW) * roiH * 3);

    if (!uvPlane || uvPitch == 0) {
        for (uint32_t dy = 0; dy < roiH; dy++) {
            const uint8_t *yRow = yPlane + static_cast<size_t>(y0 + dy) * yPitch + x0;
            uint8_t *dst = outRgb.data() + static_cast<size_t>(dy) * roiW * 3;
            for (uint32_t dx = 0; dx < roiW; dx++) {
                uint8_t yv = yRow[dx];
                dst[3 * dx + 0] = yv;
                dst[3 * dx + 1] = yv;
                dst[3 * dx + 2] = yv;
            }
        }
        return;
    }

    // BT.601 studio-to-full conversion for NV12 (interleaved U, V per 2x2 luma block)
    for (uint32_t dy = 0; dy < roiH; dy++) {
        uint32_t sy = y0 + dy;
        const uint8_t *yRow = yPlane + static_cast<size_t>(sy) * yPitch + x0;
        const uint8_t *uvRow = uvPlane + static_cast<size_t>(sy >> 1) * uvPitch;
        uint8_t *dst = outRgb.data() + static_cast<size_t>(dy) * roiW * 3;
        for (uint32_t dx = 0; dx < roiW; dx++) {
            uint32_t sx = x0 + dx;
            uint32_t uvIdx = (sx & ~1u);
            int yv = static_cast<int>(yRow[dx]) - 16;
            int u = static_cast<int>(uvRow[uvIdx]) - 128;
            int v = static_cast<int>(uvRow[uvIdx + 1]) - 128;
            if (yv < 0) yv = 0;
            int yScaled = 298 * yv;
            dst[3 * dx + 0] = clampU8((yScaled + 409 * v + 128) >> 8);
            dst[3 * dx + 1] = clampU8((yScaled - 100 * u - 208 * v + 128) >> 8);
            dst[3 * dx + 2] = clampU8((yScaled + 516 * u + 128) >> 8);
        }
    }
}

void stretchPlateCropContrast(const uint8_t *srcRgb,
                              uint32_t w,
                              uint32_t h,
                              std::vector<uint8_t> &outRgb) {
    outRgb.clear();
    if (!srcRgb || w == 0 || h == 0) return;
    const size_t nPx = static_cast<size_t>(w) * h;
    std::array<uint32_t, 256> hist{};
    for (size_t i = 0; i < nPx; i++) {
        uint32_t lum = (77u * srcRgb[3 * i] + 150u * srcRgb[3 * i + 1] + 29u * srcRgb[3 * i + 2]) >> 8;
        hist[lum]++;
    }
    uint32_t loTarget = std::max<uint32_t>(1, static_cast<uint32_t>(nPx * 3 / 100));
    uint32_t hiTarget = std::max<uint32_t>(1, static_cast<uint32_t>(nPx * 97 / 100));
    uint32_t acc = 0;
    int pLo = 0, pHi = 255;
    bool gotLo = false;
    for (int v = 0; v < 256; v++) {
        acc += hist[v];
        if (!gotLo && acc >= loTarget) { pLo = v; gotLo = true; }
        if (acc >= hiTarget) { pHi = v; break; }
    }
    int span = std::max(24, pHi - pLo);
    outRgb.resize(nPx * 3);
    for (size_t i = 0; i < nPx * 3; i++) {
        int val = ((static_cast<int>(srcRgb[i]) - pLo) * 255) / span;
        outRgb[i] = clampU8(val);
    }
}

} // namespace pg
