#pragma once
#include "alpr_detector.hpp"
#include "pl_ocr_features.hpp"
#include <array>
#include <string>
#include <vector>

namespace pg {

struct CharPrediction {
    char bestChar = '?';
    float bestProb = 0.0f;
    std::array<float, kOcrNumClasses> probs{};
};

// Runs the quantized int8 neural classifier on one character patch.
CharPrediction classifyCharPatch(const uint8_t *patch, uint32_t w, uint32_t h);

// Validates decoded Polish license plate format and rejects background false positives (fences, repeats).
bool isValidPolishPlateStrict(const std::string &plate);

// Decodes a sequence of segmented character patches into a validated Polish plate string & confidence.
bool recognizePolishPlate(const std::vector<CharPatch> &chars,
                          std::string *outPlate,
                          float *outConf);

} // namespace pg
