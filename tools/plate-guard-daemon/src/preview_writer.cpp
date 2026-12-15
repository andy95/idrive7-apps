#include "preview_writer.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sys/stat.h>
#include <vector>

namespace pg {

namespace {

void ensureParentDir(const std::string &path) {
    auto slash = path.rfind('/');
    if (slash == std::string::npos || slash == 0) return;
    std::string dir = path.substr(0, slash);
    std::string cur;
    for (size_t i = 0; i < dir.size(); i++) {
        cur.push_back(dir[i]);
        if (dir[i] == '/' && cur.size() > 1) mkdir(cur.c_str(), 0755);
    }
    mkdir(dir.c_str(), 0755);
    chmod(dir.c_str(), 0755);
}

std::string cleanCommentToken(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            c == '_' || c == '-' || c == '.') {
            out.push_back(c);
        }
    }
    return out.empty() ? "-" : out;
}

double computeSplitRatio(const std::vector<uint8_t> &gray, uint32_t w, uint32_t h) {
    if (w < 8 || h < 4) return 1.0;
    const uint32_t mid = w / 2;
    const uint32_t q1 = w / 4;
    const uint32_t q3 = (3 * w) / 4;
    uint64_t seamDiff = 0;
    uint64_t baseDiff = 0;
    uint32_t rows = 0;
    for (uint32_t y = h / 8; y < (7 * h) / 8; y++) {
        const uint8_t *row = gray.data() + static_cast<size_t>(y) * w;
        seamDiff += static_cast<uint64_t>(std::abs(static_cast<int>(row[mid - 1]) - static_cast<int>(row[mid])));
        uint32_t n1 = static_cast<uint32_t>(std::abs(static_cast<int>(row[mid - 2]) - static_cast<int>(row[mid - 1])));
        uint32_t n2 = static_cast<uint32_t>(std::abs(static_cast<int>(row[mid]) - static_cast<int>(row[mid + 1])));
        uint32_t n3 = static_cast<uint32_t>(std::abs(static_cast<int>(row[q1]) - static_cast<int>(row[q1 + 1])));
        uint32_t n4 = static_cast<uint32_t>(std::abs(static_cast<int>(row[q3]) - static_cast<int>(row[q3 + 1])));
        baseDiff += (n1 + n2 + n3 + n4) / 4;
        rows++;
    }
    if (rows == 0) return 1.0;
    double seamAvg = static_cast<double>(seamDiff) / rows;
    double baseAvg = std::max(1.0, static_cast<double>(baseDiff) / rows);
    return seamAvg / baseAvg;
}

} // namespace

bool writeYPreviewPgm(const std::string &path,
                      uint32_t srcW,
                      uint32_t srcH,
                      const uint8_t *yPlane,
                      uint32_t yPitch,
                      uint32_t maxW,
                      uint32_t maxH,
                      uint64_t seq,
                      double fps,
                      int seiApp,
                      int seiPersp,
                      const std::string &seiHex,
                      const std::string &modeTag,
                      uint32_t *outW,
                      uint32_t *outH,
                      double *outSplitRatio,
                      std::string *err,
                      const PreviewExtra &extra) {
    if (path.empty() || !srcW || !srcH || !yPlane || !yPitch || !maxW || !maxH) {
        if (err) *err = "invalid preview parameters";
        return false;
    }

    uint32_t pw = 0;
    uint32_t ph = 0;
    uint32_t cropX = 0;
    uint32_t cropY = 0;
    uint32_t cropW = srcW;
    uint32_t cropH = srcH;
    std::vector<uint8_t> buf;

    if (extra.zoom1to1) {
        // 1:1 unscaled center crop directly from full-res Y plane (preserves crisp edges for visual plate inspection)
        pw = std::min(srcW, maxW);
        ph = std::min(srcH, maxH);
        cropW = pw;
        cropH = ph;
        cropX = (srcW > pw) ? ((srcW - pw) / 2) : 0;
        cropY = (srcH > ph) ? ((srcH - ph) / 2) : 0;
        buf.resize(static_cast<size_t>(pw) * ph);
        for (uint32_t dy = 0; dy < ph; dy++) {
            const uint8_t *row = yPlane + static_cast<size_t>(cropY + dy) * yPitch + cropX;
            uint8_t *dst = buf.data() + static_cast<size_t>(dy) * pw;
            std::copy(row, row + pw, dst);
        }
    } else {
        double sx = static_cast<double>(maxW) / static_cast<double>(srcW);
        double sy = static_cast<double>(maxH) / static_cast<double>(srcH);
        double scale = std::min(1.0, std::min(sx, sy));
        pw = std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(srcW * scale)));
        ph = std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(srcH * scale)));

        buf.resize(static_cast<size_t>(pw) * ph);
        const uint32_t stepX = std::max<uint32_t>(1, (srcW / pw) / 3);
        const uint32_t stepY = std::max<uint32_t>(1, (srcH / ph) / 3);

        for (uint32_t dy = 0; dy < ph; dy++) {
            uint32_t sy0 = static_cast<uint32_t>((static_cast<uint64_t>(dy) * srcH) / ph);
            uint32_t sy1 = static_cast<uint32_t>((static_cast<uint64_t>(dy + 1) * srcH) / ph);
            if (sy1 <= sy0) sy1 = std::min(srcH, sy0 + 1);
            for (uint32_t dx = 0; dx < pw; dx++) {
                uint32_t sx0 = static_cast<uint32_t>((static_cast<uint64_t>(dx) * srcW) / pw);
                uint32_t sx1 = static_cast<uint32_t>((static_cast<uint64_t>(dx + 1) * srcW) / pw);
                if (sx1 <= sx0) sx1 = std::min(srcW, sx0 + 1);
                uint32_t sum = 0;
                uint32_t cnt = 0;
                for (uint32_t y = sy0; y < sy1; y += stepY) {
                    const uint8_t *row = yPlane + static_cast<size_t>(y) * yPitch;
                    for (uint32_t x = sx0; x < sx1; x += stepX) {
                        sum += row[x];
                        cnt++;
                    }
                }
                buf[static_cast<size_t>(dy) * pw + dx] = static_cast<uint8_t>(cnt ? (sum / cnt) : 0);
            }
        }
    }

    double splitRatio = extra.zoom1to1 ? 1.0 : computeSplitRatio(buf, pw, ph);
    if (outW) *outW = pw;
    if (outH) *outH = ph;
    if (outSplitRatio) *outSplitRatio = splitRatio;

    ensureParentDir(path);
    std::string tmp = path + ".tmp";
    FILE *f = std::fopen(tmp.c_str(), "wb");
    if (!f) {
        if (err) *err = "fopen preview failed: " + tmp;
        return false;
    }

    char boxPart[96] = "-";
    if (extra.hasBox && extra.boxW > 0 && extra.boxH > 0) {
        std::snprintf(boxPart, sizeof(boxPart), "%u,%u,%u,%u",
                      extra.boxX, extra.boxY, extra.boxW, extra.boxH);
    }

    char header[640];
    int hlen = std::snprintf(
        header, sizeof(header),
        "P5\n# seq=%llu src=%ux%u crop=%u,%u,%u,%u fps=%.2f app=%d persp=%d mode=%s cam=%s zoom=%d split=%.2f box=%s ocr=%s conf=%.2f sei=%s\n%u %u\n255\n",
        static_cast<unsigned long long>(seq),
        srcW, srcH,
        cropX, cropY, cropW, cropH,
        fps, seiApp, seiPersp,
        cleanCommentToken(modeTag).c_str(),
        cleanCommentToken(extra.camTag).c_str(),
        extra.zoom1to1 ? 1 : 0,
        splitRatio,
        boxPart,
        cleanCommentToken(extra.ocrPlate).c_str(),
        extra.ocrConf,
        cleanCommentToken(seiHex).c_str(),
        pw, ph
    );
    if (hlen <= 0 || static_cast<size_t>(hlen) >= sizeof(header)) {
        std::fclose(f);
        std::remove(tmp.c_str());
        if (err) *err = "preview header overflow";
        return false;
    }

    size_t w1 = std::fwrite(header, 1, static_cast<size_t>(hlen), f);
    size_t w2 = std::fwrite(buf.data(), 1, buf.size(), f);
    std::fclose(f);
    if (w1 != static_cast<size_t>(hlen) || w2 != buf.size()) {
        std::remove(tmp.c_str());
        if (err) *err = "preview fwrite incomplete";
        return false;
    }
    chmod(tmp.c_str(), 0644);
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        std::remove(tmp.c_str());
        if (err) *err = "preview rename failed";
        return false;
    }
    chmod(path.c_str(), 0644);
    return true;
}

} // namespace pg
