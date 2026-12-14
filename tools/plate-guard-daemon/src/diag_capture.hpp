#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace pg {

struct CapturedFrameInfo {
    std::string file;
    uint32_t width = 0;
    uint32_t height = 0;
    double fps = 0.0;
    int seiApp = -1;
    int seiPersp = -1;
    std::string seiHex;
    uint64_t timestampSec = 0;
    std::string modeTag;
    uint64_t seq = 0;
};

class DiagCapture {
public:
    explicit DiagCapture(std::string dir = "/var/opt/plate-guard/captures");

    void setDir(const std::string &dir) { dir_ = dir; }
    const std::string &dir() const { return dir_; }

    void startCapture(int count, const std::string &modeTag);
    bool active() const { return remaining_ > 0; }
    int remaining() const { return remaining_; }

    bool saveFrameIfNeeded(uint32_t width,
                           uint32_t height,
                           const uint8_t *yPlane,
                           uint32_t yPitch,
                           const uint8_t *uvPlane,
                           uint32_t uvPitch,
                           double fps,
                           int seiApp,
                           int seiPersp,
                           const std::string &seiHex);

    const std::vector<CapturedFrameInfo> &history() const { return saved_; }

private:
    void pruneOldFiles();
    void writeMetadataJson();

    std::string dir_;
    std::string modeTag_ = "front_rear";
    int remaining_ = 0;
    uint64_t seq_ = 0;
    std::vector<CapturedFrameInfo> saved_;
};

} // namespace pg
