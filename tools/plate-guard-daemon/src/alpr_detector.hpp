#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ncnn {
class Net;
}

namespace pg {

struct PlateBox {
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t w = 0;
    uint32_t h = 0;
    float score = 0.0f;
};

struct PlateDetection {
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t w = 0;
    uint32_t h = 0;
    std::string plate;
    float detScore = 0.0f;
    float ocrMinCharConf = 0.0f;
    float ocrAvgConf = 0.0f;
};

struct AlprFrameResult {
    bool detPassed = false;
    bool ocrValid = false;
    PlateDetection detection;
    uint32_t detRejected = 0;
    uint32_t ocrRejected = 0;
    double detMs = 0.0;
    double ocrMs = 0.0;
    uint32_t srcW = 0;
    uint32_t srcH = 0;
    uint32_t roiX = 0;
    uint32_t roiY = 0;
    uint32_t roiW = 0;
    uint32_t roiH = 0;
};

// Validates Polish / EU plate text after OCR decoding (no Q; valid 5..8 char PL/EU structures).
bool isValidPolishPlateStrict(const std::string &plate);

// 2-stage NCNN neural ALPR pipeline:
//   Stage A: YOLOv9-t 384 license_plate detector (score >= 0.70, aspect 3.5..5.5, width >= 75 px in 1280x480)
//   Stage B: CCT-XS ReLU v1 plate OCR (min per-character confidence >= 0.80)
class AlprEngine {
public:
    static constexpr float kDetScoreThreshold = 0.70f;
    static constexpr float kDetCandidateFloor = 0.25f;
    static constexpr float kAspectMin = 3.5f;
    static constexpr float kAspectMax = 5.5f;
    static constexpr float kMinWidth1280 = 75.0f;
    static constexpr float kOcrMinCharConf = 0.80f;

    AlprEngine();
    ~AlprEngine();

    AlprEngine(const AlprEngine &) = delete;
    AlprEngine &operator=(const AlprEngine &) = delete;

    bool loadModels(const std::string &modelsDir, std::string *err = nullptr);
    bool ready() const { return ready_; }
    const std::string &modelsDir() const { return modelsDir_; }

    // Runs Stage A + (if detected) Stage B on full NV12 or Y frame.
    AlprFrameResult processFrame(uint32_t srcW,
                                 uint32_t srcH,
                                 const uint8_t *yPlane,
                                 uint32_t yPitch,
                                 const uint8_t *uvPlane,
                                 uint32_t uvPitch,
                                 const std::string &camTag);

    // Direct Stage B OCR helper on an RGB plate crop (primarily for unit tests).
    bool recognizePlateCropRgb(const uint8_t *rgb,
                               uint32_t w,
                               uint32_t h,
                               std::string *outPlate,
                               float *outMinConf,
                               float *outAvgConf);

private:
    std::unique_ptr<ncnn::Net> yoloNet_;
    std::unique_ptr<ncnn::Net> ocrNet_;
    bool ready_ = false;
    std::string modelsDir_;

    uint64_t scanStep_ = 0;
    uint32_t frontPinX_ = 0;
    uint64_t frontPinAtMs_ = 0;
    uint32_t rearPinX_ = 0;
    uint64_t rearPinAtMs_ = 0;

    bool decodeOcrRgbMat(const uint8_t *rgb,
                         uint32_t w,
                         uint32_t h,
                         std::string *outPlate,
                         float *outMinConf,
                         float *outAvgConf);
};

// Enforces N consecutive identical OCR readings within an adaptive time window (>= 1500 ms).
class TemporalPlateFilter {
public:
    static constexpr int kDefaultRequiredStreak = 3;
    static constexpr int64_t kMinWindowMs = 1500;

    void setRequiredStreak(int n);
    int requiredStreak() const { return requiredStreak_; }
    void reset();
    bool observe(const std::string &cam,
                 int64_t nowMs,
                 bool ocrValid,
                 const std::string &plate,
                 int *outStreak = nullptr,
                 int64_t windowMs = kMinWindowMs);

    const std::string &streakPlate() const { return streakPlate_; }
    int streakCount() const { return streakCount_; }

private:
    std::string streakPlate_;
    std::string streakCam_;
    int streakCount_ = 0;
    int64_t streakStartMs_ = 0;
    int requiredStreak_ = kDefaultRequiredStreak;
};

} // namespace pg
