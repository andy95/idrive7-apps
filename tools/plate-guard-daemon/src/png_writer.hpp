#pragma once
#include <cstdint>
#include <string>

namespace pg {

// Write a standard 24-bit RGB PNG from an NV12 frame (Y + interleaved UV).
bool writeNv12Png(const std::string &path,
                  uint32_t width,
                  uint32_t height,
                  const uint8_t *yPlane,
                  uint32_t yPitch,
                  const uint8_t *uvPlane,
                  uint32_t uvPitch,
                  std::string *err);

// Write an 8-bit grayscale PNG from a Y plane.
bool writeGrayPng(const std::string &path,
                  uint32_t width,
                  uint32_t height,
                  const uint8_t *yPlane,
                  uint32_t yPitch,
                  std::string *err);

} // namespace pg
