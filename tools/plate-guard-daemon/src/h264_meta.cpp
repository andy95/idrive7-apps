#include "h264_meta.hpp"
#include <algorithm>
#include <cstdio>

namespace pg {

namespace {

std::vector<uint8_t> removeEmulationBytes(const uint8_t *data, size_t len) {
    std::vector<uint8_t> rbsp;
    rbsp.reserve(len);
    for (size_t i = 0; i < len; i++) {
        if (i + 2 < len && data[i] == 0x00 && data[i + 1] == 0x00 && data[i + 2] == 0x03) {
            rbsp.push_back(0x00);
            rbsp.push_back(0x00);
            i += 2;
        } else {
            rbsp.push_back(data[i]);
        }
    }
    return rbsp;
}

class BitReader {
public:
    BitReader(const uint8_t *data, size_t len) : data_(data), len_(len) {}

    bool readBit(uint32_t *out) {
        if ((bitPos_ >> 3) >= len_) return false;
        *out = (data_[bitPos_ >> 3] >> (7 - (bitPos_ & 7))) & 1u;
        bitPos_++;
        return true;
    }

    bool readBits(int n, uint32_t *out) {
        uint32_t v = 0;
        for (int i = 0; i < n; i++) {
            uint32_t b = 0;
            if (!readBit(&b)) return false;
            v = (v << 1) | b;
        }
        *out = v;
        return true;
    }

    bool skipBits(int n) {
        if (bitPos_ + static_cast<size_t>(n) > len_ * 8) return false;
        bitPos_ += static_cast<size_t>(n);
        return true;
    }

    bool readUe(uint32_t *out) {
        int zeros = 0;
        uint32_t b = 0;
        while (true) {
            if (!readBit(&b)) return false;
            if (b == 0) {
                zeros++;
                if (zeros > 31) return false;
            } else {
                break;
            }
        }
        uint32_t suf = 0;
        if (zeros > 0 && !readBits(zeros, &suf)) return false;
        *out = ((1u << zeros) - 1u) + suf;
        return true;
    }

    bool readSe(int32_t *out) {
        uint32_t v = 0;
        if (!readUe(&v)) return false;
        int32_t mag = static_cast<int32_t>((v + 1u) >> 1);
        *out = (v & 1u) ? mag : -mag;
        return true;
    }

private:
    const uint8_t *data_;
    size_t len_;
    size_t bitPos_ = 0;
};

std::string toHex(const uint8_t *data, size_t len, size_t maxBytes = 64) {
    static const char kHex[] = "0123456789abcdef";
    size_t n = std::min(len, maxBytes);
    std::string s;
    s.reserve(n * 2);
    for (size_t i = 0; i < n; i++) {
        s.push_back(kHex[(data[i] >> 4) & 0xF]);
        s.push_back(kHex[data[i] & 0xF]);
    }
    return s;
}

} // namespace

SpsInfo parseSpsNal(const uint8_t *nal, size_t len) {
    SpsInfo info;
    if (!nal || len < 4 || (nal[0] & 0x1F) != 7) return info;

    std::vector<uint8_t> rbsp = removeEmulationBytes(nal + 1, len - 1);
    BitReader br(rbsp.data(), rbsp.size());

    uint32_t profile = 0, constraints = 0, level = 0, spsId = 0;
    if (!br.readBits(8, &profile) || !br.readBits(8, &constraints) || !br.readBits(8, &level)) return info;
    if (!br.readUe(&spsId)) return info;

    uint32_t chromaFormat = 1;
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 ||
        profile == 44 || profile == 83 || profile == 86 || profile == 118 ||
        profile == 128 || profile == 138 || profile == 139 || profile == 134) {
        if (!br.readUe(&chromaFormat)) return info;
        if (chromaFormat == 3) {
            uint32_t sep = 0;
            if (!br.readBit(&sep)) return info;
        }
        uint32_t bitDepthLuma = 0, bitDepthChroma = 0, qpZero = 0, scalingPresent = 0;
        if (!br.readUe(&bitDepthLuma) || !br.readUe(&bitDepthChroma) ||
            !br.readBit(&qpZero) || !br.readBit(&scalingPresent)) return info;
        if (scalingPresent) {
            int count = (chromaFormat != 3) ? 8 : 12;
            for (int i = 0; i < count; i++) {
                uint32_t listPresent = 0;
                if (!br.readBit(&listPresent)) return info;
                if (listPresent) {
                    int size = (i < 6) ? 16 : 64;
                    int lastScale = 8, nextScale = 8;
                    for (int j = 0; j < size; j++) {
                        if (nextScale != 0) {
                            int32_t delta = 0;
                            if (!br.readSe(&delta)) return info;
                            nextScale = (lastScale + delta + 256) % 256;
                        }
                        lastScale = (nextScale == 0) ? lastScale : nextScale;
                    }
                }
            }
        }
    }

    uint32_t log2MaxFrameNum = 0, pocType = 0;
    if (!br.readUe(&log2MaxFrameNum) || !br.readUe(&pocType)) return info;
    if (pocType == 0) {
        uint32_t log2MaxPoc = 0;
        if (!br.readUe(&log2MaxPoc)) return info;
    } else if (pocType == 1) {
        uint32_t deltaAlwaysZero = 0, numRefFramesInPoc = 0;
        int32_t offsetNonRef = 0, offsetTopBottom = 0;
        if (!br.readBit(&deltaAlwaysZero) || !br.readSe(&offsetNonRef) ||
            !br.readSe(&offsetTopBottom) || !br.readUe(&numRefFramesInPoc)) return info;
        for (uint32_t i = 0; i < numRefFramesInPoc; i++) {
            int32_t tmp = 0;
            if (!br.readSe(&tmp)) return info;
        }
    }

    uint32_t maxNumRef = 0, gapsAllowed = 0, picWidthMbsMinus1 = 0, picHeightMapUnitsMinus1 = 0, frameMbsOnly = 0;
    if (!br.readUe(&maxNumRef) || !br.readBit(&gapsAllowed) ||
        !br.readUe(&picWidthMbsMinus1) || !br.readUe(&picHeightMapUnitsMinus1) ||
        !br.readBit(&frameMbsOnly)) return info;

    if (!frameMbsOnly) {
        uint32_t mbAdaptive = 0;
        if (!br.readBit(&mbAdaptive)) return info;
    }
    uint32_t direct8x8 = 0, frameCropping = 0;
    if (!br.readBit(&direct8x8) || !br.readBit(&frameCropping)) return info;

    uint32_t cropL = 0, cropR = 0, cropT = 0, cropB = 0;
    if (frameCropping) {
        if (!br.readUe(&cropL) || !br.readUe(&cropR) || !br.readUe(&cropT) || !br.readUe(&cropB)) return info;
    }

    uint32_t codedW = (picWidthMbsMinus1 + 1u) * 16u;
    uint32_t codedH = (2u - frameMbsOnly) * (picHeightMapUnitsMinus1 + 1u) * 16u;
    uint32_t cropUnitX = (chromaFormat == 0) ? 1u : 2u;
    uint32_t cropUnitY = (chromaFormat == 0 ? 1u : 2u) * (2u - frameMbsOnly);
    uint32_t subX = (cropL + cropR) * cropUnitX;
    uint32_t subY = (cropT + cropB) * cropUnitY;

    info.valid = true;
    info.profileIdc = profile;
    info.levelIdc = level;
    info.codedWidth = codedW;
    info.codedHeight = codedH;
    info.width = (subX < codedW) ? (codedW - subX) : codedW;
    info.height = (subY < codedH) ? (codedH - subY) : codedH;
    return info;
}

AuMeta parseAccessUnitMeta(const uint8_t *annexB, size_t len) {
    AuMeta meta;
    if (!annexB || len < 4) return meta;

    size_t i = 0;
    auto findStartCode = [&](size_t from, size_t *scPos, size_t *scLen) -> bool {
        for (size_t p = from; p + 3 <= len; p++) {
            if (annexB[p] == 0 && annexB[p + 1] == 0) {
                if (annexB[p + 2] == 1) {
                    *scPos = p;
                    *scLen = 3;
                    return true;
                }
                if (p + 3 < len && annexB[p + 2] == 0 && annexB[p + 3] == 1) {
                    *scPos = p;
                    *scLen = 4;
                    return true;
                }
            }
        }
        return false;
    };

    size_t scPos = 0, scLen = 0;
    if (!findStartCode(0, &scPos, &scLen)) return meta;
    i = scPos + scLen;

    while (i < len) {
        size_t nextPos = 0, nextLen = 0;
        bool hasNext = findStartCode(i, &nextPos, &nextLen);
        size_t nalEnd = hasNext ? nextPos : len;
        while (nalEnd > i && annexB[nalEnd - 1] == 0) nalEnd--;

        if (nalEnd > i) {
            const uint8_t *nal = annexB + i;
            size_t nalLen = nalEnd - i;
            uint8_t nalType = nal[0] & 0x1F;
            if (nalType == 5) meta.hasIdr = true;
            else if (nalType == 7) {
                SpsInfo sps = parseSpsNal(nal, nalLen);
                if (sps.valid) {
                    meta.hasSps = true;
                    meta.sps = sps;
                }
            } else if (nalType == 6 && nalLen > 1) {
                std::vector<uint8_t> rbsp = removeEmulationBytes(nal + 1, nalLen - 1);
                meta.hasSei = true;
                if (meta.seiHex.empty()) meta.seiHex = toHex(rbsp.data(), rbsp.size(), 64);

                size_t p = 0;
                while (p < rbsp.size() && rbsp[p] != 0x80) {
                    int pType = 0;
                    while (p < rbsp.size() && rbsp[p] == 0xFF) { pType += 255; p++; }
                    if (p >= rbsp.size()) break;
                    pType += rbsp[p++];

                    int pSize = 0;
                    while (p < rbsp.size() && rbsp[p] == 0xFF) { pSize += 255; p++; }
                    if (p >= rbsp.size()) break;
                    pSize += rbsp[p++];

                    if (p + static_cast<size_t>(pSize) > rbsp.size()) break;
                    if (meta.seiType < 0) meta.seiType = pType;

                    // user_data_unregistered (type 5): 16-byte UUID + payload.
                    // BMW G30 ICAM SEI payload after UUID starts with:
                    //   [0]=0x13 (tag/ver), [1]=app (0x33=51 DR_ACTIVE), [2]=mode (0x32=50 MODE_MOSAIK), [3]=perspective
                    if (pType == 5 && pSize >= 18) {
                        const uint8_t *pay = rbsp.data() + p + 16;
                        int payLen = pSize - 16;
                        if (payLen >= 4 && (pay[0] == 0x13 || pay[0] == 0x14) &&
                            (pay[1] == 50 || pay[1] == 51 || pay[1] == 52 || pay[1] == 0)) {
                            meta.inferredApp = pay[1];
                            meta.inferredMode = pay[2];
                            meta.inferredPersp = pay[3];
                        } else if (payLen >= 3 && (pay[0] == 50 || pay[0] == 51 || pay[0] == 52) &&
                                   (pay[1] == 50 || pay[1] == 0 || pay[1] == 1)) {
                            meta.inferredApp = pay[0];
                            meta.inferredMode = pay[1];
                            meta.inferredPersp = pay[2];
                        } else if (payLen >= 2) {
                            if (pay[0] == 50 || pay[0] == 51 || pay[0] == 52 || pay[0] == 0) {
                                meta.inferredApp = pay[0];
                                meta.inferredPersp = pay[1];
                            } else if (payLen >= 3 && (pay[1] == 50 || pay[1] == 51 || pay[1] == 52)) {
                                meta.inferredApp = pay[1];
                                meta.inferredPersp = pay[2];
                            }
                        }
                    }
                    p += static_cast<size_t>(pSize);
                }
            }
        }

        if (!hasNext) break;
        i = nextPos + nextLen;
    }
    return meta;
}

} // namespace pg
