#include "png_writer.hpp"
#include <algorithm>
#include <cstdio>
#include <vector>
#include <zlib.h>

namespace pg {

namespace {

inline uint8_t clampByte(int v) {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

void writeBe32(std::vector<uint8_t> &out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void appendChunk(std::vector<uint8_t> &out, const char tag[4], const uint8_t *data, size_t len) {
    writeBe32(out, static_cast<uint32_t>(len));
    size_t tagOff = out.size();
    out.insert(out.end(), tag, tag + 4);
    if (len > 0 && data) out.insert(out.end(), data, data + len);
    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, out.data() + tagOff, static_cast<uInt>(4 + len));
    writeBe32(out, static_cast<uint32_t>(crc));
}

bool encodePng(const std::string &path,
               uint32_t width,
               uint32_t height,
               uint8_t colorType,
               const std::vector<uint8_t> &rawScanlines,
               std::string *err) {
    uLongf compBound = compressBound(static_cast<uLong>(rawScanlines.size()));
    std::vector<uint8_t> compressed(compBound);
    int zrc = compress2(compressed.data(), &compBound,
                        rawScanlines.data(), static_cast<uLong>(rawScanlines.size()), 3);
    if (zrc != Z_OK) {
        if (err) *err = "zlib compress2 failed";
        return false;
    }
    compressed.resize(compBound);

    std::vector<uint8_t> png;
    png.reserve(compressed.size() + 128);
    static const uint8_t kSig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    png.insert(png.end(), kSig, kSig + 8);

    std::vector<uint8_t> ihdr;
    writeBe32(ihdr, width);
    writeBe32(ihdr, height);
    ihdr.push_back(8);         // bit depth
    ihdr.push_back(colorType); // 0 = gray, 2 = RGB
    ihdr.push_back(0);         // compression
    ihdr.push_back(0);         // filter
    ihdr.push_back(0);         // interlace
    appendChunk(png, "IHDR", ihdr.data(), ihdr.size());
    appendChunk(png, "IDAT", compressed.data(), compressed.size());
    appendChunk(png, "IEND", nullptr, 0);

    std::string tmp = path + ".tmp";
    FILE *f = std::fopen(tmp.c_str(), "wb");
    if (!f) {
        if (err) *err = "fopen failed: " + tmp;
        return false;
    }
    size_t written = std::fwrite(png.data(), 1, png.size(), f);
    std::fclose(f);
    if (written != png.size()) {
        std::remove(tmp.c_str());
        if (err) *err = "fwrite incomplete";
        return false;
    }
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        std::remove(tmp.c_str());
        if (err) *err = "rename failed";
        return false;
    }
    return true;
}

} // namespace

bool writeGrayPng(const std::string &path,
                  uint32_t width,
                  uint32_t height,
                  const uint8_t *yPlane,
                  uint32_t yPitch,
                  std::string *err) {
    if (!width || !height || !yPlane) {
        if (err) *err = "invalid gray image";
        return false;
    }
    std::vector<uint8_t> raw(static_cast<size_t>(height) * (1 + width));
    for (uint32_t y = 0; y < height; y++) {
        uint8_t *dst = raw.data() + static_cast<size_t>(y) * (1 + width);
        dst[0] = 0;
        const uint8_t *src = yPlane + static_cast<size_t>(y) * yPitch;
        std::copy(src, src + width, dst + 1);
    }
    return encodePng(path, width, height, 0, raw, err);
}

bool writeNv12Png(const std::string &path,
                  uint32_t width,
                  uint32_t height,
                  const uint8_t *yPlane,
                  uint32_t yPitch,
                  const uint8_t *uvPlane,
                  uint32_t uvPitch,
                  std::string *err) {
    if (!width || !height || !yPlane || !uvPlane) {
        if (err) *err = "invalid nv12 image";
        return false;
    }
    std::vector<uint8_t> raw(static_cast<size_t>(height) * (1 + width * 3));
    for (uint32_t y = 0; y < height; y++) {
        uint8_t *dst = raw.data() + static_cast<size_t>(y) * (1 + width * 3);
        dst[0] = 0;
        const uint8_t *yRow = yPlane + static_cast<size_t>(y) * yPitch;
        const uint8_t *uvRow = uvPlane + static_cast<size_t>(y / 2) * uvPitch;
        for (uint32_t x = 0; x < width; x++) {
            int Y = static_cast<int>(yRow[x]) - 16;
            int U = static_cast<int>(uvRow[(x & ~1u)]) - 128;
            int V = static_cast<int>(uvRow[(x & ~1u) + 1]) - 128;
            int c = 298 * std::max(0, Y);
            dst[1 + x * 3 + 0] = clampByte((c + 409 * V + 128) >> 8);
            dst[1 + x * 3 + 1] = clampByte((c - 100 * U - 208 * V + 128) >> 8);
            dst[1 + x * 3 + 2] = clampByte((c + 516 * U + 128) >> 8);
        }
    }
    return encodePng(path, width, height, 2, raw, err);
}

} // namespace pg
