#include "../src/alpr_detector.hpp"
#include "../src/alpr_preproc.hpp"
#include "../src/diag_capture.hpp"
#include "../src/h264_meta.hpp"
#include "../src/png_writer.hpp"
#include "../src/power_watchdog.hpp"
#include "../src/preview_writer.hpp"
#include "../src/rtp_h264.hpp"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

std::vector<uint8_t> makeRtp(uint16_t seq, uint32_t ts, bool marker, const std::vector<uint8_t> &payload) {
    std::vector<uint8_t> pkt(12 + payload.size());
    pkt[0] = 0x80; // V=2
    pkt[1] = static_cast<uint8_t>((marker ? 0x80 : 0x00) | 96);
    pkt[2] = static_cast<uint8_t>(seq >> 8);
    pkt[3] = static_cast<uint8_t>(seq & 0xFF);
    pkt[4] = static_cast<uint8_t>((ts >> 24) & 0xFF);
    pkt[5] = static_cast<uint8_t>((ts >> 16) & 0xFF);
    pkt[6] = static_cast<uint8_t>((ts >> 8) & 0xFF);
    pkt[7] = static_cast<uint8_t>(ts & 0xFF);
    pkt[8] = 0x12; pkt[9] = 0x34; pkt[10] = 0x56; pkt[11] = 0x78;
    std::copy(payload.begin(), payload.end(), pkt.begin() + 12);
    return pkt;
}

void testSps1280x480() {
    // Standard BMW head-unit SPS from BimmerVision (Baseline/Main Level 3.1, 1280x480)
    const uint8_t sps[] = {0x67, 0x42, 0x40, 0x1F, 0xA6, 0x80, 0x50, 0x0F, 0x64};
    pg::SpsInfo info = pg::parseSpsNal(sps, sizeof(sps));
    assert(info.valid);
    assert(info.width == 1280);
    assert(info.height == 480);
    std::printf("  testSps1280x480: OK (%ux%u)\n", info.width, info.height);
}

void testRtpAndSei() {
    pg::RtpH264Depacketizer dep;
    std::vector<pg::AccessUnit> aus;

    // Packet 1: SPS single NAL
    const std::vector<uint8_t> sps = {0x67, 0x42, 0x40, 0x1F, 0xA6, 0x80, 0x50, 0x0F, 0x64};
    dep.pushPacket(makeRtp(1, 9000, false, sps).data(), 12 + sps.size(), [&](const pg::AccessUnit &au) { aus.push_back(au); });

    // Packet 2: SEI user_data_unregistered (type 5, size 19: 16B UUID + app=51, persp=5, extra=0)
    std::vector<uint8_t> sei = {0x06, 0x05, 19};
    for (int i = 0; i < 16; i++) sei.push_back(static_cast<uint8_t>(0xA0 + i));
    sei.push_back(51);
    sei.push_back(5);
    sei.push_back(0);
    sei.push_back(0x80);
    dep.pushPacket(makeRtp(2, 9000, false, sei).data(), 12 + sei.size(), [&](const pg::AccessUnit &au) { aus.push_back(au); });

    // Packet 3 & 4: FU-A fragmented IDR slice (header 0x65)
    std::vector<uint8_t> fu1 = {0x7C, 0x85, 0x88, 0x84, 0x21};
    std::vector<uint8_t> fu2 = {0x7C, 0x45, 0x11, 0x22, 0x33};
    dep.pushPacket(makeRtp(3, 9000, false, fu1).data(), 12 + fu1.size(), [&](const pg::AccessUnit &au) { aus.push_back(au); });
    dep.pushPacket(makeRtp(4, 9000, true, fu2).data(), 12 + fu2.size(), [&](const pg::AccessUnit &au) { aus.push_back(au); });

    assert(aus.size() == 1);
    assert(!aus[0].damaged);

    pg::AuMeta meta = pg::parseAccessUnitMeta(aus[0].annexB.data(), aus[0].annexB.size());
    assert(meta.hasSps && meta.sps.width == 1280 && meta.sps.height == 480);
    assert(meta.hasIdr);
    assert(meta.hasSei && meta.seiType == 5);
    assert(meta.inferredApp == 51 && meta.inferredPersp == 5);
    assert(!meta.seiHex.empty());
    std::printf("  testRtpAndSei: OK (app=%d persp=%d sei=%s)\n", meta.inferredApp, meta.inferredPersp, meta.seiHex.c_str());
}

void testG30IcamSei() {
    // Real SEI captured from user's BMW G30 (05 25 b62c66633562426cf8625f145434f538 13 33 32 <persp> ...)
    auto makeG30Au = [](uint8_t persp) {
        std::vector<uint8_t> au = {
            0x00, 0x00, 0x00, 0x01,
            0x06, 0x05, 0x25,
            0xb6, 0x2c, 0x66, 0x63, 0x35, 0x62, 0x42, 0x6c,
            0xf8, 0x62, 0x5f, 0x14, 0x54, 0x34, 0xf5, 0x38,
            0x13, 0x33, 0x32, persp
        };
        for (int i = 4; i < 21; i++) au.push_back(static_cast<uint8_t>(i));
        au.push_back(0x80);
        return au;
    };
    auto auF = makeG30Au(5);
    auto mf = pg::parseAccessUnitMeta(auF.data(), auF.size());
    assert(mf.hasSei && mf.inferredApp == 51 && mf.inferredMode == 50 && mf.inferredPersp == 5);
    auto auR = makeG30Au(6);
    auto mr = pg::parseAccessUnitMeta(auR.data(), auR.size());
    assert(mr.hasSei && mr.inferredApp == 51 && mr.inferredMode == 50 && mr.inferredPersp == 6);
    std::printf("  testG30IcamSei: OK (app=51 mode=50 front=5 rear=6)\n");
}

void testDiagCaptureAndPng() {
    const uint32_t w = 64, h = 32;
    std::vector<uint8_t> y(w * h, 128);
    std::vector<uint8_t> uv((w * h) / 2, 128);
    pg::DiagCapture cap("/tmp/pg-unit-captures");
    cap.startCapture(2, "front_rear");
    assert(cap.active());
    assert(cap.saveFrameIfNeeded(w, h, y.data(), w, uv.data(), w, 29.9, 51, 5, "aabbcc"));
    assert(cap.saveFrameIfNeeded(w, h, y.data(), w, uv.data(), w, 30.0, 51, 6, "aabbdd"));
    assert(!cap.active());
    assert(cap.history().size() == 2);

    // Check PNG signature of saved file
    std::string fpath = "/tmp/pg-unit-captures/" + cap.history()[0].file;
    FILE *f = std::fopen(fpath.c_str(), "rb");
    assert(f != nullptr);
    uint8_t sig[8] = {};
    assert(std::fread(sig, 1, 8, f) == 8);
    std::fclose(f);
    assert(sig[0] == 137 && sig[1] == 'P' && sig[2] == 'N' && sig[3] == 'G');
    std::printf("  testDiagCaptureAndPng: OK (%s)\n", fpath.c_str());
}

void testPreviewPgm() {
    const uint32_t w = 1280, h = 480;
    std::vector<uint8_t> y(static_cast<size_t>(w) * h, 40);
    // Right half brighter (simulating split front/rear halves)
    for (uint32_t row = 0; row < h; row++) {
        std::fill(y.begin() + row * w + (w / 2), y.begin() + (row + 1) * w, 210);
    }
    uint32_t pw = 0, ph = 0;
    double splitRatio = 0.0;
    std::string err;
    const std::string outPath = "/tmp/pg-unit-preview.pgm";
    assert(pg::writeYPreviewPgm(outPath, w, h, y.data(), w, 240, 120, 7, 29.8, 51, 5, "aabbcc", "front_rear",
                                &pw, &ph, &splitRatio, &err));
    assert(pw == 240 && ph == 90);
    assert(splitRatio > 5.0);

    FILE *f = std::fopen(outPath.c_str(), "rb");
    assert(f != nullptr);
    char buf[256] = {};
    size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    assert(n > 30);
    assert(buf[0] == 'P' && buf[1] == '5');

    // Also test 1:1 center zoom crop + box metadata
    pg::PreviewExtra extra;
    extra.camTag = "front";
    extra.zoom1to1 = true;
    extra.hasBox = true;
    extra.boxX = 560; extra.boxY = 210; extra.boxW = 160; extra.boxH = 40;
    extra.ocrPlate = "WA3911L";
    extra.ocrConf = 0.89;
    const std::string zoomPath = "/tmp/pg-unit-preview-zoom.pgm";
    uint32_t zw = 0, zh = 0;
    assert(pg::writeYPreviewPgm(zoomPath, w, h, y.data(), w, 240, 90, 8, 29.8, 51, 1, "aabbcc", "front_only",
                                &zw, &zh, nullptr, &err, extra));
    assert(zw == 240 && zh == 90);
    FILE *fz = std::fopen(zoomPath.c_str(), "rb");
    assert(fz != nullptr);
    char zbuf[512] = {};
    size_t zn = std::fread(zbuf, 1, sizeof(zbuf) - 1, fz);
    std::fclose(fz);
    assert(zn > 50);
    std::string hdr(zbuf, zn);
    assert(hdr.find("zoom=1") != std::string::npos);
    assert(hdr.find("cam=front") != std::string::npos);
    assert(hdr.find("crop=520,195,240,90") != std::string::npos);
    assert(hdr.find("box=560,210,160,40") != std::string::npos);
    assert(hdr.find("ocr=WA3911L") != std::string::npos);

    std::printf("  testPreviewPgm: OK (%ux%u split=%.2f + zoom=1)\n", pw, ph, splitRatio);
}

bool loadPpmFile(const char *path, uint32_t &w, uint32_t &h, std::vector<uint8_t> &rgb) {
    FILE *f = std::fopen(path, "rb");
    if (!f) return false;
    char magic[8] = {};
    int iw = 0, ih = 0, maxv = 0;
    if (std::fscanf(f, "%7s %d %d %d", magic, &iw, &ih, &maxv) != 4 || std::string(magic) != "P6") {
        std::fclose(f);
        return false;
    }
    std::fgetc(f);
    w = static_cast<uint32_t>(iw);
    h = static_cast<uint32_t>(ih);
    rgb.resize(static_cast<size_t>(w) * h * 3);
    size_t n = std::fread(rgb.data(), 1, rgb.size(), f);
    std::fclose(f);
    return n == rgb.size();
}

void rgbToYuv420pNv12(const uint8_t *rgb, uint32_t w, uint32_t h,
                       std::vector<uint8_t> &yPlane, std::vector<uint8_t> &uvPlane) {
    yPlane.resize(static_cast<size_t>(w) * h);
    uvPlane.resize(static_cast<size_t>(w) * (h / 2));
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t *p = rgb + (static_cast<size_t>(y) * w + x) * 3;
            int r = p[0], g = p[1], b = p[2];
            int yv = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
            yPlane[static_cast<size_t>(y) * w + x] = static_cast<uint8_t>(std::max(0, std::min(255, yv)));
            if ((y & 1u) == 0 && (x & 1u) == 0) {
                int u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
                int v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
                size_t uvIdx = static_cast<size_t>(y >> 1) * w + x;
                uvPlane[uvIdx + 0] = static_cast<uint8_t>(std::max(0, std::min(255, u)));
                uvPlane[uvIdx + 1] = static_cast<uint8_t>(std::max(0, std::min(255, v)));
            }
        }
    }
}

void testPolishPlateValidator() {
    // Positives: 8-char 3-letter counties, A/X new prefixes, H/U/V/I/J/M/Y, 5-7 char formats
    const char *positives[] = {
        "WPR12345", "WWL1234A", "WPI1A234", "AA12345", "XA12345",
        "WA3911L", "BI1888E", "AD799KB", "KRW301", "HPL1234", "UAB1234", "W012345"
    };
    for (const char *p : positives) {
        if (!pg::isValidPolishPlateStrict(p)) {
            std::fprintf(stderr, "Validator should accept %s!\n", p);
            assert(false);
        }
    }

    // Negatives: 'Q' anywhere, invalid 8-char prefixes (digit at pos 1/2/3), garbage structures
    const char *negatives[] = {
        "KM44ND6Q", "W945PW4P", "IQ14Y12", "WAQ1234", "ABCDE123", "1234567", "AAAAAAA", "A123"
    };
    for (const char *p : negatives) {
        if (pg::isValidPolishPlateStrict(p)) {
            std::fprintf(stderr, "Validator should reject %s!\n", p);
            assert(false);
        }
    }
    std::printf("  testPolishPlateValidator: OK (%zu pos, %zu neg)\n",
                sizeof(positives) / sizeof(positives[0]), sizeof(negatives) / sizeof(negatives[0]));
}

void testTemporalFilter() {
    pg::TemporalPlateFilter f;
    int streak = 0;
    assert(!f.observe("front", 1000, true, "WA3911L", &streak) && streak == 1);
    assert(!f.observe("front", 1300, true, "WA3911L", &streak) && streak == 2);
    assert(f.observe("front", 1600, true, "WA3911L", &streak) && streak == 3);

    // Mismatch or empty frame resets streak
    assert(!f.observe("front", 1800, false, "", &streak) && streak == 0);
    assert(!f.observe("front", 2000, true, "BI1888E", &streak) && streak == 1);
    assert(!f.observe("front", 2300, true, "BI1888E", &streak) && streak == 2);
    // Window > 1500 ms resets streak to 1 under default window
    assert(!f.observe("front", 3600, true, "BI1888E", &streak) && streak == 1);
    // Extended slow-CPU adaptive window (e.g. 2800 ms) collects 3 frames ~800ms apart
    assert(!f.observe("front", 4400, true, "BI1888E", &streak, 2800) && streak == 2);
    assert(f.observe("front", 5200, true, "BI1888E", &streak, 2800) && streak == 3);
    // Configurable 2-frame streak
    f.setRequiredStreak(2);
    f.reset();
    assert(!f.observe("rear", 6000, true, "XA12345", &streak) && streak == 1);
    assert(f.observe("rear", 6500, true, "XA12345", &streak) && streak == 2);
    std::printf("  testTemporalFilter: OK (3-frame + adaptive window + 2-frame option)\n");
}

void testNcnnAlprEndToEnd() {
    assert(pg::alprIntervalMsForSpeed(5.0) == 350);
    assert(pg::alprIntervalMsForSpeed(45.0) == 300);
    assert(pg::alprIntervalMsForSpeed(95.0) == 250);

    pg::AlprEngine engine;
    std::string err;
    assert(engine.loadModels("prebuilt/models", &err));
    assert(engine.ready());

    // 1. Direct Stage B OCR on real cropped plate fixtures
    uint32_t pw1 = 0, ph1 = 0, pw2 = 0, ph2 = 0;
    std::vector<uint8_t> prgb1, prgb2;
    assert(loadPpmFile("test/test_plate_1.ppm", pw1, ph1, prgb1));
    assert(loadPpmFile("test/test_plate_2.ppm", pw2, ph2, prgb2));

    std::string r1, r2;
    float minC1 = 0, avgC1 = 0, minC2 = 0, avgC2 = 0;
    assert(engine.recognizePlateCropRgb(prgb1.data(), pw1, ph1, &r1, &minC1, &avgC1));
    assert(r1 == "AD799KB" && minC1 >= 0.80f);
    std::printf("  testNcnnOcr[test_plate_1]: read=%s minChar=%.2f avg=%.2f\n", r1.c_str(), minC1, avgC1);

    assert(engine.recognizePlateCropRgb(prgb2.data(), pw2, ph2, &r2, &minC2, &avgC2));
    assert(r2 == "KRW301" && minC2 >= 0.80f);
    std::printf("  testNcnnOcr[test_plate_2]: read=%s minChar=%.2f avg=%.2f\n", r2.c_str(), minC2, avgC2);

    // 2. Empty night + rain glare / bright headlights / striped road lines (1280x480) -> ZERO detections & ZERO OCR hallucinations!
    const uint32_t W = 1280, H = 480;
    std::vector<uint8_t> nightY(static_cast<size_t>(W) * H, 22);
    for (uint32_t y = 140; y < 280; y++) {
        for (uint32_t x = 350; x < 410; x++) nightY[y * W + x] = 245; // bright headlight flare
        for (uint32_t x = 860; x < 920; x++) nightY[y * W + x] = 245;
    }
    for (uint32_t y = 300; y < 420; y++) {
        for (uint32_t x = 440; x < 840; x++) {
            nightY[y * W + x] = ((x / 8) % 2 == 0) ? 180 : 30; // wet road reflection bars
        }
    }
    pg::AlprFrameResult emptyRes = engine.processFrame(W, H, nightY.data(), W, nullptr, 0, "front");
    assert(!emptyRes.detPassed);
    assert(!emptyRes.ocrValid);
    assert(emptyRes.ocrRejected == 0); // Stage B must NOT run when detector finds no plate!
    std::printf("  testNcnnNightGlareRejection: OK (detPassed=0 ocrRejected=0)\n");

    // 3. Full 2-stage detection + OCR on 1280x480 NV12 scene (210x48 plate = 4.38:1 aspect)
    std::vector<uint8_t> sceneRgb(static_cast<size_t>(W) * H * 3, 62);
    int tx = 440, ty = 225, tw = 210, th = 48;
    for (int y = ty - 34; y < ty + th + 28; y++) {
        for (int x = tx - 85; x < tx + tw + 85; x++) {
            size_t i = (static_cast<size_t>(y) * W + x) * 3;
            sceneRgb[i + 0] = 34; sceneRgb[i + 1] = 36; sceneRgb[i + 2] = 40;
        }
    }
    for (int y = 0; y < th; y++) {
        uint32_t sy = (static_cast<uint32_t>(y) * ph1) / static_cast<uint32_t>(th);
        for (int x = 0; x < tw; x++) {
            uint32_t sx = (static_cast<uint32_t>(x) * pw1) / static_cast<uint32_t>(tw);
            for (int c = 0; c < 3; c++) {
                sceneRgb[(static_cast<size_t>(ty + y) * W + (tx + x)) * 3 + c] =
                    prgb1[(static_cast<size_t>(sy) * pw1 + sx) * 3 + c];
            }
        }
    }
    std::vector<uint8_t> yPl, uvPl;
    rgbToYuv420pNv12(sceneRgb.data(), W, H, yPl, uvPl);

    // Trigger 3 consecutive center scans via TemporalPlateFilter
    pg::TemporalPlateFilter tFilter;
    bool confirmed = false;
    for (int step = 0; step < 3; step++) {
        pg::AlprFrameResult fr = engine.processFrame(W, H, yPl.data(), W, uvPl.data(), W, "front");
        assert(fr.detPassed && fr.detection.detScore >= 0.70f);
        assert(fr.detection.w >= 75);
        assert(fr.ocrValid && fr.detection.plate == "AD799KB");
        assert(fr.detection.ocrMinCharConf >= 0.80f);
        assert(fr.detMs > 0.0 && fr.ocrMs > 0.0);
        assert(fr.roiW == 640 && fr.roiH == 480);
        confirmed = tFilter.observe("front", 1000 + step * 350, fr.ocrValid, fr.detection.plate);
        if (step < 2) assert(!confirmed);
    }
    assert(confirmed);
    std::printf("  testNcnnEndToEnd1280x480: OK (3x confirmed AD799KB)\n");
}

void testPowerWatchdog() {
    pg::PowerWatchdog wd(12000, 7000);
    // 1. Boots in STANDBY ("init") and ignores stray heartbeats while sleeping
    assert(!wd.isActive());
    assert(wd.mode() == pg::PowerMode::Standby);
    assert(wd.reason() == "init");
    wd.onHeartbeat(1000);
    assert(!wd.isActive());
    assert(!wd.evaluate(20000));

    // 2. Wake on explicit active + stays alive with heartbeats & AVB packets
    wd.activate(10000);
    assert(wd.isActive());
    assert(wd.reason() == "aktywny");
    wd.onAvbPacket(12000);
    wd.onHeartbeat(15000);
    wd.onAvbPacket(16000);
    assert(!wd.evaluate(18000));
    assert(wd.isActive());

    // 3. AVB stall for >= 7000 ms triggers Standby ("brak AVB")
    assert(wd.evaluate(23000));
    assert(!wd.isActive());
    assert(wd.reason() == "brak AVB");

    // 4. Re-activate, keep AVB flowing, drop heartbeats >= 12000 ms -> Standby ("brak heartbeat")
    wd.activate(30000);
    assert(wd.isActive());
    wd.onAvbPacket(41000);
    assert(!wd.evaluate(41500));
    assert(wd.evaluate(42000));
    assert(!wd.isActive());
    assert(wd.reason() == "brak heartbeat");

    // 5. Explicit standby command ("zaplon OFF")
    wd.activate(50000);
    assert(wd.isActive());
    wd.forceStandby("zaplon OFF");
    assert(!wd.isActive());
    assert(wd.reason() == "zaplon OFF");
    std::printf("  testPowerWatchdog: OK (boot STANDBY, wake, 7s brak AVB, 12s brak heartbeat, zaplon OFF)\n");
}

} // namespace

int main() {
    testSps1280x480();
    testRtpAndSei();
    testG30IcamSei();
    testDiagCaptureAndPng();
    testPreviewPgm();
    testPolishPlateValidator();
    testTemporalFilter();
    testPowerWatchdog();
    testNcnnAlprEndToEnd();
    std::printf("All plate-guard-daemon C++ unit tests passed.\n");
    return 0;
}
