#include "avb_source.hpp"
#include <cstdio>
#include <dlfcn.h>
#include <unistd.h>

namespace pg {

namespace {
struct IasAvbPacket {
    uint32_t size;
    void *data;
};
} // namespace

AvbSource::~AvbSource() {
    stop();
    if (dlHandle_) {
        dlclose(dlHandle_);
        dlHandle_ = nullptr;
    }
}

void AvbSource::onAvbPacket(void *handle, const void *pkt, void *user) {
    (void)handle;
    auto *self = static_cast<AvbSource *>(user);
    const auto *p = static_cast<const IasAvbPacket *>(pkt);
    if (!self) return;
    std::lock_guard<std::mutex> lk(self->cbMutex_);
    if (!self->running_.load() || !p || !p->data || p->size == 0) return;
    if (self->cb_) self->cb_(static_cast<const uint8_t *>(p->data), p->size);
}

bool AvbSource::start(const std::string &streamRole, PacketCallback cb, std::string *err) {
    stop();
    if (!dlHandle_) {
        dlHandle_ = dlopen("libias-media_transport-avb_ufipc_bridge.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!dlHandle_) {
            if (err) {
                const char *dlErr = dlerror();
                *err = std::string("dlopen libias-media_transport-avb_ufipc_bridge.so.1 failed: ") + (dlErr ? dlErr : "unknown");
            }
            return false;
        }
        fnCreate_ = reinterpret_cast<decltype(fnCreate_)>(dlsym(dlHandle_, "ias_avbbridge_create_receiver"));
        fnRegister_ = reinterpret_cast<decltype(fnRegister_)>(dlsym(dlHandle_, "ias_avbbridge_register_H264_cb"));
        fnDestroy_ = reinterpret_cast<decltype(fnDestroy_)>(dlsym(dlHandle_, "ias_avbbridge_destroy_receiver"));
        if (!fnCreate_ || !fnRegister_ || !fnDestroy_) {
            if (err) *err = "dlsym ias_avbbridge_* failed";
            return false;
        }
    }

    cb_ = std::move(cb);
    char name[64];
    std::snprintf(name, sizeof(name), "pg.avb.%d", static_cast<int>(getpid()));
    rxHandle_ = fnCreate_(name, streamRole.c_str());
    if (!rxHandle_) {
        if (err) *err = "ias_avbbridge_create_receiver failed for " + streamRole;
        return false;
    }

    running_.store(true);
    int rc = fnRegister_(rxHandle_, &AvbSource::onAvbPacket, this);
    if (rc != 0) {
        running_.store(false);
        fnDestroy_(rxHandle_);
        rxHandle_ = nullptr;
        if (err) *err = "ias_avbbridge_register_H264_cb returned " + std::to_string(rc);
        return false;
    }
    return true;
}

void AvbSource::stop() {
    if (!running_.exchange(false)) return;
    {
        std::lock_guard<std::mutex> lk(cbMutex_);
    }
    if (rxHandle_ && fnDestroy_) {
        fnDestroy_(rxHandle_);
        rxHandle_ = nullptr;
    }
}

} // namespace pg
