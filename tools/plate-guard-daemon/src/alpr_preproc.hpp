#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace pg {

struct RoiFrame {
    uint32_t origX = 0;
    uint32_t origY = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> gray; // tightly packed width * height
};

// Dynamic ALPR frame interval (ms) based on vehicle speed (km/h):
//   <= 15 km/h -> 330 ms (~3.0 fps)
//   16..60 km/h -> 250 ms (~4.0 fps)
//   > 60 km/h -> 200 ms (~5.0 fps)
uint32_t alprIntervalMsForSpeed(double speedKmh);

// Crops center road band from Y plane (skips top sky and bottom hood/bumper).
// Works cleanly on 1280x480, 640x480, or smaller frames.
RoiFrame extractRoadRoi(uint32_t srcW,
                        uint32_t srcH,
                        const uint8_t *yPlane,
                        uint32_t yPitch,
                        const std::string &cameraMode = "front_rear");

// Fast tile-based Contrast Limited Adaptive Histogram Equalization (CLAHE) in-place.
// Essential for dark garages and retroreflective plates hit by headlights at night.
void applyClaheInPlace(uint8_t *gray,
                       uint32_t width,
                       uint32_t height,
                       uint32_t tilesX = 8,
                       uint32_t tilesY = 4,
                       float clipLimit = 3.0f);

// Fast Bradley integral-image adaptive threshold for a cropped plate patch.
// Produces binary mask where 1 = dark character ink, 0 = bright plate background.
void adaptiveThresholdDarkInk(const uint8_t *patch,
                              uint32_t w,
                              uint32_t h,
                              std::vector<uint8_t> &outInkMask,
                              int windowRadius = -1,
                              int contrastPct = 13);

} // namespace pg
