#include "alpr_detector.hpp"
#include "alpr_preproc.hpp"
#include "avb_source.hpp"
#include "diag_capture.hpp"
#include "h264_meta.hpp"
#include "ipc_server.hpp"
#include "msdk_decoder.hpp"
#include "preview_writer.hpp"
#include "rtp_h264.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

std::atomic<bool> g_stop{false};

void handleSignal(int) {
    g_stop.store(true);
}

std::string extractJsonString(const std::string &line, const std::string &key) {
    std::string needle = "\"" + key + "\"";
    size_t pos = line.find(needle);
    if (pos == std::string::npos) return "";
    size_t colon = line.find(':', pos + needle.size());
    if (colon == std::string::npos) return "";
    size_t q1 = line.find('"', colon + 1);
    if (q1 == std::string::npos) return "";
    size_t q2 = line.find('"', q1 + 1);
    if (q2 == std::string::npos) return "";
    return line.substr(q1 + 1, q2 - q1 - 1);
}

int extractJsonInt(const std::string &line, const std::string &key, int fallback) {
    std::string needle = "\"" + key + "\"";
    size_t pos = line.find(needle);
    if (pos == std::string::npos) return fallback;
    size_t colon = line.find(':', pos + needle.size());
    if (colon == std::string::npos) return fallback;
    const char *p = line.c_str() + colon + 1;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '-' || (*p >= '0' && *p <= '9')) {
        return std::atoi(p);
    }
    return fallback;
}

bool extractJsonBool(const std::string &line, const std::string &key, bool fallback) {
    std::string needle = "\"" + key + "\"";
    size_t pos = line.find(needle);
    if (pos == std::string::npos) return fallback;
    size_t colon = line.find(':', pos + needle.size());
    if (colon == std::string::npos) return fallback;
    const char *p = line.c_str() + colon + 1;
    while (*p == ' ' || *p == '\t') p++;
    if (std::strncmp(p, "true", 4) == 0 || *p == '1') return true;
    if (std::strncmp(p, "false", 5) == 0 || *p == '0') return false;
    return fallback;
}

std::string jsonEscape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '"' || c == '\\') out.push_back('\\');
        if (static_cast<unsigned char>(c) >= 0x20) out.push_back(c);
    }
    return out;
}

struct RuntimeStats {
    bool avbUp = false;
    bool msdkUp = false;
    uint32_t spsW = 0;
    uint32_t spsH = 0;
    uint32_t decW = 0;
    uint32_t decH = 0;
    double fps = 0.0;
    int lastApp = -1;
    int lastMode = -1;
    int lastPersp = -1;
    std::string lastSeiHex;
    std::map<int, uint64_t> perspCounts;
    uint64_t decodedFrames = 0;
    uint64_t frontFrames = 0;
    uint64_t rearFrames = 0;
    uint64_t otherCamFrames = 0;
    uint64_t decodeErrors = 0;
    std::string lastError;
    std::string cameraMode = "front_rear";
    std::string requestedCam = "front";
    std::string lastPreviewCam;
    bool switchPending = false;
    int speedKmh = 0;
    std::string previewPath = "/run/plate-guard/preview.pgm";
    std::string frontPreviewPath = "/run/plate-guard/preview_front.pgm";
    std::string rearPreviewPath = "/run/plate-guard/preview_rear.pgm";
    bool previewEnabled = false;
    bool previewZoom1to1 = false;
    bool snapshotPending = false;
    uint32_t previewIntervalMs = 900;
    uint64_t previewSeq = 0;
    uint64_t frontPreviewSeq = 0;
    uint64_t rearPreviewSeq = 0;
    uint32_t previewW = 0;
    uint32_t previewH = 0;
    double previewSplitRatio = 1.0;

    struct CamOcrState {
        std::string plate;
        double conf = 0.0;
        uint32_t x = 0, y = 0, w = 0, h = 0;
        std::chrono::steady_clock::time_point at{};
        bool hasRecent(std::chrono::steady_clock::time_point now) const {
            return !plate.empty() && w > 0 && h > 0 &&
                   std::chrono::duration_cast<std::chrono::milliseconds>(now - at).count() < 2500;
        }
    };
    CamOcrState frontOcr;
    CamOcrState rearOcr;
    CamOcrState otherOcr;
    std::string lastOcrPlate;
    std::string lastOcrCam;
    double lastOcrConf = 0.0;
    uint64_t ocrRuns = 0;
    uint64_t ocrHits = 0;
};

std::string deriveSiblingPath(const std::string &basePath, const std::string &filename) {
    auto slash = basePath.rfind('/');
    if (slash == std::string::npos) return filename;
    return basePath.substr(0, slash + 1) + filename;
}

std::string resolveFrameCam(const RuntimeStats &st) {
    if (st.cameraMode == "front_only") return "front";
    if (st.cameraMode == "rear_only") return "rear";
    if (st.cameraMode == "all_cams") return "all";
    // On G30 in front_rear mode we toggle ICAM 1 <-> 2; SEI persp may report 1/2/6 or fixed 50.
    if (st.lastPersp == 1) return "front";
    if (st.lastPersp == 2 || st.lastPersp == 6) return "rear";
    return st.requestedCam == "rear" ? "rear" : "front";
}

std::string buildOcrJson(const pg::PlateDetection &det, const std::string &cam, int speedKmh) {
    std::ostringstream oss;
    oss << "{\"type\":\"ocr\""
        << ",\"plate\":\"" << jsonEscape(det.plate) << "\""
        << ",\"camera\":\"" << jsonEscape(cam) << "\""
        << ",\"conf\":" << det.confidence
        << ",\"speedKmh\":" << speedKmh
        << ",\"box\":{\"x\":" << det.x << ",\"y\":" << det.y << ",\"w\":" << det.w << ",\"h\":" << det.h << "}}";
    return oss.str();
}

std::string buildStatusJson(const RuntimeStats &st,
                            const pg::RtpStats &rtp,
                            const pg::DiagCapture &diag) {
    std::ostringstream oss;
    oss << "{\"type\":\"status\""
        << ",\"avbUp\":" << (st.avbUp ? "true" : "false")
        << ",\"msdkUp\":" << (st.msdkUp ? "true" : "false")
        << ",\"cameraState\":\"" << (rtp.accessUnits > 0 ? "RECEIVING" : (st.avbUp ? "WAITING_STREAM" : "AVB_UNAVAILABLE")) << "\""
        << ",\"cameraMode\":\"" << jsonEscape(st.cameraMode) << "\""
        << ",\"activeCam\":\"" << jsonEscape(resolveFrameCam(st)) << "\""
        << ",\"switchPending\":" << (st.switchPending ? "true" : "false")
        << ",\"width\":" << (st.decW ? st.decW : st.spsW)
        << ",\"height\":" << (st.decH ? st.decH : st.spsH)
        << ",\"spsWidth\":" << st.spsW
        << ",\"spsHeight\":" << st.spsH
        << ",\"fps\":" << st.fps
        << ",\"lastApp\":" << st.lastApp
        << ",\"lastMode\":" << st.lastMode
        << ",\"lastPersp\":" << st.lastPersp
        << ",\"lastSeiHex\":\"" << jsonEscape(st.lastSeiHex) << "\""
        << ",\"packets\":" << rtp.packets
        << ",\"gaps\":" << rtp.gaps
        << ",\"accessUnits\":" << rtp.accessUnits
        << ",\"decodedFrames\":" << st.decodedFrames
        << ",\"frontFrames\":" << st.frontFrames
        << ",\"rearFrames\":" << st.rearFrames
        << ",\"otherCamFrames\":" << st.otherCamFrames
        << ",\"decodeErrors\":" << st.decodeErrors
        << ",\"capturing\":" << (diag.active() ? "true" : "false")
        << ",\"captureRemaining\":" << diag.remaining()
        << ",\"captureDir\":\"" << jsonEscape(diag.dir()) << "\""
        << ",\"capturedCount\":" << diag.history().size()
        << ",\"previewSeq\":" << st.previewSeq
        << ",\"frontPreviewSeq\":" << st.frontPreviewSeq
        << ",\"rearPreviewSeq\":" << st.rearPreviewSeq
        << ",\"previewZoom\":" << (st.previewZoom1to1 ? "true" : "false")
        << ",\"previewW\":" << st.previewW
        << ",\"previewH\":" << st.previewH
        << ",\"previewPath\":\"" << jsonEscape(st.previewPath) << "\""
        << ",\"frontPreviewPath\":\"" << jsonEscape(st.frontPreviewPath) << "\""
        << ",\"rearPreviewPath\":\"" << jsonEscape(st.rearPreviewPath) << "\""
        << ",\"previewSplitRatio\":" << st.previewSplitRatio
        << ",\"ocrRuns\":" << st.ocrRuns
        << ",\"ocrHits\":" << st.ocrHits
        << ",\"lastOcrPlate\":\"" << jsonEscape(st.lastOcrPlate) << "\""
        << ",\"lastOcrCam\":\"" << jsonEscape(st.lastOcrCam) << "\""
        << ",\"lastOcrConf\":" << st.lastOcrConf
        << ",\"perspCounts\":{";
    bool first = true;
    for (const auto &kv : st.perspCounts) {
        if (!first) oss << ",";
        first = false;
        oss << "\"" << kv.first << "\":" << kv.second;
    }
    oss << "},\"lastError\":\"" << jsonEscape(st.lastError) << "\"}";
    return oss.str();
}

} // namespace

int main(int argc, char **argv) {
    std::string streamRole = "media_transport.avb_streaming.1";
    std::string socketPath = "/run/plate-guard/ctl.sock";
    std::string captureDir = "/var/opt/plate-guard/captures";
    std::string previewPath = "/run/plate-guard/preview.pgm";
    bool selfTest = false;

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--stream" && i + 1 < argc) streamRole = argv[++i];
        else if (a == "--socket" && i + 1 < argc) socketPath = argv[++i];
        else if (a == "--capture-dir" && i + 1 < argc) captureDir = argv[++i];
        else if (a == "--preview-path" && i + 1 < argc) previewPath = argv[++i];
        else if (a == "--self-test") selfTest = true;
        else if (a == "--help" || a == "-h") {
            std::printf("Usage: plate-guard-daemon [--stream ROLE] [--socket PATH] [--capture-dir DIR] [--preview-path FILE] [--self-test]\n");
            return 0;
        }
    }

    if (selfTest) {
        pg::RtpH264Depacketizer dep;
        pg::DiagCapture dc("/tmp/pg-selftest");
        std::string err;
        pg::MsdkDecoder dec;
        (void)dec.init(&err); // expected to fail off-MGU, must not crash
        std::printf("plate-guard-daemon self-test OK (msdk=%s)\n", err.empty() ? "ready" : err.c_str());
        return 0;
    }

    std::setvbuf(stderr, nullptr, _IONBF, 0);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);
    std::signal(SIGPIPE, SIG_IGN);
    if (nice(10) < 0) {
        // non-fatal
    }

    std::fprintf(stderr, "[pg-daemon] starting pid=%d sock=%s cap=%s\n",
                 static_cast<int>(getpid()), socketPath.c_str(), captureDir.c_str());

    pg::IpcServer ipc(socketPath);
    std::string ipcErr;
    if (!ipc.start(&ipcErr)) {
        std::fprintf(stderr, "[pg-daemon] IPC start warning: %s\n", ipcErr.c_str());
    } else {
        std::fprintf(stderr, "[pg-daemon] IPC listening: %s\n", socketPath.c_str());
    }

    std::mutex qMtx;
    std::condition_variable qCv;
    std::deque<std::vector<uint8_t>> pktQueue;
    constexpr size_t kMaxQueuePkts = 512;

    pg::AvbSource avb;
    RuntimeStats stats;
    stats.previewPath = previewPath;
    stats.frontPreviewPath = deriveSiblingPath(previewPath, "preview_front.pgm");
    stats.rearPreviewPath = deriveSiblingPath(previewPath, "preview_rear.pgm");
    std::string avbErr;
    auto startAvb = [&]() {
        stats.avbUp = avb.start(streamRole, [&](const uint8_t *data, size_t len) {
            std::lock_guard<std::mutex> lk(qMtx);
            if (pktQueue.size() >= kMaxQueuePkts) {
                pktQueue.pop_front();
            }
            pktQueue.emplace_back(data, data + len);
            qCv.notify_one();
        }, &avbErr);
        if (!stats.avbUp) {
            stats.lastError = avbErr;
        } else {
            stats.lastError.clear();
        }
    };
    std::fprintf(stderr, "[pg-daemon] avb init role=%s...\n", streamRole.c_str());
    startAvb();
    std::fprintf(stderr, "[pg-daemon] avb up=%d err=%s\n", stats.avbUp ? 1 : 0, avbErr.c_str());

    pg::MsdkDecoder decoder;
    std::string decErr;
    std::fprintf(stderr, "[pg-daemon] msdk init...\n");
    stats.msdkUp = decoder.init(&decErr);
    std::fprintf(stderr, "[pg-daemon] msdk up=%d err=%s\n", stats.msdkUp ? 1 : 0, decErr.c_str());
    if (!stats.msdkUp && stats.lastError.empty()) {
        stats.lastError = decErr;
    }

    pg::RtpH264Depacketizer rtp;
    pg::DiagCapture diag(captureDir);

    auto lastAvbRetry = std::chrono::steady_clock::now();
    auto lastStatusBroadcast = std::chrono::steady_clock::now();
    auto lastPreviewExport = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    auto lastAlprRun = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    auto switchSettleUntil = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    auto fpsWindowStart = std::chrono::steady_clock::now();
    uint64_t fpsFrames = 0;

    while (!g_stop.load()) {
        // 1. Poll IPC commands
        ipc.poll([&](const std::string &cmd) {
            std::string op = extractJsonString(cmd, "op");
            if (op == "capture") {
                int cnt = extractJsonInt(cmd, "count", 6);
                std::string tag = extractJsonString(cmd, "tag");
                if (tag.empty()) tag = stats.cameraMode;
                diag.startCapture(cnt, tag);
                std::fprintf(stderr, "plate-guard-daemon: diagnostic capture requested (%d frames, mode=%s)\n",
                             cnt, tag.c_str());
            } else if (op == "mode") {
                std::string mode = extractJsonString(cmd, "cameraMode");
                if (!mode.empty()) stats.cameraMode = mode;
            } else if (op == "activeCam") {
                std::string cam = extractJsonString(cmd, "camera");
                bool pend = extractJsonBool(cmd, "pending", false);
                if (!cam.empty() && cam != stats.requestedCam) {
                    stats.requestedCam = cam;
                    switchSettleUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(320);
                } else if (pend && !stats.switchPending) {
                    switchSettleUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
                }
                stats.switchPending = pend;
            } else if (op == "speed") {
                stats.speedKmh = std::max(0, extractJsonInt(cmd, "kmh", stats.speedKmh));
            } else if (op == "preview") {
                stats.previewEnabled = extractJsonBool(cmd, "enabled", stats.previewEnabled);
                bool nextZoom = extractJsonBool(cmd, "zoom", stats.previewZoom1to1);
                if (nextZoom != stats.previewZoom1to1) {
                    stats.previewZoom1to1 = nextZoom;
                    stats.snapshotPending = true;
                }
                int iv = extractJsonInt(cmd, "intervalMs", static_cast<int>(stats.previewIntervalMs));
                if (iv >= 350 && iv <= 5000) stats.previewIntervalMs = static_cast<uint32_t>(iv);
            } else if (op == "snapshot") {
                stats.snapshotPending = true;
            }
        });

        // 2. Retry AVB connection periodically if not up yet
        auto now = std::chrono::steady_clock::now();
        if (!stats.avbUp && std::chrono::duration_cast<std::chrono::seconds>(now - lastAvbRetry).count() >= 5) {
            lastAvbRetry = now;
            startAvb();
        }

        // 3. Drain RTP queue
        std::deque<std::vector<uint8_t>> batch;
        {
            std::unique_lock<std::mutex> lk(qMtx);
            if (pktQueue.empty()) {
                qCv.wait_for(lk, std::chrono::milliseconds(50));
            }
            batch.swap(pktQueue);
        }

        for (const auto &pkt : batch) {
            rtp.pushPacket(pkt.data(), pkt.size(), [&](const pg::AccessUnit &au) {
                pg::AuMeta meta = pg::parseAccessUnitMeta(au.annexB.data(), au.annexB.size());
                if (meta.hasSps && meta.sps.valid) {
                    stats.spsW = meta.sps.width;
                    stats.spsH = meta.sps.height;
                }
                if (meta.hasSei) {
                    if (!meta.seiHex.empty()) stats.lastSeiHex = meta.seiHex;
                    if (meta.inferredApp >= 0) stats.lastApp = meta.inferredApp;
                    if (meta.inferredMode >= 0) stats.lastMode = meta.inferredMode;
                    if (meta.inferredPersp >= 0) {
                        stats.lastPersp = meta.inferredPersp;
                        stats.perspCounts[meta.inferredPersp]++;
                    }
                }

                fpsFrames++;
                auto tNow = std::chrono::steady_clock::now();
                double elapsedSec = std::chrono::duration<double>(tNow - fpsWindowStart).count();
                if (elapsedSec >= 1.0) {
                    stats.fps = static_cast<double>(fpsFrames) / elapsedSec;
                    fpsFrames = 0;
                    fpsWindowStart = tNow;
                }

                // Decode via Intel Media SDK (hardware VA-API) when ready
                if (stats.msdkUp && !au.damaged) {
                    std::string err;
                    bool ok = decoder.decodeAccessUnit(au.annexB.data(), au.annexB.size(), [&](const pg::DecodedFrame &df) {
                        auto fNow = std::chrono::steady_clock::now();
                        stats.decodedFrames++;
                        const std::string frameCam = resolveFrameCam(stats);
                        if (frameCam == "front") stats.frontFrames++;
                        else if (frameCam == "rear") stats.rearFrames++;
                        else stats.otherCamFrames++;

                        stats.decW = df.width;
                        stats.decH = df.height;
                        if (diag.active()) {
                            diag.saveFrameIfNeeded(
                                df.width, df.height,
                                df.yPlane, df.yPitch,
                                df.uvPlane, df.uvPitch,
                                stats.fps, stats.lastApp, stats.lastPersp, stats.lastSeiHex);
                        }

                        // Offline EU/PL ALPR/OCR at speed-adaptive cadence (skipping brief switch settle window)
                        const uint32_t alprInterval = pg::alprIntervalMsForSpeed(stats.speedKmh);
                        auto alprElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(fNow - lastAlprRun).count();
                        bool settled = !stats.switchPending && fNow >= switchSettleUntil;
                        if (settled && alprElapsedMs >= static_cast<long>(alprInterval)) {
                            lastAlprRun = fNow;
                            stats.ocrRuns++;
                            pg::PlateDetection det;
                            if (pg::runAlprOnFrame(df.width, df.height, df.yPlane, df.yPitch, stats.cameraMode, &det)) {
                                stats.ocrHits++;
                                stats.lastOcrPlate = det.plate;
                                stats.lastOcrCam = frameCam;
                                stats.lastOcrConf = det.confidence;
                                RuntimeStats::CamOcrState &camOcr =
                                    (frameCam == "rear") ? stats.rearOcr :
                                    (frameCam == "front" ? stats.frontOcr : stats.otherOcr);
                                camOcr.plate = det.plate;
                                camOcr.conf = det.confidence;
                                camOcr.x = det.x;
                                camOcr.y = det.y;
                                camOcr.w = det.w;
                                camOcr.h = det.h;
                                camOcr.at = fNow;
                                ipc.broadcast(buildOcrJson(det, frameCam, stats.speedKmh));
                            }
                        }

                        auto pMs = std::chrono::duration_cast<std::chrono::milliseconds>(fNow - lastPreviewExport).count();
                        bool camFirstFrame = settled && (frameCam != stats.lastPreviewCam);
                        if (stats.previewSeq == 0 || stats.snapshotPending ||
                            (stats.previewEnabled && (camFirstFrame || pMs >= static_cast<long>(stats.previewIntervalMs)))) {
                            uint64_t nextSeq = stats.previewSeq + 1;
                            uint32_t pw = 0, ph = 0;
                            double splitRatio = 1.0;
                            std::string pErr;

                            const RuntimeStats::CamOcrState &camOcr =
                                (frameCam == "rear") ? stats.rearOcr :
                                (frameCam == "front" ? stats.frontOcr : stats.otherOcr);
                            pg::PreviewExtra extra;
                            extra.camTag = frameCam;
                            extra.zoom1to1 = stats.previewZoom1to1;
                            if (camOcr.hasRecent(fNow)) {
                                extra.hasBox = true;
                                extra.boxX = camOcr.x;
                                extra.boxY = camOcr.y;
                                extra.boxW = camOcr.w;
                                extra.boxH = camOcr.h;
                                extra.ocrPlate = camOcr.plate;
                                extra.ocrConf = camOcr.conf;
                            }
                            const uint32_t targetMaxW = 240;
                            const uint32_t targetMaxH = stats.previewZoom1to1 ? 90 : 120;

                            if (pg::writeYPreviewPgm(
                                    stats.previewPath,
                                    df.width, df.height, df.yPlane, df.yPitch,
                                    targetMaxW, targetMaxH, nextSeq, stats.fps, stats.lastApp, stats.lastPersp,
                                    stats.lastSeiHex, stats.cameraMode, &pw, &ph, &splitRatio, &pErr, extra)) {
                                stats.previewSeq = nextSeq;
                                stats.previewW = pw;
                                stats.previewH = ph;
                                stats.previewSplitRatio = splitRatio;
                                stats.lastPreviewCam = frameCam;
                                stats.snapshotPending = false;
                                lastPreviewExport = fNow;

                                // Also update per-camera preview file so dual P+T view stays populated
                                if (frameCam == "front" || frameCam == "rear") {
                                    const std::string &camPath = (frameCam == "rear") ? stats.rearPreviewPath : stats.frontPreviewPath;
                                    uint64_t camSeq = (frameCam == "rear") ? (stats.rearPreviewSeq + 1) : (stats.frontPreviewSeq + 1);
                                    std::string cErr;
                                    if (pg::writeYPreviewPgm(
                                            camPath,
                                            df.width, df.height, df.yPlane, df.yPitch,
                                            targetMaxW, targetMaxH, camSeq, stats.fps, stats.lastApp, stats.lastPersp,
                                            stats.lastSeiHex, stats.cameraMode, nullptr, nullptr, nullptr, &cErr, extra)) {
                                        if (frameCam == "rear") stats.rearPreviewSeq = camSeq;
                                        else stats.frontPreviewSeq = camSeq;
                                    }
                                }
                            } else if (!pErr.empty()) {
                                stats.lastError = pErr;
                                std::fprintf(stderr, "[pg-daemon] preview write failed: %s\n", pErr.c_str());
                            }
                        }
                    }, &err);
                    if (!ok && !err.empty()) {
                        stats.decodeErrors++;
                        stats.lastError = err;
                    }
                }
            });
        }

        // 4. Broadcast status every 500 ms
        now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - lastStatusBroadcast).count() >= 500) {
            lastStatusBroadcast = now;
            ipc.broadcast(buildStatusJson(stats, rtp.stats(), diag));
        }
    }

    avb.stop();
    decoder.close();
    ipc.stop();
    return 0;
}
