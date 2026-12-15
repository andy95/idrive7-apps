#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace pg {

struct PlateBox {
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t w = 0;
    uint32_t h = 0;
    float score = 0.0f;
};

struct CharPatch {
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t w = 0;
    uint32_t h = 0;
    std::vector<uint8_t> gray; // w * h grayscale patch from ROI
};

struct PlateDetection {
    uint32_t x = 0; // full-frame coordinates
    uint32_t y = 0;
    uint32_t w = 0;
    uint32_t h = 0;
    std::string plate;
    float confidence = 0.0f;
    float detectorScore = 0.0f;
};

// Locate up to maxCandidates rectangular EU/PL plate candidate boxes inside ROI grayscale image.
std::vector<PlateBox> findPlateCandidates(const uint8_t *roiGray,
                                          uint32_t roiW,
                                          uint32_t roiH,
                                          size_t maxCandidates = 8);

// Adaptively binarize candidate crop, refine plate borders, and extract segmented character patches.
bool segmentPlateCharacters(const uint8_t *roiGray,
                            uint32_t roiW,
                            uint32_t roiH,
                            const PlateBox &cand,
                            PlateBox *outTightBox,
                            std::vector<CharPatch> *outChars);

// Run full ROI ALPR detection + PL grammar OCR and return best reading (if any passes threshold).
bool runAlprOnFrame(uint32_t srcW,
                    uint32_t srcH,
                    const uint8_t *yPlane,
                    uint32_t yPitch,
                    const std::string &cameraMode,
                    PlateDetection *outBest);

} // namespace pg
