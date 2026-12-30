#pragma once
#include "desktop.hpp"
#include <va/va.h>
#if __has_include(<vpl/mfxdispatcher.h>)
#include <vpl/mfxdispatcher.h>
#include <vpl/mfxvideo.h>
#endif

// AV1 requires packed frame headers on common Intel VA drivers. Ask the
// hardware oneVPL implementation for a native encode surface. VA VPP writes
// the conversion directly into that surface while its reference is held.
namespace {
#if defined(MFX_VERSION) && MFX_VERSION >= 2008
struct Vpl {
    OptionalLibrary library{"libvpl.so.2"};
#define EPQ_VPL(symbol) decltype(&symbol) symbol##Fn = library.lookup<decltype(&symbol)>(#symbol)
    EPQ_VPL(MFXLoad);
    EPQ_VPL(MFXUnload);
    EPQ_VPL(MFXCreateConfig);
    EPQ_VPL(MFXSetConfigFilterProperty);
    EPQ_VPL(MFXCreateSession);
    EPQ_VPL(MFXClose);
    EPQ_VPL(MFXVideoCORE_SetHandle);
    EPQ_VPL(MFXVideoENCODE_Init);
    EPQ_VPL(MFXVideoENCODE_Reset);
    EPQ_VPL(MFXVideoENCODE_GetVideoParam);
    EPQ_VPL(MFXVideoENCODE_Close);
    EPQ_VPL(MFXMemory_GetSurfaceForEncode);
    EPQ_VPL(MFXVideoENCODE_EncodeFrameAsync);
    EPQ_VPL(MFXVideoCORE_SyncOperation);
#undef EPQ_VPL
    bool available() const {
        return MFXLoadFn && MFXUnloadFn && MFXCreateConfigFn && MFXSetConfigFilterPropertyFn &&
               MFXCreateSessionFn && MFXCloseFn && MFXVideoCORE_SetHandleFn &&
               MFXVideoENCODE_InitFn && MFXVideoENCODE_ResetFn && MFXVideoENCODE_GetVideoParamFn &&
               MFXVideoENCODE_CloseFn && MFXMemory_GetSurfaceForEncodeFn &&
               MFXVideoENCODE_EncodeFrameAsyncFn && MFXVideoCORE_SyncOperationFn;
    }
    mfxLoader loader = nullptr;
    mfxSession session = nullptr;
    mfxVideoParam params{};
    mfxExtAV1BitstreamParam obu{};
    mfxExtVideoSignalInfo signal{};
    mfxExtBuffer *extensions[2] = {&obu.Header, &signal.Header};
    bool active = false;
    uint64_t index = 0;
    Bytes storage;
    ~Vpl() {
        if (active)
            MFXVideoENCODE_CloseFn(session);
        if (session)
            MFXCloseFn(session);
        if (loader)
            MFXUnloadFn(loader);
    }
    static void success(mfxStatus s, const char *field) {
        // Reject partial software acceleration. Bounded parameter adjustment
        // at initialization is checked again against the negotiated format.
        if (s != MFX_ERR_NONE)
            throw std::runtime_error(std::string("oneVPL ") + field + " status " +
                                     std::to_string(s));
    }
    void filter(const char *key, unsigned n) {
        auto cfg = MFXCreateConfigFn(loader);
        check(cfg, "cannot configure oneVPL");
        mfxVariant v{};
        v.Version.Version = MFX_VARIANT_VERSION;
        v.Type = MFX_VARIANT_TYPE_U32;
        v.Data.U32 = n;
        success(MFXSetConfigFilterPropertyFn(cfg, reinterpret_cast<const mfxU8 *>(key), v), key);
    }
    static mfxU16 kbps(uint32_t rate) {
        // Keep one multiplier across live resets, including the 200 Mbit/s ceiling.
        return static_cast<mfxU16>((rate + 3999) / 4000);
    }
    void open(const Config &cfg, VADisplay display) {
        check(available(), "install the Intel oneVPL dispatcher and GPU runtime for AV1");
        loader = MFXLoadFn();
        check(loader, "oneVPL loader unavailable");
        filter("mfxImplDescription.Impl", MFX_IMPL_TYPE_HARDWARE);
        filter("mfxImplDescription.AccelerationMode", MFX_ACCEL_MODE_VIA_VAAPI);
        filter("mfxImplDescription.mfxEncoderDescription.encoder.CodecID", MFX_CODEC_AV1);
        success(MFXCreateSessionFn(loader, 0, &session), "hardware AV1 session");
        success(MFXVideoCORE_SetHandleFn(session, MFX_HANDLE_VA_DISPLAY, display),
                "bind VA display");
        params.AsyncDepth = 1;
        params.IOPattern = MFX_IOPATTERN_IN_VIDEO_MEMORY;
        auto &p = params.mfx;
        p.CodecId = MFX_CODEC_AV1;
        p.CodecProfile = MFX_PROFILE_AV1_MAIN;
        p.TargetUsage = MFX_TARGETUSAGE_BEST_SPEED;
        p.GopPicSize = 240;
        p.GopRefDist = 1;
        p.NumRefFrame = 1;
        p.RateControlMethod = MFX_RATECONTROL_CBR;
        p.BRCParamMultiplier = 4;
        p.TargetKbps = p.MaxKbps = kbps(cfg.bitrate);
        auto &f = p.FrameInfo;
        f.FourCC = cfg.ten ? MFX_FOURCC_P010 : MFX_FOURCC_NV12;
        f.BitDepthLuma = f.BitDepthChroma = cfg.ten ? 10 : 8;
        f.Shift = cfg.ten;
        f.ChromaFormat = MFX_CHROMAFORMAT_YUV420;
        f.PicStruct = MFX_PICSTRUCT_PROGRESSIVE;
        f.Width = (cfg.width + 15) & ~15u;
        f.Height = (cfg.height + 15) & ~15u;
        f.CropW = cfg.width;
        f.CropH = cfg.height;
        f.FrameRateExtN = cfg.fps;
        f.FrameRateExtD = 1;
        obu.Header = {MFX_EXTBUFF_AV1_BITSTREAM_PARAM, sizeof(obu)};
        obu.WriteIVFHeaders = MFX_CODINGOPTION_OFF;
        signal.Header = {MFX_EXTBUFF_VIDEO_SIGNAL_INFO, sizeof(signal)};
        signal.VideoFormat = 5;
        signal.ColourDescriptionPresent = 1;
        signal.ColourPrimaries = signal.MatrixCoefficients = cfg.hdr ? 9 : 1;
        signal.TransferCharacteristics = cfg.hdr ? 16 : 1;
        params.ExtParam = extensions;
        params.NumExtParam = 2;
        auto status = MFXVideoENCODE_InitFn(session, &params);
        if (status != MFX_WRN_INCOMPATIBLE_VIDEO_PARAM)
            success(status, "initialize AV1");
        active = true;
        mfxVideoParam actual{};
        success(MFXVideoENCODE_GetVideoParamFn(session, &actual), "confirm parameters");
        const auto &a = actual.mfx.FrameInfo;
        check(actual.IOPattern == MFX_IOPATTERN_IN_VIDEO_MEMORY &&
                  actual.mfx.CodecId == MFX_CODEC_AV1 &&
                  actual.mfx.RateControlMethod == MFX_RATECONTROL_CBR &&
                  actual.mfx.GopRefDist == 1 && a.FourCC == f.FourCC && a.CropW == cfg.width &&
                  a.CropH == cfg.height && a.FrameRateExtD &&
                  a.FrameRateExtN == cfg.fps * a.FrameRateExtD,
              "oneVPL changed the negotiated profile");
        storage.resize(4194304);
    }
    template <typename Convert>
    void encode(VADisplay display, bool force, unsigned rate, Bytes &bytes, Convert convert) {
        if (params.mfx.TargetKbps != kbps(rate)) {
            params.mfx.TargetKbps = params.mfx.MaxKbps = kbps(rate);
            success(MFXVideoENCODE_ResetFn(session, &params), "AV1 rate change");
        }
        mfxFrameSurface1 *s = nullptr;
        success(MFXMemory_GetSurfaceForEncodeFn(session, &s), "encode surface");
        check(s && s->FrameInterface && s->FrameInterface->Release, "missing oneVPL surface");
        struct Release {
            mfxFrameSurface1 *surface;
            ~Release() { surface->FrameInterface->Release(surface); }
        } release{s};
        auto api = s->FrameInterface;
        check(api->GetDeviceHandle && api->GetNativeHandle, "oneVPL native VA handle unavailable");
        mfxHDL handle = nullptr;
        mfxHandleType type{};
        success(api->GetDeviceHandle(s, &handle, &type), "VA device");
        check(type == MFX_HANDLE_VA_DISPLAY && handle == display, "unexpected oneVPL VA display");
        mfxResourceType resource{};
        success(api->GetNativeHandle(s, &handle, &resource), "VA surface");
        check(resource == MFX_RESOURCE_VA_SURFACE_PTR && handle, "expected a VA surface");
        convert(*static_cast<VASurfaceID *>(handle));
        s->Data.TimeStamp = index++ * 90000 / params.mfx.FrameInfo.FrameRateExtN;
        mfxEncodeCtrl ctrl{};
        if (force)
            ctrl.FrameType = MFX_FRAMETYPE_I | MFX_FRAMETYPE_REF | MFX_FRAMETYPE_IDR;
        mfxBitstream bs{};
        bs.Data = storage.data();
        bs.MaxLength = storage.size();
        mfxSyncPoint sync = nullptr;
        success(MFXVideoENCODE_EncodeFrameAsyncFn(session, &ctrl, s, &bs, &sync), "submit AV1");
        check(sync, "oneVPL buffered a low-latency frame");
        success(MFXVideoCORE_SyncOperationFn(session, sync, 2000), "complete AV1");
        check(bs.DataOffset <= storage.size() && bs.DataLength <= storage.size() - bs.DataOffset,
              "AV1 compressed output overflow");
        bytes.assign(bs.Data + bs.DataOffset, bs.Data + bs.DataOffset + bs.DataLength);
    }
};
#else
struct Vpl {
    bool available() const { return false; }
    void open(const Config &, VADisplay) {
        throw std::runtime_error("build with oneVPL 2.8+ headers for Intel AV1");
    }
    template <typename Convert> void encode(VADisplay, bool, unsigned, Bytes &, Convert) {
        throw std::runtime_error("oneVPL unavailable");
    }
};
#endif
} // namespace
