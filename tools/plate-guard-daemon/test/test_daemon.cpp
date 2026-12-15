#include "../src/alpr_detector.hpp"
#include "../src/alpr_preproc.hpp"
#include "../src/diag_capture.hpp"
#include "../src/h264_meta.hpp"
#include "../src/pl_ocr_model.hpp"
#include "../src/png_writer.hpp"
#include "../src/preview_writer.hpp"
#include "../src/rtp_h264.hpp"
#include "eu_plate_glyphs.hpp"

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

void testAlprEndToEndPolishPlates() {
    assert(pg::alprIntervalMsForSpeed(5.0) == 330);
    assert(pg::alprIntervalMsForSpeed(45.0) == 250);
    assert(pg::alprIntervalMsForSpeed(95.0) == 200);

    // Scenario A: Daytime 1280x480 scene with real EU/PL plates on car bumper
    struct Case { const char *plate; int px; int py; int pw; int ph; uint8_t bg; uint8_t ink; float glare; };
    const Case cases[] = {
        { "WA3911L", 540, 250, 196, 44, 236, 22, 0.0f },
        { "BI1888E", 520, 265, 176, 40, 225, 25, 15.0f },
        { "PO8042X", 480, 235, 168, 38, 175, 32, 42.0f }, // garage low light + headlight glare ramp
        { "WX1001T", 610, 278, 154, 35, 245, 58, -35.0f } // bright overexposed plate with slight contrast drop
    };

    const uint32_t W = 1280, H = 480;
    for (const auto &tc : cases) {
        std::vector<uint8_t> frame(static_cast<size_t>(W) * H, 48);
        // Add road sky & car silhouette background clutter (must not confuse detector)
        for (uint32_t y = 0; y < H; y++) {
            uint8_t base = (y < 75) ? 165 : (y < 140 ? 78 : static_cast<uint8_t>(42 + (y - 140) / 8));
            std::fill(frame.begin() + y * W, frame.begin() + (y + 1) * W, base);
        }
        // Car bumper dark block behind plate
        for (int y = tc.py - 28; y < tc.py + tc.ph + 24; y++) {
            for (int x = tc.px - 60; x < tc.px + tc.pw + 60; x++) {
                if (x >= 0 && x < static_cast<int>(W) && y >= 0 && y < static_cast<int>(H)) {
                    frame[static_cast<size_t>(y) * W + x] = 36;
                }
            }
        }
        pgtest::stampPlateIntoFrame(frame, W, H, tc.px, tc.py, tc.pw, tc.ph,
                                    tc.plate, tc.bg, tc.ink, tc.glare);

        pg::PlateDetection det;
        bool ok = pg::runAlprOnFrame(W, H, frame.data(), W, "front_rear", &det);
        assert(ok);
        std::printf("  testAlpr[%s] -> read=%s conf=%.2f box=(%u,%u %ux%u)\n",
                    tc.plate, det.plate.c_str(), det.confidence, det.x, det.y, det.w, det.h);
        assert(det.plate == tc.plate);
        assert(det.w >= 40 && det.h >= 12);
    }

    // Scenario B: Repeating fence pickets background must NOT emit a fake plate
    std::vector<uint8_t> noiseFrame(static_cast<size_t>(W) * H, 180);
    for (uint32_t y = 120; y < 320; y++) {
        for (uint32_t x = 200; x < 900; x++) {
            noiseFrame[static_cast<size_t>(y) * W + x] = ((x / 10) % 2 == 0) ? 40 : 215;
        }
    }
    pg::PlateDetection falseDet;
    assert(!pg::runAlprOnFrame(W, H, noiseFrame.data(), W, "front_only", &falseDet));
    std::printf("  testAlprFalsePositiveRejection: OK\n");
}

} // namespace

int main() {
    testSps1280x480();
    testRtpAndSei();
    testG30IcamSei();
    testDiagCaptureAndPng();
    testPreviewPgm();
    testAlprEndToEndPolishPlates();
    std::printf("All plate-guard-daemon C++ unit tests passed.\n");
    return 0;
}
