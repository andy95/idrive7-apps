#include "alpr_detector.hpp"
#include "alpr_preproc.hpp"

#include <ncnn/net.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

namespace pg {

namespace {

uint64_t steadyNowMs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

inline bool isLetter(char c) {
    return c >= 'A' && c <= 'Z';
}

inline bool isDigit(char c) {
    return c >= '0' && c <= '9';
}

int countDigitsInRange(const std::string &s, size_t start, size_t end) {
    int d = 0;
    for (size_t i = start; i < end && i < s.size(); i++) {
        if (isDigit(s[i])) d++;
    }
    return d;
}

float boxIou(const PlateBox &a, const PlateBox &b) {
    uint32_t ix0 = std::max(a.x, b.x);
    uint32_t iy0 = std::max(a.y, b.y);
    uint32_t ix1 = std::min(a.x + a.w, b.x + b.w);
    uint32_t iy1 = std::min(a.y + a.h, b.y + b.h);
    if (ix1 <= ix0 || iy1 <= iy0) return 0.0f;
    float inter = static_cast<float>(ix1 - ix0) * static_cast<float>(iy1 - iy0);
    float uni = static_cast<float>(a.w * a.h + b.w * b.h) - inter;
    return uni > 0.0f ? (inter / uni) : 0.0f;
}

std::vector<PlateBox> applyNms(std::vector<PlateBox> boxes, float iouThresh) {
    std::sort(boxes.begin(), boxes.end(), [](const PlateBox &a, const PlateBox &b) {
        return a.score > b.score;
    });
    std::vector<PlateBox> kept;
    for (const auto &b : boxes) {
        bool overlap = false;
        for (const auto &k : kept) {
            if (boxIou(b, k) > iouThresh) {
                overlap = true;
                break;
            }
        }
        if (!overlap) kept.push_back(b);
    }
    return kept;
}

} // namespace

bool isValidPolishPlateStrict(const std::string &plate) {
    const size_t n = plate.size();
    if (n < 5 || n > 8) return false;
    if (!isLetter(plate[0])) return false;

    int digits = 0;
    int letters = 0;
    int run = 1;
    int maxRun = 1;
    for (size_t i = 0; i < n; i++) {
        char c = plate[i];
        // Polish license plates use A-Z (excluding Q) and 0-9; allow all non-Q letters including A, X, I, J, M, V, Y, H, U.
        if (c == 'Q') return false;
        if (isDigit(c)) digits++;
        else if (isLetter(c)) letters++;
        else return false;

        if (i > 0 && c == plate[i - 1]) {
            run++;
            maxRun = std::max(maxRun, run);
        } else {
            run = 1;
        }
    }
    if (maxRun >= 5 || letters < 1 || digits < 1) return false;

    if (n == 8) {
        // 8-char PL plates: 3-letter county code [A-Z]{3} + 5-char series starting with digit & >= 2 digits (e.g. WPR12345, WWL1234A, WPI1A234)
        if (!isLetter(plate[0]) || !isLetter(plate[1]) || !isLetter(plate[2])) return false;
        if (!isDigit(plate[3])) return false;
        return countDigitsInRange(plate, 3, 8) >= 2;
    }

    if (n == 7) {
        // 1) Diplomatic W + 6 digits (e.g. W012345)
        if (plate[0] == 'W' && countDigitsInRange(plate, 1, 7) == 6) return true;
        // 2) Standard 2-letter [A-Z]{2} + 5 chars (min 2 digits in series; covers WA3911L, AA12345, XA12345, AD799KB)
        //    or 3-letter [A-Z]{3} + 4 chars (min 2 digits in series; covers WPR5190, HPL1234, UAB1234)
        if (isLetter(plate[0]) && isLetter(plate[1])) {
            if (isLetter(plate[2])) {
                return countDigitsInRange(plate, 3, 7) >= 2;
            }
            return countDigitsInRange(plate, 2, 7) >= 2;
        }
        // 3) Personalized 7-char: [A-Z][0-9][A-Z]{2,5}[0-9]{0,2} (voivodeship letter + digit + word)
        if (isLetter(plate[0]) && isDigit(plate[1]) && isLetter(plate[2]) && isLetter(plate[3])) {
            return letters >= 3;
        }
        return false;
    }

    // 5..6 chars: short standard / temporary / personalized / vintage plates (e.g. KRW301, WA123A, W1CAR)
    if (isLetter(plate[0]) && isLetter(plate[1])) {
        size_t bodyStart = isLetter(plate[2]) ? 3 : 2;
        return countDigitsInRange(plate, bodyStart, n) >= 2;
    }
    // Short personalized [A-Z][0-9][A-Z]{2,4}
    if (isLetter(plate[0]) && isDigit(plate[1]) && isLetter(plate[2])) {
        return letters >= 3;
    }
    return false;
}

AlprEngine::AlprEngine()
    : yoloNet_(new ncnn::Net()), ocrNet_(new ncnn::Net()) {
    yoloNet_->opt.use_vulkan_compute = false;
    yoloNet_->opt.num_threads = 2;
    yoloNet_->opt.use_packing_layout = true;
    yoloNet_->opt.use_fp16_packed = false;
    yoloNet_->opt.use_fp16_storage = false;

    ocrNet_->opt.use_vulkan_compute = false;
    ocrNet_->opt.num_threads = 2;
    ocrNet_->opt.use_packing_layout = true;
    ocrNet_->opt.use_fp16_packed = false;
    ocrNet_->opt.use_fp16_storage = false;
}

AlprEngine::~AlprEngine() = default;

bool AlprEngine::loadModels(const std::string &modelsDir, std::string *err) {
    ready_ = false;
    modelsDir_ = modelsDir;
    if (modelsDir_.empty()) {
        if (err) *err = "modelsDir empty";
        return false;
    }

    const std::string sep = (modelsDir_.back() == '/') ? "" : "/";
    const std::string yParam = modelsDir_ + sep + "yolo_v9_t_384.ncnn.param";
    const std::string yBin = modelsDir_ + sep + "yolo_v9_t_384.ncnn.bin";
    const std::string oParam = modelsDir_ + sep + "cct_xs_relu_v1.ncnn.param";
    const std::string oBin = modelsDir_ + sep + "cct_xs_relu_v1.ncnn.bin";

    yoloNet_->clear();
    ocrNet_->clear();

    if (yoloNet_->load_param(yParam.c_str()) != 0 || yoloNet_->load_model(yBin.c_str()) != 0) {
        if (err) *err = "failed to load YOLO detector: " + yParam;
        return false;
    }
    if (ocrNet_->load_param(oParam.c_str()) != 0 || ocrNet_->load_model(oBin.c_str()) != 0) {
        if (err) *err = "failed to load CCT OCR: " + oParam;
        return false;
    }

    ready_ = true;
    return true;
}

bool AlprEngine::decodeOcrRgbMat(const uint8_t *rgb,
                                 uint32_t w,
                                 uint32_t h,
                                 std::string *outPlate,
                                 float *outMinConf,
                                 float *outAvgConf) {
    if (!ready_ || !rgb || w < 16 || h < 8) return false;

    ncnn::Mat in = ncnn::Mat::from_pixels_resize(
        rgb, ncnn::Mat::PIXEL_RGB, static_cast<int>(w), static_cast<int>(h), 128, 64);
    const float norm[3] = { 1.0f / 255.0f, 1.0f / 255.0f, 1.0f / 255.0f };
    in.substract_mean_normalize(nullptr, norm);

    ncnn::Extractor ex = ocrNet_->create_extractor();
    if (ex.input("in0", in) != 0) return false;
    ncnn::Mat out;
    if (ex.extract("out0", out) != 0 || out.w < 37 || out.h < 5) return false;

    static constexpr const char *kAlphabet = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ_";
    std::string raw;
    std::vector<float> slotProbs;
    slotProbs.reserve(static_cast<size_t>(out.h));

    for (int r = 0; r < out.h; r++) {
        const float *row = out.row(r);
        int best = 0;
        float bestP = row[0];
        for (int k = 1; k < 37; k++) {
            if (row[k] > bestP) {
                bestP = row[k];
                best = k;
            }
        }
        raw.push_back(kAlphabet[best]);
        slotProbs.push_back(bestP);
    }

    // Strip trailing '_' padding; reject if '_' appears in the middle of plate characters
    size_t len = raw.size();
    while (len > 0 && raw[len - 1] == '_') len--;
    if (len < 5 || len > 8) return false;

    float minP = 1.0f;
    float sumP = 0.0f;
    for (size_t i = 0; i < len; i++) {
        if (raw[i] == '_') return false;
        minP = std::min(minP, slotProbs[i]);
        sumP += slotProbs[i];
    }

    std::string plate = raw.substr(0, len);
    if (!isValidPolishPlateStrict(plate)) return false;
    if (minP < kOcrMinCharConf) return false;

    if (outPlate) *outPlate = plate;
    if (outMinConf) *outMinConf = minP;
    if (outAvgConf) *outAvgConf = sumP / static_cast<float>(len);
    return true;
}

bool AlprEngine::recognizePlateCropRgb(const uint8_t *rgb,
                                       uint32_t w,
                                       uint32_t h,
                                       std::string *outPlate,
                                       float *outMinConf,
                                       float *outAvgConf) {
    if (decodeOcrRgbMat(rgb, w, h, outPlate, outMinConf, outAvgConf)) {
        return true;
    }
    // Gentle contrast stretch fallback ONLY on already YOLO-confirmed physical plate crop
    std::vector<uint8_t> stretched;
    stretchPlateCropContrast(rgb, w, h, stretched);
    if (!stretched.empty() && decodeOcrRgbMat(stretched.data(), w, h, outPlate, outMinConf, outAvgConf)) {
        return true;
    }
    return false;
}

AlprFrameResult AlprEngine::processFrame(uint32_t srcW,
                                         uint32_t srcH,
                                         const uint8_t *yPlane,
                                         uint32_t yPitch,
                                         const uint8_t *uvPlane,
                                         uint32_t uvPitch,
                                         const std::string &camTag) {
    AlprFrameResult res;
    res.srcW = srcW;
    res.srcH = srcH;
    if (!ready_ || !yPlane || srcW < 64 || srcH < 64 || yPitch < srcW) {
        return res;
    }

    const uint64_t nowMs = steadyNowMs();
    uint32_t &pinX = (camTag == "rear") ? rearPinX_ : frontPinX_;
    uint64_t &pinAt = (camTag == "rear") ? rearPinAtMs_ : frontPinAtMs_;

    // Select 640x480 ROI window on wide 1280x480 streams so small 75px plates retain 0.60x scale in 384x384 YOLO.
    uint32_t roiX = 0;
    uint32_t roiY = 0;
    uint32_t roiW = srcW;
    uint32_t roiH = srcH;
    if (srcW > 640) {
        roiW = 640;
        if (pinAt > 0 && (nowMs - pinAt) < 1800) {
            int cx = static_cast<int>(pinX) - 320;
            roiX = static_cast<uint32_t>(std::max(0, std::min(static_cast<int>(srcW - roiW), cx)));
        } else {
            // 50% center lane, rotating left-center and right-center on alternating frames
            uint64_t phase = (scanStep_++) % 4;
            if (phase == 1) roiX = 80;
            else if (phase == 3) roiX = srcW - roiW - 80;
            else roiX = (srcW - roiW) / 2;
        }
    }
    res.roiX = roiX;
    res.roiY = roiY;
    res.roiW = roiW;
    res.roiH = roiH;

    auto tDet0 = std::chrono::steady_clock::now();
    std::vector<uint8_t> roiRgb;
    extractNv12RoiRgb(srcW, srcH, yPlane, yPitch, uvPlane, uvPitch, roiX, roiY, roiW, roiH, roiRgb);
    if (roiRgb.empty()) return res;

    // Letterbox ROI -> 384x384 RGB normalized [0..1]
    constexpr int kYoloSize = 384;
    const float r = std::min(static_cast<float>(kYoloSize) / static_cast<float>(roiW),
                             static_cast<float>(kYoloSize) / static_cast<float>(roiH));
    const int nw = std::max(1, static_cast<int>(std::lround(roiW * r)));
    const int nh = std::max(1, static_cast<int>(std::lround(roiH * r)));
    const int dw = (kYoloSize - nw) / 2;
    const int dh = (kYoloSize - nh) / 2;

    ncnn::Mat resized = ncnn::Mat::from_pixels_resize(
        roiRgb.data(), ncnn::Mat::PIXEL_RGB, static_cast<int>(roiW), static_cast<int>(roiH), nw, nh);
    ncnn::Mat pad;
    ncnn::copy_make_border(resized, pad, dh, kYoloSize - nh - dh, dw, kYoloSize - nw - dw,
                           ncnn::BORDER_CONSTANT, 114.0f);
    const float norm[3] = { 1.0f / 255.0f, 1.0f / 255.0f, 1.0f / 255.0f };
    pad.substract_mean_normalize(nullptr, norm);

    ncnn::Extractor ex = yoloNet_->create_extractor();
    if (ex.input("in0", pad) != 0) {
        res.detMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tDet0).count();
        return res;
    }
    ncnn::Mat pred;
    int extOk = ex.extract("out0", pred);
    res.detMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tDet0).count();
    if (extOk != 0 || pred.h < 5 || pred.w <= 0) return res;

    const float minWidthPx = (srcW >= 1000) ? kMinWidth1280 : (kMinWidth1280 * static_cast<float>(srcW) / 1280.0f);
    std::vector<PlateBox> validBoxes;

    const float *rowCx = pred.row(0);
    const float *rowCy = pred.row(1);
    const float *rowW = pred.row(2);
    const float *rowH = pred.row(3);
    const float *rowScore = pred.row(4);

    for (int i = 0; i < pred.w; i++) {
        float sc = rowScore[i];
        if (sc < kDetCandidateFloor) continue;

        float x1 = (rowCx[i] - rowW[i] * 0.5f - dw) / r + static_cast<float>(roiX);
        float y1 = (rowCy[i] - rowH[i] * 0.5f - dh) / r + static_cast<float>(roiY);
        float x2 = (rowCx[i] + rowW[i] * 0.5f - dw) / r + static_cast<float>(roiX);
        float y2 = (rowCy[i] + rowH[i] * 0.5f - dh) / r + static_cast<float>(roiY);

        x1 = std::max(0.0f, std::min(static_cast<float>(srcW - 1), x1));
        y1 = std::max(0.0f, std::min(static_cast<float>(srcH - 1), y1));
        x2 = std::max(x1 + 1.0f, std::min(static_cast<float>(srcW), x2));
        y2 = std::max(y1 + 1.0f, std::min(static_cast<float>(srcH), y2));

        float bw = x2 - x1;
        float bh = y2 - y1;
        float aspect = (bh > 0.5f) ? (bw / bh) : 0.0f;

        if (sc < kDetScoreThreshold || bw < minWidthPx || aspect < kAspectMin || aspect > kAspectMax) {
            res.detRejected++;
            continue;
        }

        validBoxes.push_back({
            static_cast<uint32_t>(std::lround(x1)),
            static_cast<uint32_t>(std::lround(y1)),
            static_cast<uint32_t>(std::lround(bw)),
            static_cast<uint32_t>(std::lround(bh)),
            sc
        });
    }

    if (validBoxes.empty()) {
        // Zero physical plates detected -> Stage B OCR does not run!
        return res;
    }

    std::vector<PlateBox> nmsBoxes = applyNms(std::move(validBoxes), 0.45f);
    res.detPassed = true;
    pinX = nmsBoxes[0].x + nmsBoxes[0].w / 2;
    pinAt = nowMs;
    res.detection.x = nmsBoxes[0].x;
    res.detection.y = nmsBoxes[0].y;
    res.detection.w = nmsBoxes[0].w;
    res.detection.h = nmsBoxes[0].h;
    res.detection.detScore = nmsBoxes[0].score;

    // Stage B: run CCT-XS ReLU v1 on up to top 2 NMS-verified physical plates
    auto tOcr0 = std::chrono::steady_clock::now();
    const size_t maxEval = std::min<size_t>(2, nmsBoxes.size());
    float bestAvg = -1.0f;
    for (size_t bi = 0; bi < maxEval; bi++) {
        const PlateBox &b = nmsBoxes[bi];
        uint32_t padX = std::max<uint32_t>(2, (b.w * 3) / 100);
        uint32_t padY = std::max<uint32_t>(2, (b.h * 5) / 100);
        uint32_t cx0 = (b.x > padX) ? (b.x - padX) : 0;
        uint32_t cy0 = (b.y > padY) ? (b.y - padY) : 0;
        uint32_t cx1 = std::min(srcW, b.x + b.w + padX);
        uint32_t cy1 = std::min(srcH, b.y + b.h + padY);
        uint32_t cw = (cx1 > cx0) ? (cx1 - cx0) : 0;
        uint32_t ch = (cy1 > cy0) ? (cy1 - cy0) : 0;
        if (cw < 24 || ch < 10) {
            res.ocrRejected++;
            continue;
        }

        std::vector<uint8_t> plateRgb;
        extractNv12RoiRgb(srcW, srcH, yPlane, yPitch, uvPlane, uvPitch, cx0, cy0, cw, ch, plateRgb);

        std::string plate;
        float minC = 0.0f, avgC = 0.0f;
        if (!recognizePlateCropRgb(plateRgb.data(), cw, ch, &plate, &minC, &avgC)) {
            res.ocrRejected++;
            continue;
        }

        if (avgC > bestAvg) {
            bestAvg = avgC;
            res.ocrValid = true;
            res.detection.x = b.x;
            res.detection.y = b.y;
            res.detection.w = b.w;
            res.detection.h = b.h;
            res.detection.detScore = b.score;
            res.detection.plate = plate;
            res.detection.ocrMinCharConf = minC;
            res.detection.ocrAvgConf = avgC;
        }
    }
    res.ocrMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tOcr0).count();

    return res;
}

void TemporalPlateFilter::setRequiredStreak(int n) {
    requiredStreak_ = (n == 2) ? 2 : 3;
}

void TemporalPlateFilter::reset() {
    streakPlate_.clear();
    streakCam_.clear();
    streakCount_ = 0;
    streakStartMs_ = 0;
}

bool TemporalPlateFilter::observe(const std::string &cam,
                                  int64_t nowMs,
                                  bool ocrValid,
                                  const std::string &plate,
                                  int *outStreak,
                                  int64_t windowMs) {
    if (!ocrValid || plate.empty()) {
        reset();
        if (outStreak) *outStreak = 0;
        return false;
    }

    const int64_t effWindowMs = std::max<int64_t>(kMinWindowMs, windowMs);
    if (cam == streakCam_ && plate == streakPlate_ && (nowMs - streakStartMs_) <= effWindowMs) {
        streakCount_++;
    } else {
        streakCam_ = cam;
        streakPlate_ = plate;
        streakStartMs_ = nowMs;
        streakCount_ = 1;
    }
    if (outStreak) *outStreak = streakCount_;
    return streakCount_ >= requiredStreak_ && (nowMs - streakStartMs_) <= effWindowMs;
}

} // namespace pg
