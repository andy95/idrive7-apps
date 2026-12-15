#include "pl_ocr_model.hpp"
#include "pl_ocr_weights.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace pg {

namespace {

int pickBestClassInRange(const std::array<float, kOcrNumClasses> &probs, int lo, int hi, float *outProb) {
    int bestIdx = lo;
    float bestP = -1.0f;
    for (int i = lo; i <= hi; i++) {
        if (probs[i] > bestP) {
            bestP = probs[i];
            bestIdx = i;
        }
    }
    if (outProb) *outProb = bestP;
    return bestIdx;
}

bool decodeRange(const std::vector<CharPrediction> &preds,
                 size_t startIdx,
                 size_t endIdx,
                 std::string *outPlate,
                 float *outConf) {
    if (startIdx >= endIdx || endIdx > preds.size()) return false;
    const size_t len = endIdx - startIdx;
    if (len < 5 || len > 8) return false;

    std::string plate;
    plate.reserve(len);
    double confSum = 0.0;
    double minConf = 1.0;

    for (size_t pos = 0; pos < len; pos++) {
        const auto &pr = preds[startIdx + pos];
        int chosen = ocrCharToClass(pr.bestChar);
        float chosenProb = pr.bestProb;

        // Positional Polish grammar priors:
        // - pos 0: ALWAYS letter [A-Z] on PL plates (incl. personalized/diplomatic/powiat)
        // - pos 1: standard powiat codes have letter [A-Z] (boost letter prob by 2.2x vs digit)
        if (pos == 0) {
            float letterP = 0.0f;
            int letterIdx = pickBestClassInRange(pr.probs, 10, 35, &letterP);
            // Only accept if top overall or letter probability is meaningful
            chosen = letterIdx;
            chosenProb = std::max(letterP, pr.bestProb * 0.85f);
        } else if (pos == 1) {
            float letterP = 0.0f;
            int letterIdx = pickBestClassInRange(pr.probs, 10, 35, &letterP);
            if (chosen < 10 && letterP * 2.4f >= chosenProb) {
                chosen = letterIdx;
                chosenProb = std::max(letterP, chosenProb * 0.80f);
            }
        } else if (pos >= 3 && len >= 7 && chosen >= 10 && pos + 2 < len) {
            // In middle of 7/8-char plates (pos 3..len-3), digits dominate except rare customs
            float digitP = 0.0f;
            int digitIdx = pickBestClassInRange(pr.probs, 0, 9, &digitP);
            if (digitP * 1.45f >= chosenProb) {
                chosen = digitIdx;
                chosenProb = std::max(digitP, chosenProb * 0.85f);
            }
        }

        plate.push_back(ocrClassToChar(chosen));
        confSum += chosenProb;
        minConf = std::min(minConf, static_cast<double>(chosenProb));
    }

    if (!isValidPolishPlateStrict(plate)) return false;

    float avgConf = static_cast<float>(confSum / len);
    if (avgConf < 0.42f || minConf < 0.14f) return false;

    *outPlate = plate;
    *outConf = avgConf;
    return true;
}

} // namespace

CharPrediction classifyCharPatch(const uint8_t *patch, uint32_t w, uint32_t h) {
    CharPrediction res;
    if (!patch || w < 2 || h < 4) return res;

    std::array<float, kOcrFeatDim> feat;
    extractCharFeatures(patch, w, h, feat);

    float hidden[kOcrHiddenDim];
    for (int j = 0; j < kOcrHiddenDim; j++) {
        float dot = 0.0f;
        const int8_t *wRow = kOcrW1 + j * kOcrFeatDim;
        for (int i = 0; i < kOcrFeatDim; i++) {
            dot += static_cast<float>(wRow[i]) * feat[i];
        }
        float act = static_cast<float>(kOcrB1[j]) * kOcrScaleB1 + dot * kOcrScaleW1;
        hidden[j] = (act > 0.0f) ? act : 0.0f;
    }

    float logits[kOcrNumClasses];
    float maxLogit = -1e9f;
    int bestClass = 0;
    for (int c = 0; c < kOcrNumClasses; c++) {
        float dot = 0.0f;
        const int8_t *wRow = kOcrW2 + c * kOcrHiddenDim;
        for (int j = 0; j < kOcrHiddenDim; j++) {
            dot += static_cast<float>(wRow[j]) * hidden[j];
        }
        float val = static_cast<float>(kOcrB2[c]) * kOcrScaleB2 + dot * kOcrScaleW2;
        logits[c] = val;
        if (val > maxLogit) {
            maxLogit = val;
            bestClass = c;
        }
    }

    float sumExp = 0.0f;
    for (int c = 0; c < kOcrNumClasses; c++) {
        float e = std::exp(logits[c] - maxLogit);
        res.probs[c] = e;
        sumExp += e;
    }
    if (sumExp > 0.0f) {
        for (int c = 0; c < kOcrNumClasses; c++) {
            res.probs[c] /= sumExp;
        }
    }
    res.bestChar = ocrClassToChar(bestClass);
    res.bestProb = res.probs[bestClass];
    return res;
}

bool isValidPolishPlateStrict(const std::string &plate) {
    if (plate.size() < 5 || plate.size() > 8) return false;
    if (plate[0] < 'A' || plate[0] > 'Z') return false;

    int digits = 0;
    int letters = 0;
    int run = 1;
    int maxRun = 1;
    for (size_t i = 0; i < plate.size(); i++) {
        char c = plate[i];
        if (c >= '0' && c <= '9') digits++;
        else if (c >= 'A' && c <= 'Z') letters++;
        else return false;

        if (i > 0 && c == plate[i - 1]) {
            run++;
            maxRun = std::max(maxRun, run);
        } else {
            run = 1;
        }
    }
    if (letters < 2 || digits < 2) return false;
    if (maxRun >= 5) return false; // reject repeating background textures (fences/grilles)
    return true;
}

bool recognizePolishPlate(const std::vector<CharPatch> &chars,
                          std::string *outPlate,
                          float *outConf) {
    if (!outPlate || !outConf || chars.size() < 5 || chars.size() > 9) return false;

    std::vector<CharPrediction> preds;
    preds.reserve(chars.size());
    for (const auto &cp : chars) {
        preds.push_back(classifyCharPatch(cp.gray.data(), cp.w, cp.h));
    }

    std::string bestPlate;
    float bestScore = -1.0f;

    auto tryCandidate = [&](size_t s, size_t e, float penalty) {
        std::string cand;
        float conf = 0.0f;
        if (decodeRange(preds, s, e, &cand, &conf)) {
            float bonus = (cand.size() == 7 || cand.size() == 8) ? 0.04f : 0.0f;
            float sc = conf + bonus - penalty;
            if (sc > bestScore) {
                bestScore = sc;
                bestPlate = cand;
            }
        }
    };

    if (preds.size() <= 8) {
        tryCandidate(0, preds.size(), 0.0f);
    }
    // Also consider trimming an accidental left-edge EU strip bar / right-edge screw bolt
    if (preds.size() >= 6) {
        tryCandidate(1, preds.size(), 0.04f);
    }
    if (preds.size() >= 8) {
        tryCandidate(0, preds.size() - 1, 0.05f);
    }

    if (bestScore < 0.0f || bestPlate.empty()) return false;
    *outPlate = bestPlate;
    *outConf = std::min(1.0f, bestScore);
    return true;
}

} // namespace pg
