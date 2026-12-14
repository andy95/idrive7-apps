#include "msdk_decoder.hpp"
#include "mfx/mfxvideo.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include <vector>

namespace pg {

namespace {
using VADisplay = void *;
using VAStatus = int;
constexpr VAStatus kVaSuccess = 0;

inline uint16_t align16(uint32_t v) { return static_cast<uint16_t>((v + 15u) & ~15u); }
inline uint32_t align32(uint32_t v) { return (v + 31u) & ~31u; }
} // namespace

struct MsdkDecoder::Impl {
    void *vaLib = nullptr;
    void *vaDrmLib = nullptr;
    void *mfxLib = nullptr;

    VADisplay (*fnVaGetDisplayDRM)(int) = nullptr;
    VAStatus (*fnVaInitialize)(VADisplay, int *, int *) = nullptr;
    VAStatus (*fnVaTerminate)(VADisplay) = nullptr;

    decltype(&MFXInit) fnMfxInit = nullptr;
    decltype(&MFXClose) fnMfxClose = nullptr;
    decltype(&MFXVideoCORE_SetHandle) fnSetHandle = nullptr;
    decltype(&MFXVideoCORE_SyncOperation) fnSyncOp = nullptr;
    decltype(&MFXVideoDECODE_DecodeHeader) fnDecodeHeader = nullptr;
    decltype(&MFXVideoDECODE_QueryIOSurf) fnQueryIOSurf = nullptr;
    decltype(&MFXVideoDECODE_Init) fnDecodeInit = nullptr;
    decltype(&MFXVideoDECODE_Close) fnDecodeClose = nullptr;
    decltype(&MFXVideoDECODE_DecodeFrameAsync) fnDecodeFrame = nullptr;

    int drmFd = -1;
    VADisplay vaDpy = nullptr;
    mfxSession session = nullptr;
    bool loaded = false;
    bool seqRunning = false;

    mfxVideoParam decParam{};
    std::vector<mfxFrameSurface1> surfaces;
    std::vector<std::vector<uint8_t>> surfaceMem;
    uint32_t curW = 0;
    uint32_t curH = 0;

    bool loadLibs(std::string *err) {
        if (loaded) return true;
        vaLib = dlopen("libva.so.1", RTLD_NOW | RTLD_LOCAL);
        vaDrmLib = dlopen("libva-drm.so.1", RTLD_NOW | RTLD_LOCAL);
        mfxLib = dlopen("libmfxhw64.so", RTLD_NOW | RTLD_LOCAL);
        if (!vaLib || !vaDrmLib || !mfxLib) {
            if (err) {
                const char *dlErr = dlerror();
                *err = std::string("dlopen VA/MSDK failed: ") + (dlErr ? dlErr : "missing library");
            }
            unloadLibs();
            return false;
        }

        fnVaGetDisplayDRM = reinterpret_cast<decltype(fnVaGetDisplayDRM)>(dlsym(vaDrmLib, "vaGetDisplayDRM"));
        fnVaInitialize = reinterpret_cast<decltype(fnVaInitialize)>(dlsym(vaLib, "vaInitialize"));
        fnVaTerminate = reinterpret_cast<decltype(fnVaTerminate)>(dlsym(vaLib, "vaTerminate"));

        fnMfxInit = reinterpret_cast<decltype(fnMfxInit)>(dlsym(mfxLib, "MFXInit"));
        fnMfxClose = reinterpret_cast<decltype(fnMfxClose)>(dlsym(mfxLib, "MFXClose"));
        fnSetHandle = reinterpret_cast<decltype(fnSetHandle)>(dlsym(mfxLib, "MFXVideoCORE_SetHandle"));
        fnSyncOp = reinterpret_cast<decltype(fnSyncOp)>(dlsym(mfxLib, "MFXVideoCORE_SyncOperation"));
        fnDecodeHeader = reinterpret_cast<decltype(fnDecodeHeader)>(dlsym(mfxLib, "MFXVideoDECODE_DecodeHeader"));
        fnQueryIOSurf = reinterpret_cast<decltype(fnQueryIOSurf)>(dlsym(mfxLib, "MFXVideoDECODE_QueryIOSurf"));
        fnDecodeInit = reinterpret_cast<decltype(fnDecodeInit)>(dlsym(mfxLib, "MFXVideoDECODE_Init"));
        fnDecodeClose = reinterpret_cast<decltype(fnDecodeClose)>(dlsym(mfxLib, "MFXVideoDECODE_Close"));
        fnDecodeFrame = reinterpret_cast<decltype(fnDecodeFrame)>(dlsym(mfxLib, "MFXVideoDECODE_DecodeFrameAsync"));

        if (!fnVaGetDisplayDRM || !fnVaInitialize || !fnVaTerminate ||
            !fnMfxInit || !fnMfxClose || !fnSetHandle || !fnSyncOp ||
            !fnDecodeHeader || !fnQueryIOSurf || !fnDecodeInit || !fnDecodeClose || !fnDecodeFrame) {
            if (err) *err = "dlsym VA/MSDK symbol missing";
            unloadLibs();
            return false;
        }
        loaded = true;
        return true;
    }

    void unloadLibs() {
        if (mfxLib) dlclose(mfxLib);
        if (vaDrmLib) dlclose(vaDrmLib);
        if (vaLib) dlclose(vaLib);
        mfxLib = vaDrmLib = vaLib = nullptr;
        loaded = false;
    }

    bool openSession(std::string *err) {
        if (session) return true;
        if (!loadLibs(err)) return false;

        const char *nodes[] = {"/dev/dri/renderD128", "/dev/dri/card0"};
        for (const char *node : nodes) {
            drmFd = open(node, O_RDWR | O_CLOEXEC);
            if (drmFd >= 0) break;
        }
        if (drmFd < 0) {
            if (err) *err = "Cannot open /dev/dri/renderD128 or card0";
            return false;
        }

        vaDpy = fnVaGetDisplayDRM(drmFd);
        if (!vaDpy) {
            closeSession();
            if (err) *err = "vaGetDisplayDRM failed";
            return false;
        }
        int major = 0, minor = 0;
        if (fnVaInitialize(vaDpy, &major, &minor) != kVaSuccess) {
            vaDpy = nullptr;
            closeSession();
            if (err) *err = "vaInitialize failed";
            return false;
        }

        mfxVersion ver{};
        ver.Major = 1;
        ver.Minor = 0;
        mfxStatus sts = fnMfxInit(MFX_IMPL_HARDWARE | MFX_IMPL_VIA_VAAPI, &ver, &session);
        if (sts < MFX_ERR_NONE || !session) {
            session = nullptr;
            closeSession();
            if (err) *err = "MFXInit failed: " + std::to_string(sts);
            return false;
        }
        sts = fnSetHandle(session, MFX_HANDLE_VA_DISPLAY, vaDpy);
        if (sts < MFX_ERR_NONE) {
            closeSession();
            if (err) *err = "MFXVideoCORE_SetHandle failed: " + std::to_string(sts);
            return false;
        }
        return true;
    }

    void stopSeq() {
        if (seqRunning && session && fnDecodeClose) {
            fnDecodeClose(session);
        }
        seqRunning = false;
        surfaces.clear();
        surfaceMem.clear();
        curW = curH = 0;
    }

    void closeSession() {
        stopSeq();
        if (session && fnMfxClose) {
            fnMfxClose(session);
            session = nullptr;
        }
        if (vaDpy && fnVaTerminate) {
            fnVaTerminate(vaDpy);
            vaDpy = nullptr;
        }
        if (drmFd >= 0) {
            ::close(drmFd);
            drmFd = -1;
        }
    }

    bool startSeq(mfxBitstream *bs, std::string *err) {
        stopSeq();
        std::memset(&decParam, 0, sizeof(decParam));
        decParam.mfx.CodecId = MFX_CODEC_AVC;
        decParam.IOPattern = MFX_IOPATTERN_OUT_SYSTEM_MEMORY;

        mfxStatus sts = fnDecodeHeader(session, bs, &decParam);
        if (sts == MFX_ERR_MORE_DATA) return false;
        if (sts < MFX_ERR_NONE) {
            if (err) *err = "MFXVideoDECODE_DecodeHeader failed: " + std::to_string(sts);
            return false;
        }

        decParam.AsyncDepth = 1;
        decParam.IOPattern = MFX_IOPATTERN_OUT_SYSTEM_MEMORY;

        mfxFrameAllocRequest req{};
        sts = fnQueryIOSurf(session, &decParam, &req);
        if (sts < MFX_ERR_NONE) {
            if (err) *err = "MFXVideoDECODE_QueryIOSurf failed: " + std::to_string(sts);
            return false;
        }

        uint16_t nSurf = std::max<uint16_t>(req.NumFrameSuggested, 6);
        uint16_t w = align16(decParam.mfx.FrameInfo.Width ? decParam.mfx.FrameInfo.Width : decParam.mfx.FrameInfo.CropW);
        uint16_t h = align16(decParam.mfx.FrameInfo.Height ? decParam.mfx.FrameInfo.Height : decParam.mfx.FrameInfo.CropH);
        uint32_t pitch = align32(w);
        size_t yBytes = static_cast<size_t>(pitch) * h;
        size_t uvBytes = yBytes / 2;

        surfaces.resize(nSurf);
        surfaceMem.resize(nSurf);
        for (uint16_t i = 0; i < nSurf; i++) {
            surfaceMem[i].assign(yBytes + uvBytes + 64, 0);
            uint8_t *base = surfaceMem[i].data();
            uintptr_t aligned = (reinterpret_cast<uintptr_t>(base) + 31u) & ~static_cast<uintptr_t>(31u);
            uint8_t *yPtr = reinterpret_cast<uint8_t *>(aligned);
            std::memset(&surfaces[i], 0, sizeof(mfxFrameSurface1));
            surfaces[i].Info = decParam.mfx.FrameInfo;
            surfaces[i].Data.Y = yPtr;
            surfaces[i].Data.UV = yPtr + yBytes;
            surfaces[i].Data.Pitch = static_cast<mfxU16>(pitch);
        }

        sts = fnDecodeInit(session, &decParam);
        if (sts < MFX_ERR_NONE) {
            stopSeq();
            if (err) *err = "MFXVideoDECODE_Init failed: " + std::to_string(sts);
            return false;
        }

        curW = decParam.mfx.FrameInfo.CropW ? decParam.mfx.FrameInfo.CropW : w;
        curH = decParam.mfx.FrameInfo.CropH ? decParam.mfx.FrameInfo.CropH : h;
        seqRunning = true;
        return true;
    }

    mfxFrameSurface1 *freeSurface() {
        for (auto &s : surfaces) {
            if (s.Data.Locked == 0) return &s;
        }
        return nullptr;
    }
};

MsdkDecoder::MsdkDecoder() : impl_(new Impl()) {}
MsdkDecoder::~MsdkDecoder() { close(); }

bool MsdkDecoder::init(std::string *err) {
    return impl_->openSession(err);
}

void MsdkDecoder::close() {
    if (impl_) {
        impl_->closeSession();
        impl_->unloadLibs();
    }
}

bool MsdkDecoder::isReady() const {
    return impl_ && impl_->session != nullptr;
}

bool MsdkDecoder::decodeAccessUnit(const uint8_t *annexB, size_t len, const FrameCallback &cb, std::string *err) {
    if (!annexB || len == 0) return false;
    if (!impl_->session && !impl_->openSession(err)) return false;

    mfxBitstream bs{};
    bs.Data = const_cast<mfxU8 *>(annexB);
    bs.DataLength = static_cast<mfxU32>(len);
    bs.MaxLength = static_cast<mfxU32>(len);
    bs.DataFlag = MFX_BITSTREAM_COMPLETE_FRAME;

    if (!impl_->seqRunning) {
        if (!impl_->startSeq(&bs, err)) return false;
    }

    int busy = 0;
    while (bs.DataLength > 0) {
        mfxFrameSurface1 *work = impl_->freeSurface();
        if (!work) {
            if (err) *err = "no free MSDK surfaces";
            return false;
        }
        mfxFrameSurface1 *out = nullptr;
        mfxSyncPoint sync = nullptr;
        mfxStatus sts = impl_->fnDecodeFrame(impl_->session, &bs, work, &out, &sync);

        if (sts == MFX_WRN_DEVICE_BUSY) {
            if (++busy > 200) {
                if (err) *err = "MSDK device busy timeout";
                return false;
            }
            usleep(1000);
            continue;
        }
        busy = 0;

        if (sts == MFX_ERR_INCOMPATIBLE_VIDEO_PARAM || sts == MFX_WRN_VIDEO_PARAM_CHANGED) {
            // Sequence parameters changed: restart decoder on next SPS/current AU
            impl_->stopSeq();
            if (!impl_->startSeq(&bs, err)) return false;
            continue;
        }
        if (sts == MFX_ERR_MORE_SURFACE) {
            continue;
        }
        if (sts == MFX_ERR_MORE_DATA) {
            break;
        }
        if (sts < MFX_ERR_NONE) {
            if (err) *err = "MFXVideoDECODE_DecodeFrameAsync failed: " + std::to_string(sts);
            return false;
        }

        if (sync && out) {
            sts = impl_->fnSyncOp(impl_->session, sync, 1000);
            if (sts >= MFX_ERR_NONE && cb) {
                DecodedFrame df;
                df.width = out->Info.CropW ? out->Info.CropW : impl_->curW;
                df.height = out->Info.CropH ? out->Info.CropH : impl_->curH;
                df.yPitch = out->Data.Pitch;
                df.uvPitch = out->Data.Pitch;
                df.yPlane = out->Data.Y + static_cast<size_t>(out->Info.CropY) * out->Data.Pitch + out->Info.CropX;
                df.uvPlane = out->Data.UV + static_cast<size_t>(out->Info.CropY / 2) * out->Data.Pitch + out->Info.CropX;
                cb(df);
            }
        }
    }
    return true;
}

} // namespace pg
