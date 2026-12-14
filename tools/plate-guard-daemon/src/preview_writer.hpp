#pragma once
#include <cstdint>
#include <string>

namespace pg {

// Downscale an NV12 Y plane to a grayscale PGM (P5) preview file (atomically written).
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
                      std::string *err);

} // namespace pg
