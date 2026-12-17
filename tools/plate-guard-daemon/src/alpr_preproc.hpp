#pragma once
#include <cstdint>
#include <vector>

namespace pg {

// Dynamic ALPR frame interval (ms) based on vehicle speed (km/h):
//   <= 15 km/h -> 350 ms (~2.8 fps)
//   16..60 km/h -> 300 ms (~3.3 fps)
//   > 60 km/h -> 250 ms (~4.0 fps)
uint32_t alprIntervalMsForSpeed(double speedKmh);

// Extracts an RGB region of interest [x0..x0+roiW, y0..y0+roiH] from NV12 (yPlane + uvPlane)
// or grayscale-only (uvPlane == nullptr -> replicated RGB).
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
                       std::vector<uint8_t> &outRgb);

// Applies gentle [p3..p97] contrast normalization to a tight RGB plate crop when raw pass fails glare/night.
void stretchPlateCropContrast(const uint8_t *srcRgb,
                              uint32_t w,
                              uint32_t h,
                              std::vector<uint8_t> &outRgb);

} // namespace pg
