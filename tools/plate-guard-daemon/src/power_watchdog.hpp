#pragma once
#include <cstdint>
#include <string>

namespace pg {

enum class PowerMode {
    Standby,
    Active
};

class PowerWatchdog {
public:
    static constexpr int64_t kDefaultHeartbeatTimeoutMs = 12000;
    static constexpr int64_t kDefaultAvbTimeoutMs = 7000;

    explicit PowerWatchdog(int64_t heartbeatTimeoutMs = kDefaultHeartbeatTimeoutMs,
                           int64_t avbTimeoutMs = kDefaultAvbTimeoutMs)
        : hbTimeoutMs_(heartbeatTimeoutMs), avbTimeoutMs_(avbTimeoutMs) {}

    PowerMode mode() const { return mode_; }
    bool isActive() const { return mode_ == PowerMode::Active; }
    const std::string &reason() const { return reason_; }
    int64_t lastHeartbeatMs() const { return lastHeartbeatMs_; }
    int64_t lastAvbPacketMs() const { return lastAvbPacketMs_; }
    int64_t activeSinceMs() const { return activeSinceMs_; }

    void activate(int64_t nowMs) {
        mode_ = PowerMode::Active;
        reason_ = "aktywny";
        activeSinceMs_ = nowMs;
        lastHeartbeatMs_ = nowMs;
        lastAvbPacketMs_ = 0;
    }

    void onHeartbeat(int64_t nowMs) {
        if (mode_ == PowerMode::Active) {
            lastHeartbeatMs_ = nowMs;
        }
    }

    void onAvbPacket(int64_t nowMs) {
        if (mode_ == PowerMode::Active) {
            lastAvbPacketMs_ = nowMs;
        }
    }

    void forceStandby(const std::string &reason = "zaplon OFF") {
        mode_ = PowerMode::Standby;
        reason_ = reason.empty() ? "reczny" : reason;
    }

    // Returns true if watchdog just forced a transition Active -> Standby.
    bool evaluate(int64_t nowMs) {
        if (mode_ != PowerMode::Active) return false;

        if (hbTimeoutMs_ > 0 && (nowMs - lastHeartbeatMs_) >= hbTimeoutMs_) {
            mode_ = PowerMode::Standby;
            reason_ = "brak heartbeat";
            return true;
        }

        const int64_t refAvbMs = (lastAvbPacketMs_ > 0) ? lastAvbPacketMs_ : activeSinceMs_;
        if (avbTimeoutMs_ > 0 && (nowMs - refAvbMs) >= avbTimeoutMs_) {
            mode_ = PowerMode::Standby;
            reason_ = "brak AVB";
            return true;
        }

        return false;
    }

private:
    int64_t hbTimeoutMs_ = kDefaultHeartbeatTimeoutMs;
    int64_t avbTimeoutMs_ = kDefaultAvbTimeoutMs;
    PowerMode mode_ = PowerMode::Standby;
    std::string reason_ = "init";
    int64_t activeSinceMs_ = 0;
    int64_t lastHeartbeatMs_ = 0;
    int64_t lastAvbPacketMs_ = 0;
};

} // namespace pg
