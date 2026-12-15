#include "alpr_preproc.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <string>

namespace pg {

uint32_t alprIntervalMsForSpeed(double speedKmh) {
    if (speedKmh > 60.0) return 200;
    if (speedKmh > 15.0) return 250;
    return 330;
}

RoiFrame extractRoadRoi(uint32_t srcW,
                        uint32_t srcH,
                        const uint8_t *yPlane,
                        uint32_t yPitch,
                        const std::string &cameraMode) {
    RoiFrame roi;
    if (!srcW || !srcH || !yPlane || yPitch < srcW) return roi;

    // For full 1280x480 BMW surround-view stream: skip top ~14% (sky/ceilings)
    // and bottom ~10% (front/rear bumper edge), plus extreme fisheye side edges (~6%).
    uint32_t x0 = (srcW >= 640 && cameraMode != "all_cams") ? (srcW * 6) / 100 : 0;
    uint32_t x1 = (srcW >= 640 && cameraMode != "all_cams") ? (srcW * 94) / 100 : srcW;
    uint32_t y0 = (srcH >= 240) ? (srcH * 14) / 100 : 0;
    uint32_t y1 = (srcH >= 240) ? (srcH * 90) / 100 : srcH;

    // Align width/height down to multiple of 4 for clean integer SIMD/tiling
    uint32_t rw = (x1 > x0) ? ((x1 - x0) & ~3u) : srcW;
    uint32_t rh = (y1 > y0) ? ((y1 - y0) & ~3u) : srcH;
    if (rw < 32) { x0 = 0; rw = srcW; }
    if (rh < 16) { y0 = 0; rh = srcH; }

    roi.origX = x0;
    roi.origY = y0;
    roi.width = rw;
    roi.height = rh;
    roi.gray.resize(static_cast<size_t>(rw) * rh);

    for (uint32_t y = 0; y < rh; y++) {
        const uint8_t *src = yPlane + static_cast<size_t>(y0 + y) * yPitch + x0;
        uint8_t *dst = roi.gray.data() + static_cast<size_t>(y) * rw;
        std::copy(src, src + rw, dst);
    }
    return roi;
}

void applyClaheInPlace(uint8_t *gray,
                       uint32_t width,
                       uint32_t height,
                       uint32_t tilesX,
                       uint32_t tilesY,
                       float clipLimit) {
    if (!gray || width < 16 || height < 8) return;
    tilesX = std::max<uint32_t>(1, std::min<uint32_t>(tilesX, width / 8));
    tilesY = std::max<uint32_t>(1, std::min<uint32_t>(tilesY, height / 4));

    const uint32_t numTiles = tilesX * tilesY;
    std::vector<std::array<uint8_t, 256>> luts(numTiles);

    for (uint32_t ty = 0; ty < tilesY; ty++) {
        const uint32_t yStart = (ty * height) / tilesY;
        const uint32_t yEnd = ((ty + 1) * height) / tilesY;
        for (uint32_t tx = 0; tx < tilesX; tx++) {
            const uint32_t xStart = (tx * width) / tilesX;
            const uint32_t xEnd = ((tx + 1) * width) / tilesX;

            uint32_t hist[256] = {};
            uint32_t totalPx = 0;
            for (uint32_t y = yStart; y < yEnd; y++) {
                const uint8_t *row = gray + static_cast<size_t>(y) * width;
                for (uint32_t x = xStart; x < xEnd; x++) {
                    hist[row[x]]++;
                    totalPx++;
                }
            }
            if (totalPx == 0) continue;

            uint32_t clip = std::max<uint32_t>(
                1, static_cast<uint32_t>(std::lround(clipLimit * (static_cast<double>(totalPx) / 256.0))));
            uint32_t excess = 0;
            for (int b = 0; b < 256; b++) {
                if (hist[b] > clip) {
                    excess += hist[b] - clip;
                    hist[b] = clip;
                }
            }
            const uint32_t avgInc = excess / 256;
            const uint32_t rem = excess % 256;
            for (int b = 0; b < 256; b++) {
                hist[b] += avgInc + (static_cast<uint32_t>(b) < rem ? 1 : 0);
            }

            uint32_t cdf = 0;
            uint32_t cdfMin = 0;
            bool foundMin = false;
            auto &lut = luts[ty * tilesX + tx];
            for (int b = 0; b < 256; b++) {
                cdf += hist[b];
                if (!foundMin && cdf > 0) {
                    cdfMin = cdf;
                    foundMin = true;
                }
                if (totalPx <= cdfMin) {
                    lut[b] = static_cast<uint8_t>(b);
                } else {
                    uint32_t denom = totalPx - cdfMin;
                    uint32_t val = (cdf > cdfMin) ? ((cdf - cdfMin) * 255U + denom / 2U) / denom : 0U;
                    lut[b] = static_cast<uint8_t>(std::min<uint32_t>(255U, val));
                }
            }
        }
    }

    // Tile center coordinates (in fixed-point 1024-scale) for fast bilinear blending
    std::vector<uint32_t> txCenters(tilesX);
    std::vector<uint32_t> tyCenters(tilesY);
    for (uint32_t tx = 0; tx < tilesX; tx++) {
        uint32_t xStart = (tx * width) / tilesX;
        uint32_t xEnd = ((tx + 1) * width) / tilesX;
        txCenters[tx] = (xStart + xEnd) / 2;
    }
    for (uint32_t ty = 0; ty < tilesY; ty++) {
        uint32_t yStart = (ty * height) / tilesY;
        uint32_t yEnd = ((ty + 1) * height) / tilesY;
        tyCenters[ty] = (yStart + yEnd) / 2;
    }

    std::vector<uint16_t> x0Idx(width), x1Idx(width), xAlpha(width);
    for (uint32_t x = 0; x < width; x++) {
        if (tilesX == 1 || x <= txCenters[0]) {
            x0Idx[x] = 0; x1Idx[x] = 0; xAlpha[x] = 0;
        } else if (x >= txCenters[tilesX - 1]) {
            x0Idx[x] = tilesX - 1; x1Idx[x] = tilesX - 1; xAlpha[x] = 0;
        } else {
            uint32_t tx = 0;
            while (tx + 1 < tilesX && x > txCenters[tx + 1]) tx++;
            x0Idx[x] = static_cast<uint16_t>(tx);
            x1Idx[x] = static_cast<uint16_t>(tx + 1);
            uint32_t span = std::max<uint32_t>(1, txCenters[tx + 1] - txCenters[tx]);
            xAlpha[x] = static_cast<uint16_t>(((x - txCenters[tx]) * 256U) / span);
        }
    }

    for (uint32_t y = 0; y < height; y++) {
        uint32_t ty0 = 0, ty1 = 0, ya = 0;
        if (tilesY == 1 || y <= tyCenters[0]) {
            ty0 = 0; ty1 = 0; ya = 0;
        } else if (y >= tyCenters[tilesY - 1]) {
            ty0 = tilesY - 1; ty1 = tilesY - 1; ya = 0;
        } else {
            uint32_t ty = 0;
            while (ty + 1 < tilesY && y > tyCenters[ty + 1]) ty++;
            ty0 = ty;
            ty1 = ty + 1;
            uint32_t span = std::max<uint32_t>(1, tyCenters[ty1] - tyCenters[ty0]);
            ya = ((y - tyCenters[ty0]) * 256U) / span;
        }
        const uint32_t iy = 256U - ya;
        uint8_t *row = gray + static_cast<size_t>(y) * width;
        const auto *lutRow0 = luts.data() + ty0 * tilesX;
        const auto *lutRow1 = luts.data() + ty1 * tilesX;

        for (uint32_t x = 0; x < width; x++) {
            const uint8_t p = row[x];
            const uint32_t xa = xAlpha[x];
            const uint32_t ix = 256U - xa;
            const uint16_t i0 = x0Idx[x];
            const uint16_t i1 = x1Idx[x];

            const uint32_t v00 = lutRow0[i0][p];
            const uint32_t v10 = lutRow0[i1][p];
            const uint32_t v01 = lutRow1[i0][p];
            const uint32_t v11 = lutRow1[i1][p];

            const uint32_t top = v00 * ix + v10 * xa;
            const uint32_t bot = v01 * ix + v11 * xa;
            const uint32_t out = (top * iy + bot * ya + 32768U) >> 16;
            row[x] = static_cast<uint8_t>(std::min<uint32_t>(255U, out));
        }
    }
}

void adaptiveThresholdDarkInk(const uint8_t *patch,
                              uint32_t w,
                              uint32_t h,
                              std::vector<uint8_t> &outInkMask,
                              int windowRadius,
                              int contrastPct) {
    outInkMask.assign(static_cast<size_t>(w) * h, 0);
    if (!patch || w < 4 || h < 4) return;

    int rad = windowRadius;
    if (rad < 2) rad = std::max(4, std::min(18, static_cast<int>(h) / 3));

    const uint32_t iw = w + 1;
    std::vector<uint32_t> integ(static_cast<size_t>(w + 1) * (h + 1), 0);
    for (uint32_t y = 0; y < h; y++) {
        uint32_t rowSum = 0;
        const uint8_t *src = patch + static_cast<size_t>(y) * w;
        uint32_t *cur = integ.data() + static_cast<size_t>(y + 1) * iw;
        const uint32_t *prev = integ.data() + static_cast<size_t>(y) * iw;
        for (uint32_t x = 0; x < w; x++) {
            rowSum += src[x];
            cur[x + 1] = prev[x + 1] + rowSum;
        }
    }

    const uint32_t factor = static_cast<uint32_t>(std::max(50, std::min(98, 100 - contrastPct)));
    for (uint32_t y = 0; y < h; y++) {
        int y0 = std::max(0, static_cast<int>(y) - rad);
        int y1 = std::min<int>(static_cast<int>(h) - 1, static_cast<int>(y) + rad);
        const uint32_t *r0 = integ.data() + static_cast<size_t>(y0) * iw;
        const uint32_t *r1 = integ.data() + static_cast<size_t>(y1 + 1) * iw;
        const uint8_t *src = patch + static_cast<size_t>(y) * w;
        uint8_t *dst = outInkMask.data() + static_cast<size_t>(y) * w;

        for (uint32_t x = 0; x < w; x++) {
            int x0 = std::max(0, static_cast<int>(x) - rad);
            int x1 = std::min<int>(static_cast<int>(w) - 1, static_cast<int>(x) + rad);
            uint32_t cnt = static_cast<uint32_t>((x1 - x0 + 1) * (y1 - y0 + 1));
            uint32_t sum = r1[x1 + 1] - r1[x0] - r0[x1 + 1] + r0[x0];
            if (static_cast<uint64_t>(src[x]) * cnt * 100ULL < static_cast<uint64_t>(sum) * factor) {
                dst[x] = 1;
            }
        }
    }
}

} // namespace pg
