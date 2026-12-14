#include "diag_capture.hpp"
#include "png_writer.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>

namespace pg {

namespace {

std::string jsonEscape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '"' || c == '\\') out.push_back('\\');
        if (static_cast<unsigned char>(c) >= 0x20) out.push_back(c);
    }
    return out;
}

void ensureDir(const std::string &dir) {
    std::string cur;
    for (size_t i = 0; i < dir.size(); i++) {
        cur.push_back(dir[i]);
        if (dir[i] == '/' && cur.size() > 1) {
            mkdir(cur.c_str(), 0755);
        }
    }
    mkdir(dir.c_str(), 0755);
}

} // namespace

DiagCapture::DiagCapture(std::string dir) : dir_(std::move(dir)) {}

void DiagCapture::startCapture(int count, const std::string &modeTag) {
    if (count < 1) count = 1;
    if (count > 12) count = 12;
    remaining_ = count;
    modeTag_ = modeTag.empty() ? "front_rear" : modeTag;
    ensureDir(dir_);
}

void DiagCapture::pruneOldFiles() {
    DIR *d = opendir(dir_.c_str());
    if (!d) return;
    std::vector<std::string> pngs;
    struct dirent *ent;
    while ((ent = readdir(d)) != nullptr) {
        std::string name = ent->d_name;
        if (name.size() > 4 && name.substr(name.size() - 4) == ".png") {
            pngs.push_back(name);
        }
    }
    closedir(d);
    if (pngs.size() <= 30) return;
    std::sort(pngs.begin(), pngs.end());
    size_t toDelete = pngs.size() - 30;
    for (size_t i = 0; i < toDelete; i++) {
        std::remove((dir_ + "/" + pngs[i]).c_str());
    }
}

void DiagCapture::writeMetadataJson() {
    std::string metaPath = dir_ + "/capture_meta.json";
    std::string tmpPath = metaPath + ".tmp";
    FILE *f = std::fopen(tmpPath.c_str(), "w");
    if (!f) return;
    std::fprintf(f, "{\n  \"captures\": [\n");
    for (size_t i = 0; i < saved_.size(); i++) {
        const auto &c = saved_[i];
        std::fprintf(
            f,
            "    {\"seq\":%llu,\"ts\":%llu,\"file\":\"%s\",\"mode\":\"%s\",\"width\":%u,\"height\":%u,\"fps\":%.2f,\"seiApp\":%d,\"seiPersp\":%d,\"seiHex\":\"%s\"}%s\n",
            static_cast<unsigned long long>(c.seq),
            static_cast<unsigned long long>(c.timestampSec),
            jsonEscape(c.file).c_str(),
            jsonEscape(c.modeTag).c_str(),
            c.width, c.height, c.fps,
            c.seiApp, c.seiPersp,
            jsonEscape(c.seiHex).c_str(),
            (i + 1 < saved_.size()) ? "," : ""
        );
    }
    std::fprintf(f, "  ]\n}\n");
    std::fclose(f);
    std::rename(tmpPath.c_str(), metaPath.c_str());
}

bool DiagCapture::saveFrameIfNeeded(uint32_t width,
                                      uint32_t height,
                                      const uint8_t *yPlane,
                                      uint32_t yPitch,
                                      const uint8_t *uvPlane,
                                      uint32_t uvPitch,
                                      double fps,
                                      int seiApp,
                                      int seiPersp,
                                      const std::string &seiHex) {
    if (remaining_ <= 0 || !yPlane || width == 0 || height == 0) return false;
    ensureDir(dir_);

    seq_++;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    char fname[128];
    std::snprintf(fname, sizeof(fname), "frame_%04llu_%s_p%d_%ux%u.png",
                  static_cast<unsigned long long>(seq_),
                  modeTag_.c_str(), seiPersp, width, height);
    std::string fullPath = dir_ + "/" + fname;
    std::string err;
    bool ok = uvPlane
        ? writeNv12Png(fullPath, width, height, yPlane, yPitch, uvPlane, uvPitch, &err)
        : writeGrayPng(fullPath, width, height, yPlane, yPitch, &err);
    if (!ok) {
        std::fprintf(stderr, "diag_capture: failed to save %s: %s\n", fullPath.c_str(), err.c_str());
        return false;
    }

    remaining_--;
    CapturedFrameInfo info;
    info.file = fname;
    info.width = width;
    info.height = height;
    info.fps = fps;
    info.seiApp = seiApp;
    info.seiPersp = seiPersp;
    info.seiHex = seiHex;
    info.modeTag = modeTag_;
    info.timestampSec = static_cast<uint64_t>(ts.tv_sec);
    info.seq = seq_;
    saved_.push_back(info);
    if (saved_.size() > 30) saved_.erase(saved_.begin());

    pruneOldFiles();
    writeMetadataJson();
    return true;
}

} // namespace pg
