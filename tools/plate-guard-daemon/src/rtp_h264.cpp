#include "rtp_h264.hpp"

namespace pg {

namespace {
inline bool isVclNal(uint8_t nalHeader) {
    uint8_t t = nalHeader & 0x1F;
    return t >= 1 && t <= 5;
}
} // namespace

void RtpH264Depacketizer::reset() {
    haveSeq_ = false;
    lastSeq_ = 0;
    haveTs_ = false;
    lastTs_ = 0;
    lastSsrc_ = 0;
    dropFu();
    auBuf_.clear();
    auHasVcl_ = false;
    auDamaged_ = false;
}

void RtpH264Depacketizer::dropFu() {
    inFu_ = false;
    fuBuf_.clear();
}

void RtpH264Depacketizer::appendNal(const uint8_t *nal, size_t len) {
    if (!nal || len == 0) return;
    if (auBuf_.size() + 4 + len > kMaxAuBytes) {
        auDamaged_ = true;
        return;
    }
    static const uint8_t sc[4] = {0, 0, 0, 1};
    auBuf_.insert(auBuf_.end(), sc, sc + 4);
    auBuf_.insert(auBuf_.end(), nal, nal + len);
    if (isVclNal(nal[0])) auHasVcl_ = true;
}

void RtpH264Depacketizer::emitAu(const AuCallback &cb) {
    if (!auBuf_.empty() && auHasVcl_) {
        AccessUnit au;
        au.rtpTimestamp = lastTs_;
        au.ssrc = lastSsrc_;
        au.damaged = auDamaged_;
        au.annexB = std::move(auBuf_);
        stats_.accessUnits++;
        if (cb) cb(au);
    }
    auBuf_.clear();
    auHasVcl_ = false;
    auDamaged_ = false;
}

void RtpH264Depacketizer::flush(const AuCallback &cb) {
    dropFu();
    emitAu(cb);
}

bool RtpH264Depacketizer::pushPacket(const uint8_t *pkt, size_t len, const AuCallback &cb) {
    if (!pkt || len < 12 || (pkt[0] >> 6) != 2) {
        stats_.badPackets++;
        return false;
    }
    size_t head = 12 + 4 * static_cast<size_t>(pkt[0] & 0x0F);
    if (pkt[0] & 0x10) {
        if (len < head + 4) {
            stats_.badPackets++;
            return false;
        }
        size_t extWords = static_cast<size_t>(pkt[head + 2] << 8 | pkt[head + 3]);
        head += 4 + 4 * extWords;
    }
    size_t end = len;
    if (pkt[0] & 0x20) {
        size_t pad = pkt[len - 1];
        if (pad == 0 || pad > len) {
            stats_.badPackets++;
            return false;
        }
        end = len - pad;
    }
    if (head >= end) {
        stats_.badPackets++;
        return false;
    }

    const bool marker = (pkt[1] & 0x80) != 0;
    const uint16_t seq = static_cast<uint16_t>((pkt[2] << 8) | pkt[3]);
    const uint32_t ts = (static_cast<uint32_t>(pkt[4]) << 24) |
                        (static_cast<uint32_t>(pkt[5]) << 16) |
                        (static_cast<uint32_t>(pkt[6]) << 8) |
                        static_cast<uint32_t>(pkt[7]);
    const uint32_t ssrc = (static_cast<uint32_t>(pkt[8]) << 24) |
                          (static_cast<uint32_t>(pkt[9]) << 16) |
                          (static_cast<uint32_t>(pkt[10]) << 8) |
                          static_cast<uint32_t>(pkt[11]);

    stats_.packets++;
    stats_.bytes += len;

    if (haveSeq_ && seq == lastSeq_ && ts == lastTs_) {
        stats_.droppedFrags++;
        return true;
    }
    if (haveSeq_ && seq != static_cast<uint16_t>(lastSeq_ + 1)) {
        uint16_t lost = static_cast<uint16_t>(seq - static_cast<uint16_t>(lastSeq_ + 1));
        stats_.gaps++;
        stats_.lostPackets += lost;
        dropFu();
        auDamaged_ = true;
    }
    lastSeq_ = seq;
    haveSeq_ = true;

    if (haveTs_ && (ts != lastTs_ || ssrc != lastSsrc_)) {
        dropFu();
        emitAu(cb);
    }
    lastTs_ = ts;
    lastSsrc_ = ssrc;
    haveTs_ = true;

    const uint8_t *p = pkt + head;
    const size_t n = end - head;
    if (p[0] & 0x80) {
        stats_.badPackets++;
        return false;
    }
    const uint8_t nalType = p[0] & 0x1F;
    bool ok = true;

    if (nalType >= 1 && nalType <= 23) {
        dropFu();
        appendNal(p, n);
    } else if (nalType == 24) {
        // STAP-A
        dropFu();
        size_t off = 1;
        while (off < n) {
            if (off + 2 > n) { ok = false; break; }
            size_t sz = static_cast<size_t>((p[off] << 8) | p[off + 1]);
            off += 2;
            if (sz == 0 || off + sz > n) { ok = false; break; }
            appendNal(p + off, sz);
            off += sz;
        }
    } else if (nalType == 28) {
        // FU-A
        if (n < 2) {
            ok = false;
        } else {
            const bool start = (p[1] & 0x80) != 0;
            const bool last = (p[1] & 0x40) != 0;
            const uint8_t hdr = static_cast<uint8_t>((p[0] & 0xE0) | (p[1] & 0x1F));
            if (start) {
                dropFu();
                fuBuf_.push_back(hdr);
                inFu_ = true;
            } else if (!inFu_ || fuBuf_.empty() || fuBuf_[0] != hdr) {
                dropFu();
                stats_.droppedFrags++;
                auDamaged_ = true;
            }
            if (inFu_) {
                if (fuBuf_.size() + (n - 2) > kMaxFuBytes) {
                    dropFu();
                    auDamaged_ = true;
                } else {
                    fuBuf_.insert(fuBuf_.end(), p + 2, p + n);
                    if (last) {
                        appendNal(fuBuf_.data(), fuBuf_.size());
                        dropFu();
                    }
                }
            }
        }
    } else {
        stats_.droppedFrags++;
    }

    if (marker && auHasVcl_) {
        emitAu(cb);
    }
    if (!ok) stats_.badPackets++;
    return ok;
}

} // namespace pg
