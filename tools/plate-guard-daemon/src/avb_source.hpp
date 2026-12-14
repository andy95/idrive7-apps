#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

namespace pg {

class AvbSource {
public:
    using PacketCallback = std::function<void(const uint8_t *data, size_t len)>;

    AvbSource() = default;
    ~AvbSource();

    AvbSource(const AvbSource &) = delete;
    AvbSource &operator=(const AvbSource &) = delete;

    bool start(const std::string &streamRole, PacketCallback cb, std::string *err);
    void stop();
    bool isRunning() const { return running_.load(); }

private:
    static void onAvbPacket(void *handle, const void *pkt, void *user);

    void *dlHandle_ = nullptr;
    void *rxHandle_ = nullptr;
    void *(*fnCreate_)(const char *, const char *) = nullptr;
    int (*fnRegister_)(void *, void (*)(void *, const void *, void *), void *) = nullptr;
    void (*fnDestroy_)(void *) = nullptr;

    std::mutex cbMutex_;
    std::atomic<bool> running_{false};
    PacketCallback cb_;
};

} // namespace pg
