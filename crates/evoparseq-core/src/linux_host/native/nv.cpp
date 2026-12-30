#include "desktop.hpp"
#if __has_include(<nvEncodeAPI.h>)
#include <nvEncodeAPI.h>
#elif __has_include(<ffnvcodec/nvEncodeAPI.h>)
#include <ffnvcodec/nvEncodeAPI.h>
#endif
#if defined(NVENCAPI_MAJOR_VERSION) && NVENCAPI_MAJOR_VERSION >= 12
extern "C" unsigned epq_nv_api() { return NVENCAPI_MAJOR_VERSION; }
#include <dlfcn.h>
#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <fcntl.h>
#include <gbm.h>

namespace {
void success(NVENCSTATUS status, const char *name) {
    if (status != NV_ENC_SUCCESS)
        throw std::runtime_error(std::string(name) + " status " + std::to_string(status));
}
template <class T> void colour(T &v, bool hdr) {
    v.videoSignalTypePresentFlag = 1;
    v.videoFormat = decltype(v.videoFormat)(5);
    v.videoFullRangeFlag = 0;
    v.colourDescriptionPresentFlag = 1;
    v.colourPrimaries = decltype(v.colourPrimaries)(hdr ? 9 : 1);
    v.transferCharacteristics = decltype(v.transferCharacteristics)(hdr ? 16 : 1);
    v.colourMatrix = decltype(v.colourMatrix)(hdr ? 9 : 1);
}
struct Nv final : Encoder {
    Fd fd;
    gbm_device *gbm = nullptr;
    EGLDisplay d = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    GLuint fb[2]{}, texture[2]{};
    void *lib = nullptr, *encoder = nullptr;
    NV_ENCODE_API_FUNCTION_LIST api{};
    NV_ENC_INITIALIZE_PARAMS init{};
    NV_ENC_CONFIG config{};
    NV_ENC_OUTPUT_PTR output = nullptr;
    NV_ENC_REGISTERED_PTR registered = nullptr;
    NV_ENC_BUFFER_FORMAT format{};
    Config cfg{};
    unsigned index = 0;
    ~Nv() {
        if (ctx)
            eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
        if (encoder) {
            if (registered)
                api.nvEncUnregisterResource(encoder, registered);
            if (output)
                api.nvEncDestroyBitstreamBuffer(encoder, output);
            api.nvEncDestroyEncoder(encoder);
        }
        if (lib)
            dlclose(lib);
        if (ctx) {
            eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroyContext(d, ctx);
        }
        if (d)
            eglTerminate(d);
        if (gbm)
            gbm_device_destroy(gbm);
    }
    void current() {
        check(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx), "EGL context unavailable");
    }
    void open(const Config &c, const char *path) {
        cfg = c;
        fd.value = ::open(path, O_RDWR | O_CLOEXEC);
        check(fd.value >= 0, "cannot open NVIDIA render node");
        gbm = gbm_create_device(fd.value);
        check(gbm, "GBM unavailable");
        d = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, nullptr);
        check(d && eglInitialize(d, nullptr, nullptr) && eglBindAPI(EGL_OPENGL_API),
              "EGL OpenGL unavailable");
        check(epoxy_has_egl_extension(d, "EGL_EXT_image_dma_buf_import") &&
                  epoxy_has_egl_extension(d, "EGL_KHR_surfaceless_context") &&
                  epoxy_has_egl_extension(d, "EGL_KHR_no_config_context"),
              "missing DMA-BUF EGL extensions");
        ctx = eglCreateContext(d, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, nullptr);
        check(ctx, "EGL context creation failed");
        current();
        check(epoxy_gl_version() >= 30 && epoxy_has_gl_extension("GL_OES_EGL_image"),
              "required GL image support unavailable");
        glGenFramebuffers(2, fb);
        glGenTextures(2, texture);
        glBindTexture(GL_TEXTURE_2D, texture[1]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexImage2D(GL_TEXTURE_2D, 0, c.ten ? GL_RGB10_A2 : GL_RGBA8, c.width, c.height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fb[1]);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture[1],
                               0);
        check(glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE,
              "NVENC texture unavailable");
        lib = dlopen("libnvidia-encode.so.1", RTLD_NOW | RTLD_LOCAL);
        check(lib, "NVIDIA driver lacks libnvidia-encode.so.1");
        auto create = reinterpret_cast<decltype(&NvEncodeAPICreateInstance)>(
            dlsym(lib, "NvEncodeAPICreateInstance"));
        check(create, "NVENC API unavailable");
        api.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        success(create(&api), "NVENC driver API");
        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS params{};
        params.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
        params.deviceType = NV_ENC_DEVICE_TYPE_OPENGL;
        params.apiVersion = NVENCAPI_VERSION;
        success(api.nvEncOpenEncodeSessionEx(&params, &encoder), "NVENC OpenGL session");
        init.version = NV_ENC_INITIALIZE_PARAMS_VER;
        init.encodeGUID = c.codec == 1   ? NV_ENC_CODEC_H264_GUID
                          : c.codec == 2 ? NV_ENC_CODEC_HEVC_GUID
                                         : NV_ENC_CODEC_AV1_GUID;
        init.presetGUID = NV_ENC_PRESET_P4_GUID;
        init.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
        init.encodeWidth = init.darWidth = c.width;
        init.encodeHeight = init.darHeight = c.height;
        init.frameRateNum = c.fps;
        init.frameRateDen = 1;
        init.enablePTD = 1;
        NV_ENC_PRESET_CONFIG preset{};
        preset.version = NV_ENC_PRESET_CONFIG_VER;
        preset.presetCfg.version = NV_ENC_CONFIG_VER;
        success(api.nvEncGetEncodePresetConfigEx(encoder, init.encodeGUID, init.presetGUID,
                                                 init.tuningInfo, &preset),
                "NVENC codec and preset");
        config = preset.presetCfg;
        config.version = NV_ENC_CONFIG_VER;
        config.gopLength = NVENC_INFINITE_GOPLENGTH;
        config.frameIntervalP = 1;
        auto &rc = config.rcParams;
        rc.rateControlMode = NV_ENC_PARAMS_RC_CBR;
        rc.averageBitRate = rc.maxBitRate = c.bitrate;
        rc.vbvBufferSize = rc.vbvInitialDelay = (c.bitrate + c.fps - 1) / c.fps;
        rc.enableLookahead = rc.lookaheadDepth = rc.enableTemporalAQ = 0;
        rc.zeroReorderDelay = 1;
        rc.multiPass = NV_ENC_MULTI_PASS_DISABLED;
        if (c.codec == 1) {
            config.profileGUID = NV_ENC_H264_PROFILE_HIGH_GUID;
            auto &h = config.encodeCodecConfig.h264Config;
            h.idrPeriod = config.gopLength;
            h.repeatSPSPPS = 1;
            h.chromaFormatIDC = 1;
            h.sliceMode = c.rows ? 2 : 3;
            h.sliceModeData = std::max(1u, c.rows);
            colour(h.h264VUIParameters, false);
        } else if (c.codec == 2) {
            config.profileGUID = c.chroma ? NV_ENC_HEVC_PROFILE_FREXT_GUID
                                 : c.ten  ? NV_ENC_HEVC_PROFILE_MAIN10_GUID
                                          : NV_ENC_HEVC_PROFILE_MAIN_GUID;
            auto &h = config.encodeCodecConfig.hevcConfig;
            h.idrPeriod = config.gopLength;
            h.repeatSPSPPS = 1;
            h.chromaFormatIDC = c.chroma ? 3 : 1;
#if NVENCAPI_MAJOR_VERSION > 12 || NVENCAPI_MINOR_VERSION >= 2
            h.inputBitDepth = h.outputBitDepth = c.ten ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
#else
            h.pixelBitDepthMinus8 = c.ten ? 2 : 0;
#endif
            colour(h.hevcVUIParameters, c.hdr);
            if (c.evo) {
                rc.rateControlMode = NV_ENC_PARAMS_RC_CONSTQP;
                rc.averageBitRate = rc.maxBitRate = rc.vbvBufferSize = rc.vbvInitialDelay = 0;
                rc.enableAQ = rc.enableMinQP = rc.enableMaxQP = rc.enableInitialRCQP = 0;
                rc.constQP.qpIntra = 19;
                rc.constQP.qpInterP = rc.constQP.qpInterB = 24;
                h.maxNumRefFramesInDPB = 1;
                h.sliceMode = 3;
                h.sliceModeData = (c.height + 31) / 32;
            }
        } else {
            config.profileGUID = NV_ENC_AV1_PROFILE_MAIN_GUID;
            auto &a = config.encodeCodecConfig.av1Config;
            a.idrPeriod = config.gopLength;
            a.repeatSeqHdr = 1;
            a.chromaFormatIDC = 1;
            a.colorPrimaries = decltype(a.colorPrimaries)(c.hdr ? 9 : 1);
            a.transferCharacteristics = decltype(a.transferCharacteristics)(c.hdr ? 16 : 1);
            a.matrixCoefficients = decltype(a.matrixCoefficients)(c.hdr ? 9 : 1);
            a.colorRange = 0;
#if NVENCAPI_MAJOR_VERSION > 12 || NVENCAPI_MINOR_VERSION >= 2
            a.inputBitDepth = a.outputBitDepth = c.ten ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
#else
            a.inputPixelBitDepthMinus8 = a.pixelBitDepthMinus8 = c.ten ? 2 : 0;
#endif
        }
        init.encodeConfig = &config;
        success(api.nvEncInitializeEncoder(encoder, &init), "NVENC initialize");
        NV_ENC_CREATE_BITSTREAM_BUFFER buffer{};
        buffer.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
        success(api.nvEncCreateBitstreamBuffer(encoder, &buffer), "NVENC output");
        output = buffer.bitstreamBuffer;
        format = c.ten ? NV_ENC_BUFFER_FORMAT_ABGR10 : NV_ENC_BUFFER_FORMAT_ABGR;
        NV_ENC_INPUT_RESOURCE_OPENGL_TEX tex{texture[1], GL_TEXTURE_2D};
        NV_ENC_REGISTER_RESOURCE reg{};
        reg.version = NV_ENC_REGISTER_RESOURCE_VER;
        reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_OPENGL_TEX;
        reg.resourceToRegister = &tex;
        reg.bufferFormat = format;
        reg.width = c.width;
        reg.height = c.height;
        reg.pitch = c.width * 4;
        success(api.nvEncRegisterResource(encoder, &reg), "NVENC register GL texture");
        registered = reg.registeredResource;
    }
    std::vector<uint64_t> modifiers(uint32_t format) const override {
        // External-only images cannot be attached to a GL read framebuffer.
        std::vector<uint64_t> layouts;
        if (epoxy_has_egl_extension(d, "EGL_EXT_image_dma_buf_import_modifiers")) {
            EGLint count = 0;
            if (eglQueryDmaBufModifiersEXT(d, format, 0, nullptr, nullptr, &count) && count > 0 &&
                count <= 256) {
                std::vector<EGLuint64KHR> values(count);
                std::vector<EGLBoolean> external(count);
                if (eglQueryDmaBufModifiersEXT(d, format, count, values.data(), external.data(),
                                               &count)) {
                    for (int i = 0; i < count; ++i)
                        if (!external[i] && values[i] != DRM_FORMAT_MOD_INVALID)
                            layouts.push_back(values[i]);
                }
            }
        }
        layouts.push_back(DRM_FORMAT_MOD_INVALID);
        return layouts;
    }
    void prepare(const Frame &f) {
        EGLint attrs[50] = {
            EGL_WIDTH,    int(f.width), EGL_HEIGHT, int(f.height), EGL_LINUX_DRM_FOURCC_EXT,
            int(f.format)};
        int n = 6;
        for (unsigned i = 0; i < f.planes; i++) {
            auto key = i == 3 ? EGL_DMA_BUF_PLANE3_FD_EXT : EGL_DMA_BUF_PLANE0_FD_EXT + 3 * i;
            attrs[n++] = key;
            attrs[n++] = f.fd[i];
            attrs[n++] = key + 1;
            attrs[n++] = f.offset[i];
            attrs[n++] = key + 2;
            attrs[n++] = f.pitch[i];
            if (f.modifier != DRM_FORMAT_MOD_INVALID) {
                check(epoxy_has_egl_extension(d, "EGL_EXT_image_dma_buf_import_modifiers"),
                      "EGL modifier support unavailable");
                attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT + 2 * i;
                attrs[n++] = int(f.modifier);
                attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT + 2 * i;
                attrs[n++] = int(f.modifier >> 32);
            }
        }
        attrs[n] = EGL_NONE;
        auto image = eglCreateImageKHR(d, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
        check(image, "EGL cannot import this DMA-BUF");
        glBindTexture(GL_TEXTURE_2D, texture[0]);
        glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, image);
        eglDestroyImageKHR(d, image);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fb[0]);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture[0],
                               0);
        check(glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE,
              "DMA-BUF cannot be read by GL");
        // NVENC registration binds a fixed-size texture. Imported compositor
        // buffers rotate and may change size. Blit once into the registered RGB target.
        glBlitFramebuffer(0, 0, f.width, f.height, 0, 0, cfg.width, cfg.height, GL_COLOR_BUFFER_BIT,
                          GL_LINEAR);
        check(glGetError() == GL_NO_ERROR, "GPU scaling failed");
    }
    void encode(const Frame &src, bool force, uint32_t rate, Bytes &bytes) override {
        current();
        prepare(src);
        auto &rc = config.rcParams;
        if (!cfg.evo && rc.averageBitRate != rate) {
            rc.averageBitRate = rc.maxBitRate = rate;
            rc.vbvBufferSize = rc.vbvInitialDelay = (rate + cfg.fps - 1) / cfg.fps;
            NV_ENC_RECONFIGURE_PARAMS re{};
            re.version = NV_ENC_RECONFIGURE_PARAMS_VER;
            re.reInitEncodeParams = init;
            success(api.nvEncReconfigureEncoder(encoder, &re), "NVENC bitrate");
        }
        NV_ENC_MAP_INPUT_RESOURCE map{};
        map.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
        map.registeredResource = registered;
        success(api.nvEncMapInputResource(encoder, &map), "NVENC map");
        struct Unmap {
            Nv *v;
            NV_ENC_INPUT_PTR p;
            ~Unmap() { v->api.nvEncUnmapInputResource(v->encoder, p); }
        } unmap{this, map.mappedResource};
        NV_ENC_PIC_PARAMS pic{};
        pic.version = NV_ENC_PIC_PARAMS_VER;
        pic.inputWidth = cfg.width;
        pic.inputHeight = cfg.height;
        pic.inputPitch = cfg.width * 4;
        pic.frameIdx = index++;
        pic.inputBuffer = map.mappedResource;
        pic.outputBitstream = output;
        pic.bufferFmt = map.mappedBufferFmt;
        pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
        if (force)
            pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
        success(api.nvEncEncodePicture(encoder, &pic), "NVENC picture");
        NV_ENC_LOCK_BITSTREAM lock{};
        lock.version = NV_ENC_LOCK_BITSTREAM_VER;
        lock.outputBitstream = output;
        success(api.nvEncLockBitstream(encoder, &lock), "NVENC bitstream");
        struct Unlock {
            Nv *v;
            ~Unlock() { v->api.nvEncUnlockBitstream(v->encoder, v->output); }
        } unlock{this};
        auto p = static_cast<uint8_t *>(lock.bitstreamBufferPtr);
        check(p && lock.bitstreamSizeInBytes <= 4194304, "invalid NVENC output");
        bytes.assign(p, p + lock.bitstreamSizeInBytes);
    }
};
} // namespace
std::unique_ptr<Encoder> nv_encoder(const Config &c, const char *path) {
    auto n = std::make_unique<Nv>();
    n->open(c, path);
    return n;
}
#else
extern "C" unsigned epq_nv_api() { return 0; }
std::unique_ptr<Encoder> nv_encoder(const Config &, const char *) {
    throw std::runtime_error("build with NVIDIA Video Codec SDK 12+ headers for NVENC");
}
#endif
