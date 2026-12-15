#pragma once
#include <cstdint>
#include <string>

namespace pg {

struct PreviewExtra {
    std::string camTag = "front";
    bool zoom1to1 = false;
    bool hasBox = false;
    uint32_t boxX = 0;
    uint32_t boxY = 0;
    uint32_t boxW = 0;
    uint32_t boxH = 0;
    std::string ocrPlate;
    double ocrConf = 0.0;
};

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
                      const PreviewExtra &extra = PreviewExtra{});

} // namespace pg
