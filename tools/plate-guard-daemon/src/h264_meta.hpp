#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pg {

struct SpsInfo {
    bool valid = false;
    uint32_t profileIdc = 0;
    uint32_t levelIdc = 0;
    uint32_t codedWidth = 0;
    uint32_t codedHeight = 0;
    uint32_t width = 0;
    uint32_t height = 0;
};

struct AuMeta {
    bool hasSps = false;
    bool hasIdr = false;
    bool hasSei = false;
    SpsInfo sps;
    int seiType = -1;
    std::string seiHex;       // raw SEI RBSP hex (up to 64 bytes) for diagnostics
    int inferredApp = -1;     // if BMW ICAM metadata SEI is present
    int inferredMode = -1;    // mode tag if detected in SEI (e.g. 50 = MODE_MOSAIK)
    int inferredPersp = -1;   // perspective tag if detected in SEI
};

// Parse an Annex-B Access Unit buffer (00 00 00 01 or 00 00 01 prefixed NALs).
AuMeta parseAccessUnitMeta(const uint8_t *annexB, size_t len);
SpsInfo parseSpsNal(const uint8_t *nal, size_t len);

} // namespace pg
