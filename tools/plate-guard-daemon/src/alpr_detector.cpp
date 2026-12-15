#include "alpr_detector.hpp"
#include "alpr_preproc.hpp"
#include "pl_ocr_model.hpp"

#include <algorithm>
#include <cmath>
#include <queue>
#include <vector>

namespace pg {

namespace {

float boxIou(const PlateBox &a, const PlateBox &b) {
    uint32_t ix0 = std::max(a.x, b.x);
    uint32_t iy0 = std::max(a.y, b.y);
    uint32_t ix1 = std::min(a.x + a.w, b.x + b.w);
    uint32_t iy1 = std::min(a.y + a.h, b.y + b.h);
    if (ix1 <= ix0 || iy1 <= iy0) return 0.0f;
    float inter = static_cast<float>((ix1 - ix0) * (iy1 - iy0));
    float uni = static_cast<float>(a.w * a.h + b.w * b.h) - inter;
    return uni > 0.0f ? (inter / uni) : 0.0f;
}

uint32_t boxSum(const std::vector<uint32_t> &integ, uint32_t iw, int x0, int y0, int x1, int y1) {
    return integ[static_cast<size_t>(y1) * iw + x1]
         - integ[static_cast<size_t>(y0) * iw + x1]
         - integ[static_cast<size_t>(y1) * iw + x0]
         + integ[static_cast<size_t>(y0) * iw + x0];
}

struct CompBox {
    int x0, y0, x1, y1;
    uint32_t area;
};

// Recursively split unusually wide touching-character components at the vertical ink valley.
void appendWithValleySplit(const std::vector<uint8_t> &ink,
                           int cw,
                           int ch,
                           const CompBox &box,
                           float expectedCharW,
                           std::vector<CompBox> &out,
                           int depth = 0) {
    int w = box.x1 - box.x0 + 1;
    int h = box.y1 - box.y0 + 1;
    if (depth < 2 && w > static_cast<int>(std::lround(expectedCharW * 1.62f)) && w >= 8) {
        int leftLimit = box.x0 + std::max(2, w / 3);
        int rightLimit = box.x1 - std::max(2, w / 3);
        int bestX = -1;
        int bestColSum = 1e9;
        for (int x = leftLimit; x <= rightLimit; x++) {
            int colInk = 0;
            for (int y = box.y0; y <= box.y1; y++) colInk += ink[y * cw + x];
            // Small bias toward middle
            int distMid = std::abs(x - (box.x0 + box.x1) / 2);
            int score = colInk * 10 + distMid;
            if (score < bestColSum) {
                bestColSum = score;
                bestX = x;
            }
        }
        int bestInk = 0;
        if (bestX >= 0) {
            for (int y = box.y0; y <= box.y1; y++) bestInk += ink[y * cw + bestX];
        }
        if (bestX > box.x0 + 1 && bestX < box.x1 - 1 && bestInk <= std::max(2, h / 3)) {
            CompBox left{box.x0, box.y0, bestX - 1, box.y1, box.area / 2};
            CompBox right{bestX + 1, box.y0, box.x1, box.y1, box.area / 2};
            appendWithValleySplit(ink, cw, ch, left, expectedCharW, out, depth + 1);
            appendWithValleySplit(ink, cw, ch, right, expectedCharW, out, depth + 1);
            return;
        }
    }
    out.push_back(box);
}

} // namespace

std::vector<PlateBox> findPlateCandidates(const uint8_t *roiGray,
                                          uint32_t roiW,
                                          uint32_t roiH,
                                          size_t maxCandidates) {
    std::vector<PlateBox> results;
    if (!roiGray || roiW < 40 || roiH < 16) return results;

    const uint32_t ds = (roiW >= 480) ? 2 : 1;
    const uint32_t dw = roiW / ds;
    const uint32_t dh = roiH / ds;
    if (dw < 28 || dh < 12) return results;

    std::vector<uint8_t> small(static_cast<size_t>(dw) * dh);
    if (ds == 1) {
        std::copy(roiGray, roiGray + static_cast<size_t>(dw) * dh, small.begin());
    } else {
        for (uint32_t y = 0; y < dh; y++) {
            const uint8_t *r0 = roiGray + static_cast<size_t>(2 * y) * roiW;
            const uint8_t *r1 = roiGray + static_cast<size_t>(2 * y + 1) * roiW;
            uint8_t *dst = small.data() + static_cast<size_t>(y) * dw;
            for (uint32_t x = 0; x < dw; x++) {
                uint32_t s = r0[2 * x] + r0[2 * x + 1] + r1[2 * x] + r1[2 * x + 1];
                dst[x] = static_cast<uint8_t>(s >> 2);
            }
        }
    }

    // Integral maps of horizontal edge magnitude, strong stroke transitions, and luma
    const uint32_t iw = dw + 1;
    std::vector<uint32_t> intGrad(static_cast<size_t>(dw + 1) * (dh + 1), 0);
    std::vector<uint32_t> intEdgeCnt(static_cast<size_t>(dw + 1) * (dh + 1), 0);
    std::vector<uint32_t> intLuma(static_cast<size_t>(dw + 1) * (dh + 1), 0);

    for (uint32_t y = 0; y < dh; y++) {
        uint32_t sg = 0, se = 0, sl = 0;
        const uint8_t *row = small.data() + static_cast<size_t>(y) * dw;
        for (uint32_t x = 0; x < dw; x++) {
            uint32_t g = 0;
            if (x > 0 && x + 1 < dw) {
                g = static_cast<uint32_t>(std::abs(static_cast<int>(row[x + 1]) - static_cast<int>(row[x - 1]))) >> 1;
            }
            uint32_t strong = (g >= 14) ? 1U : 0U;
            sg += g;
            se += strong;
            sl += row[x];
            const size_t cur = static_cast<size_t>(y + 1) * iw + (x + 1);
            const size_t prev = static_cast<size_t>(y) * iw + (x + 1);
            intGrad[cur] = intGrad[prev] + sg;
            intEdgeCnt[cur] = intEdgeCnt[prev] + se;
            intLuma[cur] = intLuma[prev] + sl;
        }
    }

    const int heights[] = { 8, 11, 15, 20, 26, 34, 44 };
    const float aspects[] = { 3.5f, 4.3f, 5.1f };

    std::vector<PlateBox> rawCands;
    for (int ch : heights) {
        if (ch >= static_cast<int>(dh)) continue;
        int yStep = std::max(2, ch / 4);
        for (float asp : aspects) {
            int cw = static_cast<int>(std::lround(ch * asp));
            if (cw < 24 || cw >= static_cast<int>(dw)) continue;
            int xStep = std::max(3, cw / 9);
            float invArea = 1.0f / static_cast<float>(cw * ch);

            for (int y = 0; y + ch <= static_cast<int>(dh); y += yStep) {
                int outerY0 = std::max(0, y - ch / 2);
                int outerY1 = std::min<int>(static_cast<int>(dh), y + ch + ch / 2);
                int outerH = outerY1 - outerY0;
                for (int x = 0; x + cw <= static_cast<int>(dw); x += xStep) {
                    uint32_t edgeCnt = boxSum(intEdgeCnt, iw, x, y, x + cw, y + ch);
                    if (edgeCnt < 12) continue;
                    float edgeDens = edgeCnt * invArea;
                    if (edgeDens < 0.08f) continue;

                    uint32_t gSum = boxSum(intGrad, iw, x, y, x + cw, y + ch);
                    float avgGrad = gSum * invArea;
                    if (avgGrad < 5.5f) continue;

                    uint32_t lSum = boxSum(intLuma, iw, x, y, x + cw, y + ch);
                    float avgLuma = lSum * invArea;
                    if (avgLuma < 55.0f || avgLuma > 245.0f) continue;

                    // Vertical contrast against surrounding bumper/grille above & below
                    uint32_t outerG = boxSum(intGrad, iw, x, outerY0, x + cw, outerY1);
                    float bgGrad = static_cast<float>(outerG - gSum) /
                                   std::max(1.0f, static_cast<float>(cw * std::max(1, outerH - ch)));
                    float contrastRatio = avgGrad / std::max(3.5f, bgGrad);
                    if (contrastRatio < 1.12f) continue;

                    float score = std::sqrt(static_cast<float>(edgeCnt)) * avgGrad * std::min(3.5f, contrastRatio);

                    // Map back to ROI coordinates with generous margin so edge chars are never clipped
                    int padX = std::max(8, static_cast<int>((cw * ds) / 4));
                    int padY = std::max(6, static_cast<int>((ch * ds) / 3));
                    int rx0 = std::max(0, static_cast<int>(x * ds) - padX);
                    int ry0 = std::max(0, static_cast<int>(y * ds) - padY);
                    int rx1 = std::min<int>(static_cast<int>(roiW), static_cast<int>((x + cw) * ds) + padX);
                    int ry1 = std::min<int>(static_cast<int>(roiH), static_cast<int>((y + ch) * ds) + padY);
                    if (rx1 > rx0 && ry1 > ry0) {
                        rawCands.push_back({
                            static_cast<uint32_t>(rx0),
                            static_cast<uint32_t>(ry0),
                            static_cast<uint32_t>(rx1 - rx0),
                            static_cast<uint32_t>(ry1 - ry0),
                            score
                        });
                    }
                }
            }
        }
    }

    std::sort(rawCands.begin(), rawCands.end(), [](const PlateBox &a, const PlateBox &b) {
        return a.score > b.score;
    });

    for (const auto &c : rawCands) {
        bool overlap = false;
        for (const auto &kept : results) {
            if (boxIou(c, kept) > 0.25f) { overlap = true; break; }
        }
        if (!overlap) {
            results.push_back(c);
            if (results.size() >= maxCandidates) break;
        }
    }
    return results;
}

bool segmentPlateCharacters(const uint8_t *roiGray,
                            uint32_t roiW,
                            uint32_t roiH,
                            const PlateBox &cand,
                            PlateBox *outTightBox,
                            std::vector<CharPatch> *outChars) {
    if (!roiGray || !outChars || cand.w < 24 || cand.h < 10) return false;
    outChars->clear();

    // Horizontal recovery: expand candidate left & right across bright white plate surface
    // if initial window clipped only half of the plate.
    uint32_t expX0 = cand.x;
    uint32_t expX1 = std::min(roiW, cand.x + cand.w);
    uint32_t cwInit = (expX1 > expX0) ? (expX1 - expX0) : 0;
    uint32_t ch = std::min(cand.h, roiH - cand.y);
    if (cwInit < 24 || ch < 10) return false;

    {
        uint32_t yMid0 = cand.y + ch / 5;
        uint32_t yMid1 = cand.y + (ch * 4) / 5;
        if (yMid1 <= yMid0) { yMid0 = cand.y; yMid1 = cand.y + ch; }
        auto colMaxLuma = [&](uint32_t x) {
            uint8_t mx = 0;
            for (uint32_t y = yMid0; y < yMid1; y++) {
                mx = std::max(mx, roiGray[static_cast<size_t>(y) * roiW + x]);
            }
            return mx;
        };
        uint8_t bgRef = 0;
        for (uint32_t x = expX0; x < expX1; x++) bgRef = std::max(bgRef, colMaxLuma(x));
        uint8_t brightFloor = static_cast<uint8_t>(std::max<int>(95, (static_cast<int>(bgRef) * 72) / 100));
        uint32_t maxSpan = std::min(roiW, std::max<uint32_t>(cwInit, ch * 6));
        int darkRun = 0;
        while (expX0 > 0 && (expX1 - expX0) < maxSpan) {
            if (colMaxLuma(expX0 - 1) >= brightFloor) { darkRun = 0; expX0--; }
            else if (++darkRun <= 3) { expX0--; }
            else { expX0 += 3; break; }
        }
        darkRun = 0;
        while (expX1 < roiW && (expX1 - expX0) < maxSpan) {
            if (colMaxLuma(expX1) >= brightFloor) { darkRun = 0; expX1++; }
            else if (++darkRun <= 3) { expX1++; }
            else { expX1 -= 3; break; }
        }
    }

    uint32_t cw = expX1 - expX0;
    PlateBox workBox{ expX0, cand.y, cw, ch, cand.score };

    std::vector<uint8_t> patch(static_cast<size_t>(cw) * ch);
    for (uint32_t y = 0; y < ch; y++) {
        const uint8_t *src = roiGray + static_cast<size_t>(workBox.y + y) * roiW + workBox.x;
        std::copy(src, src + cw, patch.data() + static_cast<size_t>(y) * cw);
    }

    std::vector<uint8_t> ink;
    adaptiveThresholdDarkInk(patch.data(), cw, ch, ink, -1, 13);

    // Find vertical text band using horizontal ink transitions per row
    std::vector<int> rowTrans(ch, 0);
    int peakTrans = 0;
    for (uint32_t y = 1; y + 1 < ch; y++) {
        int tr = 0;
        const uint8_t *r = ink.data() + static_cast<size_t>(y) * cw;
        for (uint32_t x = 1; x < cw; x++) {
            if (r[x] != r[x - 1]) tr++;
        }
        rowTrans[y] = tr;
        peakTrans = std::max(peakTrans, tr);
    }
    if (peakTrans < 6) return false;

    int bestBandStart = 0, bestBandEnd = static_cast<int>(ch) - 1;
    int bestBandSum = -1;
    int threshRow = std::max(4, peakTrans / 3);
    for (int y = 0; y < static_cast<int>(ch); y++) {
        if (rowTrans[y] < threshRow) continue;
        int ys = y;
        int sum = 0;
        while (y < static_cast<int>(ch) && rowTrans[y] >= threshRow) {
            sum += rowTrans[y];
            y++;
        }
        int ye = y - 1;
        if ((ye - ys + 1) >= 6 && sum > bestBandSum) {
            bestBandSum = sum;
            bestBandStart = std::max(0, ys - 1);
            bestBandEnd = std::min<int>(static_cast<int>(ch) - 1, ye + 1);
        }
    }
    int bandH = bestBandEnd - bestBandStart + 1;
    if (bandH < 7) return false;

    // Zero ink outside band + extreme outer border frame pixels
    for (uint32_t y = 0; y < ch; y++) {
        for (uint32_t x = 0; x < cw; x++) {
            if (static_cast<int>(y) < bestBandStart || static_cast<int>(y) > bestBandEnd ||
                x == 0 || x + 1 == cw || y == 0 || y + 1 == ch) {
                ink[static_cast<size_t>(y) * cw + x] = 0;
            }
        }
    }

    // Extract 8-connected components inside [bestBandStart..bestBandEnd]
    std::vector<uint8_t> visited(static_cast<size_t>(cw) * ch, 0);
    std::vector<CompBox> rawComps;
    std::vector<int> qx, qy;

    for (int y = bestBandStart; y <= bestBandEnd; y++) {
        for (int x = 1; x + 1 < static_cast<int>(cw); x++) {
            size_t idx = static_cast<size_t>(y) * cw + x;
            if (!ink[idx] || visited[idx]) continue;
            visited[idx] = 1;
            qx.clear(); qy.clear();
            qx.push_back(x); qy.push_back(y);
            int x0 = x, x1 = x, y0 = y, y1 = y;
            uint32_t area = 0;
            for (size_t qi = 0; qi < qx.size(); qi++) {
                int cx = qx[qi], cy = qy[qi];
                area++;
                x0 = std::min(x0, cx); x1 = std::max(x1, cx);
                y0 = std::min(y0, cy); y1 = std::max(y1, cy);
                for (int dy = -1; dy <= 1; dy++) {
                    int ny = cy + dy;
                    if (ny < bestBandStart || ny > bestBandEnd) continue;
                    for (int dx = -1; dx <= 1; dx++) {
                        int nx = cx + dx;
                        if (nx <= 0 || nx >= static_cast<int>(cw) - 1) continue;
                        size_t nidx = static_cast<size_t>(ny) * cw + nx;
                        if (ink[nidx] && !visited[nidx]) {
                            visited[nidx] = 1;
                            qx.push_back(nx); qy.push_back(ny);
                        }
                    }
                }
            }
            int bw = x1 - x0 + 1;
            int bh = y1 - y0 + 1;
            if (bh < std::max(6, (bandH * 42) / 100)) continue;
            if (bw < 2 || bw > static_cast<int>(cw * 0.45f)) continue;
            float fill = static_cast<float>(area) / static_cast<float>(bw * bh);
            if (fill < 0.08f || fill > 0.94f) continue;
            rawComps.push_back({ x0, y0, x1, y1, area });
        }
    }

    if (rawComps.size() < 4) return false;
    std::sort(rawComps.begin(), rawComps.end(), [](const CompBox &a, const CompBox &b) {
        return a.x0 < b.x0;
    });

    std::vector<int> hs;
    for (const auto &b : rawComps) hs.push_back(b.y1 - b.y0 + 1);
    std::sort(hs.begin(), hs.end());
    int medH = hs[hs.size() / 2];

    // Keep components consistent in height and vertical midpoint
    std::vector<CompBox> filtered;
    for (const auto &b : rawComps) {
        int bh = b.y1 - b.y0 + 1;
        if (bh >= (medH * 64) / 100 && bh <= (medH * 145) / 100) {
            filtered.push_back(b);
        }
    }
    if (filtered.size() < 4) return false;

    std::vector<int> cys;
    for (const auto &b : filtered) cys.push_back((b.y0 + b.y1) / 2);
    std::sort(cys.begin(), cys.end());
    int medCy = cys[cys.size() / 2];

    std::vector<CompBox> aligned;
    for (const auto &b : filtered) {
        int cy = (b.y0 + b.y1) / 2;
        if (std::abs(cy - medCy) <= std::max(3, medH / 3)) aligned.push_back(b);
    }

    // Attempt valley split for any merged touching characters
    std::vector<CompBox> splitChars;
    float expectedW = medH * 0.56f;
    for (const auto &b : aligned) {
        appendWithValleySplit(ink, static_cast<int>(cw), static_cast<int>(ch), b, expectedW, splitChars);
    }
    std::sort(splitChars.begin(), splitChars.end(), [](const CompBox &a, const CompBox &b) {
        return a.x0 < b.x0;
    });

    // If EU strip residue created a tiny isolated bar on the far left separated by > 1.8*medH gap, drop it
    while (splitChars.size() > 7) {
        int g0 = splitChars[1].x0 - splitChars[0].x1;
        if (g0 > medH) splitChars.erase(splitChars.begin());
        else break;
    }

    if (splitChars.size() < 5 || splitChars.size() > 9) return false;

    int minX = cw, maxX = 0, minY = ch, maxY = 0;
    for (const auto &b : splitChars) {
        minX = std::min(minX, b.x0);
        maxX = std::max(maxX, b.x1);
        minY = std::min(minY, b.y0);
        maxY = std::max(maxY, b.y1);

        CharPatch cp;
        cp.x = workBox.x + static_cast<uint32_t>(b.x0);
        cp.y = workBox.y + static_cast<uint32_t>(b.y0);
        cp.w = static_cast<uint32_t>(b.x1 - b.x0 + 1);
        cp.h = static_cast<uint32_t>(b.y1 - b.y0 + 1);
        cp.gray.resize(static_cast<size_t>(cp.w) * cp.h);
        for (uint32_t yy = 0; yy < cp.h; yy++) {
            const uint8_t *src = patch.data() + static_cast<size_t>(b.y0 + yy) * cw + b.x0;
            std::copy(src, src + cp.w, cp.gray.data() + static_cast<size_t>(yy) * cp.w);
        }
        outChars->push_back(std::move(cp));
    }

    if (outTightBox) {
        int padX = std::max(3, medH / 3);
        int padY = std::max(2, medH / 5);
        int tx0 = std::max(0, static_cast<int>(workBox.x) + minX - padX);
        int ty0 = std::max(0, static_cast<int>(workBox.y) + minY - padY);
        int tx1 = std::min<int>(static_cast<int>(roiW), static_cast<int>(workBox.x) + maxX + 1 + padX);
        int ty1 = std::min<int>(static_cast<int>(roiH), static_cast<int>(workBox.y) + maxY + 1 + padY);
        outTightBox->x = static_cast<uint32_t>(tx0);
        outTightBox->y = static_cast<uint32_t>(ty0);
        outTightBox->w = static_cast<uint32_t>(std::max(1, tx1 - tx0));
        outTightBox->h = static_cast<uint32_t>(std::max(1, ty1 - ty0));
        outTightBox->score = cand.score;
    }
    return true;
}

bool runAlprOnFrame(uint32_t srcW,
                    uint32_t srcH,
                    const uint8_t *yPlane,
                    uint32_t yPitch,
                    const std::string &cameraMode,
                    PlateDetection *outBest) {
    if (!srcW || !srcH || !yPlane || !outBest) return false;
    RoiFrame roi = extractRoadRoi(srcW, srcH, yPlane, yPitch, cameraMode);
    if (roi.gray.empty()) return false;

    applyClaheInPlace(roi.gray.data(), roi.width, roi.height, 8, 4, 3.0f);

    auto cands = findPlateCandidates(roi.gray.data(), roi.width, roi.height, 8);
    if (cands.empty()) return false;

    PlateDetection best;
    float bestRank = -1.0f;
    std::vector<CharPatch> chars;

    for (const auto &c : cands) {
        PlateBox tight;
        if (!segmentPlateCharacters(roi.gray.data(), roi.width, roi.height, c, &tight, &chars)) {
            continue;
        }
        std::string plate;
        float conf = 0.0f;
        if (!recognizePolishPlate(chars, &plate, &conf)) {
            continue;
        }
        float rank = conf * (0.7f + 0.3f * std::min(1.0f, c.score / 40.0f));
        if (rank > bestRank) {
            bestRank = rank;
            best.x = roi.origX + tight.x;
            best.y = roi.origY + tight.y;
            best.w = tight.w;
            best.h = tight.h;
            best.plate = plate;
            best.confidence = conf;
            best.detectorScore = c.score;
        }
    }

    if (bestRank < 0.0f || best.plate.empty()) return false;
    *outBest = best;
    return true;
}

} // namespace pg
