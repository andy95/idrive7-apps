#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace pg {

struct DecodedFrame {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t yPitch = 0;
    uint32_t uvPitch = 0;
    const uint8_t *yPlane = nullptr;
    const uint8_t *uvPlane = nullptr; // interleaved NV12 UV (may be nullptr if gray)
};

class MsdkDecoder {
public:
    using FrameCallback = std::function<void(const DecodedFrame &)>;

    MsdkDecoder();
    ~MsdkDecoder();

    MsdkDecoder(const MsdkDecoder &) = delete;
    MsdkDecoder &operator=(const MsdkDecoder &) = delete;

    bool init(std::string *err);
    void close();
    bool isReady() const;

    // Feed an Annex-B Access Unit (must begin with SPS on sequence start).
    bool decodeAccessUnit(const uint8_t *annexB, size_t len, const FrameCallback &cb, std::string *err);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pg
