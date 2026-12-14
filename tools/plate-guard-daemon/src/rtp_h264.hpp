#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace pg {

struct AccessUnit {
    uint32_t rtpTimestamp = 0;
    uint32_t ssrc = 0;
    bool damaged = false;
    std::vector<uint8_t> annexB; // 00 00 00 01 prefixed NALs
};

struct RtpStats {
    uint64_t packets = 0;
    uint64_t bytes = 0;
    uint64_t gaps = 0;
    uint64_t lostPackets = 0;
    uint64_t badPackets = 0;
    uint64_t droppedFrags = 0;
    uint64_t accessUnits = 0;
};

class RtpH264Depacketizer {
public:
    using AuCallback = std::function<void(const AccessUnit &)>;

    bool pushPacket(const uint8_t *pkt, size_t len, const AuCallback &cb);
    void flush(const AuCallback &cb);
    void reset();

    const RtpStats &stats() const { return stats_; }

private:
    static constexpr size_t kMaxFuBytes = 4 * 1024 * 1024;
    static constexpr size_t kMaxAuBytes = 8 * 1024 * 1024;

    void appendNal(const uint8_t *nal, size_t len);
    void emitAu(const AuCallback &cb);
    void dropFu();

    RtpStats stats_;
    bool haveSeq_ = false;
    uint16_t lastSeq_ = 0;
    bool haveTs_ = false;
    uint32_t lastTs_ = 0;
    uint32_t lastSsrc_ = 0;

    bool inFu_ = false;
    std::vector<uint8_t> fuBuf_;
    std::vector<uint8_t> auBuf_;
    bool auHasVcl_ = false;
    bool auDamaged_ = false;
};

} // namespace pg
