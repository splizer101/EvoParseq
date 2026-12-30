#include "av1.hpp"
#include "vpl.hpp"
#include <fcntl.h>
#include <sys/stat.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>

namespace {
void ok(VAStatus s) {
    if (s != VA_STATUS_SUCCESS)
        throw std::runtime_error(vaErrorStr(s));
}
struct Surface {
    VADisplay display;
    VASurfaceID id = VA_INVALID_SURFACE;
    ~Surface() {
        if (id != VA_INVALID_SURFACE)
            vaDestroySurfaces(display, &id, 1);
    }
};
struct Buffers {
    VADisplay display;
    VAContextID context;
    std::vector<VABufferID> ids;
    Buffers(VADisplay d, VAContextID c) : display(d), context(c) {}
    template <class T> void add(VABufferType type, T &value) {
        ids.push_back(VA_INVALID_ID);
        ok(vaCreateBuffer(display, context, type, sizeof(T), 1, &value, &ids.back()));
    }
    void packed(unsigned type, Av1Obu &obu) {
        VAEncPackedHeaderParameterBuffer header{};
        header.type = type;
        header.bit_length = obu.data.size() * 8;
        add(VAEncPackedHeaderParameterBufferType, header);
        ids.push_back(VA_INVALID_ID);
        ok(vaCreateBuffer(display, context, VAEncPackedHeaderDataBufferType, obu.data.size(), 1,
                          obu.data.data(), &ids.back()));
    }
    template <class T> void misc(VAEncMiscParameterType kind, T data) {
        struct Parameter {
            VAEncMiscParameterType type;
            T payload;
        };
        static_assert(offsetof(Parameter, payload) == sizeof(VAEncMiscParameterBuffer));
        Parameter p{kind, data};
        add(VAEncMiscParameterBufferType, p);
    }
    void submit(VASurfaceID target) {
        ok(vaBeginPicture(display, context, target));
        auto s = vaRenderPicture(display, context, ids.data(), ids.size());
        auto end = vaEndPicture(display, context);
        ok(s);
        ok(end);
    }
    ~Buffers() {
        for (auto id : ids)
            if (id != VA_INVALID_ID)
                vaDestroyBuffer(display, id);
    }
};
uint32_t va_format(uint32_t drm) {
    switch (drm) {
    case DRM_FORMAT_XRGB8888:
        return VA_FOURCC_BGRX;
    case DRM_FORMAT_ARGB8888:
        return VA_FOURCC_BGRA;
    case DRM_FORMAT_XBGR8888:
        return VA_FOURCC_RGBX;
    case DRM_FORMAT_ABGR8888:
        return VA_FOURCC_RGBA;
    case DRM_FORMAT_XRGB2101010:
        return VA_FOURCC_X2R10G10B10;
    case DRM_FORMAT_ARGB2101010:
        return VA_FOURCC_A2R10G10B10;
    case DRM_FORMAT_XBGR2101010:
        return VA_FOURCC_X2B10G10R10;
    case DRM_FORMAT_ABGR2101010:
        return VA_FOURCC_A2B10G10R10;
    default:
        throw std::runtime_error("unsupported VA input fourcc");
    }
}
VASurfaceAttrib attribute(VASurfaceAttribType type, int value) {
    VASurfaceAttrib a{};
    a.type = type;
    a.flags = VA_SURFACE_ATTRIB_SETTABLE;
    a.value.type = VAGenericValueTypeInteger;
    a.value.value.i = value;
    return a;
}
void import_frame(const Frame &src, Surface &out) {
    VADRMPRIMESurfaceDescriptor d{};
    d.width = src.width;
    d.height = src.height;
    d.fourcc = va_format(src.format);
    d.num_layers = 1;
    d.layers[0].drm_format = src.format;
    d.layers[0].num_planes = src.planes;
    for (unsigned i = 0; i < src.planes; i++) {
        struct stat st{};
        check(fstat(src.fd[i], &st) == 0 && st.st_size > 0 && st.st_size <= UINT32_MAX &&
                  src.offset[i] < st.st_size,
              "invalid DMA-BUF object size");
        unsigned index = 0;
        while (index < d.num_objects && d.objects[index].fd != src.fd[i])
            index++;
        if (index == d.num_objects) {
            d.objects[index].fd = src.fd[i];
            d.objects[index].size = st.st_size;
            d.objects[index].drm_format_modifier = src.modifier;
            d.num_objects++;
        }
        d.layers[0].object_index[i] = index;
        d.layers[0].offset[i] = src.offset[i];
        d.layers[0].pitch[i] = src.pitch[i];
    }
    VASurfaceAttrib attrs[] = {
        attribute(VASurfaceAttribMemoryType, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2),
        attribute(VASurfaceAttribExternalBufferDescriptor, 0)};
    attrs[1].value.type = VAGenericValueTypePointer;
    attrs[1].value.value.p = &d;
    auto rt = (src.format == DRM_FORMAT_XRGB8888 || src.format == DRM_FORMAT_ARGB8888 ||
               src.format == DRM_FORMAT_XBGR8888 || src.format == DRM_FORMAT_ABGR8888)
                  ? VA_RT_FORMAT_RGB32
                  : VA_RT_FORMAT_RGB32_10;
    ok(vaCreateSurfaces(out.display, rt, d.width, d.height, &out.id, 1, attrs, 2));
}
struct Va final : Encoder {
    Fd fd;
    std::unique_ptr<Vpl> av1;
    VaAv1 amd;
    VADisplay display = nullptr;
    VAConfigID config = VA_INVALID_ID, vpp_config = VA_INVALID_ID;
    VAContextID encoder = VA_INVALID_ID, vpp = VA_INVALID_ID;
    VABufferID coded = VA_INVALID_ID;
    // one converted input, alternating current and previous reconstructions
    VASurfaceID surfaces[3] = {VA_INVALID_SURFACE, VA_INVALID_SURFACE, VA_INVALID_SURFACE};
    Config cfg{};
    unsigned frame = 0, last_rate = 0, ctb = 64;
    ~Va() {
        if (!display)
            return;
        if (coded != VA_INVALID_ID)
            vaDestroyBuffer(display, coded);
        if (encoder != VA_INVALID_ID)
            vaDestroyContext(display, encoder);
        if (vpp != VA_INVALID_ID)
            vaDestroyContext(display, vpp);
        if (config != VA_INVALID_ID)
            vaDestroyConfig(display, config);
        if (vpp_config != VA_INVALID_ID)
            vaDestroyConfig(display, vpp_config);
        if (surfaces[0] != VA_INVALID_SURFACE)
            vaDestroySurfaces(display, surfaces, 3);
        av1.reset();
        vaTerminate(display);
    }
    void open(Config c, const char *path) {
        cfg = c;
        check(c.codec == 1 || c.codec == 2 ||
                  ((c.vendor == 0x8086 || c.vendor == 0x1002) && c.codec == 3),
              "unsupported VA codec");
        check(c.codec != 2 || ((c.width | c.height) & 7) == 0,
              "HEVC driver path requires eight-pixel alignment");
        fd.value = ::open(path, O_RDWR | O_CLOEXEC);
        check(fd.value >= 0, "cannot open DRM render node");
        auto d = vaGetDisplayDRM(fd.value);
        int major, minor;
        check(d, "no VA display");
        ok(vaInitialize(d, &major, &minor));
        display = d;
        if (c.codec == 3 && c.vendor == 0x8086) {
            av1 = std::make_unique<Vpl>();
            av1->open(c, display);
            ok(vaCreateConfig(d, VAProfileNone, VAEntrypointVideoProc, nullptr, 0, &vpp_config));
            ok(vaCreateContext(d, vpp_config, c.width, c.height, VA_PROGRESSIVE, nullptr, 0, &vpp));
            return;
        }
        auto profile = c.codec == 1   ? VAProfileH264High
                       : c.codec == 3 ? VAProfileAV1Profile0
                       : c.ten        ? VAProfileHEVCMain10
                                      : VAProfileHEVCMain;
        unsigned rt = c.ten ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420;
        for (auto entry : {VAEntrypointEncSlice, VAEntrypointEncSliceLP}) {
            VAConfigAttrib caps[] = {{VAConfigAttribRTFormat, 0},
                                     {VAConfigAttribRateControl, 0},
                                     {VAConfigAttribEncPackedHeaders, 0},
                                     {VAConfigAttribEncHEVCBlockSizes, 0},
                                     {VAConfigAttribEncMaxSlices, 0}};
            if (vaGetConfigAttributes(d, profile, entry, caps, 5) != VA_STATUS_SUCCESS ||
                caps[0].value == VA_ATTRIB_NOT_SUPPORTED || !(caps[0].value & rt) ||
                caps[1].value == VA_ATTRIB_NOT_SUPPORTED || !(caps[1].value & VA_RC_CBR))
                continue;
            if (c.rows && caps[4].value != VA_ATTRIB_NOT_SUPPORTED &&
                caps[4].value < (c.height + 16 * c.rows - 1) / (16 * c.rows))
                continue;
            // H.264 and HEVC need driver headers. For AV1 we supply the
            // uncompressed headers and the driver's rate control offsets.
            unsigned packed = VA_ENC_PACKED_HEADER_NONE;
            if (c.codec == 3) {
                packed = VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_PICTURE;
                VAConfigAttrib av[] = {{VAConfigAttribEncAV1, 0},
                                       {VAConfigAttribEncAV1Ext1, 0},
                                       {VAConfigAttribEncAV1Ext2, 0}};
                if (caps[2].value == VA_ATTRIB_NOT_SUPPORTED ||
                    (caps[2].value & packed) != packed ||
                    vaGetConfigAttributes(d, profile, entry, av, 3) != VA_STATUS_SUCCESS ||
                    !amd.select(c, av[0].value, av[1].value, av[2].value))
                    continue;
            }
            caps[0].value = rt;
            caps[1].value = VA_RC_CBR;
            int n = caps[2].value == VA_ATTRIB_NOT_SUPPORTED ? 2 : 3;
            caps[2].value = packed;
            if (vaCreateConfig(d, profile, entry, caps, n, &config) == VA_STATUS_SUCCESS) {
                if (c.codec == 2 && caps[3].value != VA_ATTRIB_NOT_SUPPORTED) {
                    VAConfigAttribValEncHEVCBlockSizes sizes{};
                    sizes.value = caps[3].value;
                    ctb = 8u << sizes.bits.log2_max_coding_tree_block_size_minus3;
                }
                break;
            }
        }
        check(config != VA_INVALID_ID, "no VA CBR encoder for this codec, depth or slice count");
        ok(vaCreateConfig(d, VAProfileNone, VAEntrypointVideoProc, nullptr, 0, &vpp_config));
        auto pixel = attribute(VASurfaceAttribPixelFormat, c.ten ? VA_FOURCC_P010 : VA_FOURCC_NV12);
        ok(vaCreateSurfaces(d, rt, c.width, c.height, surfaces, 3, &pixel, 1));
        ok(vaCreateContext(d, vpp_config, c.width, c.height, VA_PROGRESSIVE, surfaces, 1, &vpp));
        ok(vaCreateContext(d, config, c.width, c.height, VA_PROGRESSIVE, surfaces, 3, &encoder));
        ok(vaCreateBuffer(d, encoder, VAEncCodedBufferType, 4194304, 1, nullptr, &coded));
    }
    void av1_picture(Buffers &b, unsigned rate) {
        if (!frame) {
            VAEncSequenceParameterBufferAV1 seq{};
            auto header = amd.sequence(cfg, rate, seq);
            b.add(VAEncSequenceParameterBufferType, seq);
            b.packed(VAEncPackedHeaderAV1_SPS, header);
        }
        VAEncPictureParameterBufferAV1 picture{};
        auto header = amd.picture(cfg, frame, surfaces, coded, picture);
        b.add(VAEncPictureParameterBufferType, picture);
        b.packed(VAEncPackedHeaderAV1_PPS, header);
        VAEncTileGroupBufferAV1 group{};
        b.add(VAEncSliceParameterBufferType, group);
    }
    void avc(Buffers &b, unsigned rate) {
        auto w = (cfg.width + 15) / 16, h = (cfg.height + 15) / 16;
        if (!frame) {
            VAEncSequenceParameterBufferH264 seq{};
            auto mbps = uint64_t(w) * h * cfg.fps;
            seq.level_idc = mbps <= 245760 && w * h <= 8192 && rate <= 25000000   ? 41
                            : mbps <= 522240 && w * h <= 8704 && rate <= 62500000 ? 42
                            : mbps <= 2073600 && w * h <= 36864                   ? 52
                            : mbps <= 8355840                                     ? 61
                                                                                  : 62;
            seq.intra_period = seq.intra_idr_period = 240;
            seq.ip_period = 1;
            seq.bits_per_second = rate;
            seq.max_num_ref_frames = 1;
            seq.picture_width_in_mbs = w;
            seq.picture_height_in_mbs = h;
            auto &s = seq.seq_fields.bits;
            s.chroma_format_idc = 1;
            s.frame_mbs_only_flag = 1;
            s.direct_8x8_inference_flag = 1;
            s.log2_max_frame_num_minus4 = 4;
            s.log2_max_pic_order_cnt_lsb_minus4 = 5;
            seq.frame_crop_right_offset = (w * 16 - cfg.width) / 2;
            seq.frame_crop_bottom_offset = (h * 16 - cfg.height) / 2;
            seq.frame_cropping_flag = seq.frame_crop_right_offset || seq.frame_crop_bottom_offset;
            seq.vui_parameters_present_flag = 1;
            seq.vui_fields.bits.timing_info_present_flag = 1;
            seq.num_units_in_tick = 1;
            seq.time_scale = 2 * cfg.fps;
            b.add(VAEncSequenceParameterBufferType, seq);
        }
        auto picture = [&](unsigned i) {
            VAPictureH264 p{};
            p.picture_id = surfaces[1 + i % 2];
            p.frame_idx = i;
            p.flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
            p.TopFieldOrderCnt = p.BottomFieldOrderCnt = i * 2;
            return p;
        };
        VAEncPictureParameterBufferH264 pic{};
        VAPictureH264 invalid{};
        invalid.picture_id = VA_INVALID_SURFACE;
        invalid.flags = VA_PICTURE_H264_INVALID;
        pic.CurrPic = picture(frame);
        for (auto &r : pic.ReferenceFrames)
            r = invalid;
        if (frame)
            pic.ReferenceFrames[0] = picture(frame - 1);
        pic.coded_buf = coded;
        pic.frame_num = frame;
        pic.pic_init_qp = 26;
        pic.pic_fields.bits.idr_pic_flag = !frame;
        pic.pic_fields.bits.reference_pic_flag = 1;
        pic.pic_fields.bits.entropy_coding_mode_flag = 1;
        pic.pic_fields.bits.deblocking_filter_control_present_flag = 1;
        b.add(VAEncPictureParameterBufferType, pic);
        for (unsigned row = 0; row < h;) {
            VAEncSliceParameterBufferH264 slice{};
            auto rows = cfg.rows ? std::min(cfg.rows, h - row) : h;
            slice.macroblock_address = row * w;
            slice.num_macroblocks = w * rows;
            slice.slice_type = frame ? 0 : 2;
            slice.pic_order_cnt_lsb = frame * 2;
            for (auto &r : slice.RefPicList0)
                r = invalid;
            for (auto &r : slice.RefPicList1)
                r = invalid;
            if (frame)
                slice.RefPicList0[0] = picture(frame - 1);
            b.add(VAEncSliceParameterBufferType, slice);
            row += rows;
        }
    }
    void hevc(Buffers &b, unsigned rate) {
        if (!frame) {
            VAEncSequenceParameterBufferHEVC seq{};
            seq.general_profile_idc = cfg.ten ? 2 : 1;
            auto luma = uint64_t(cfg.width) * cfg.height * cfg.fps;
            seq.general_level_idc = luma <= 133693440 && rate <= 50000000 ? 123
                                    : luma <= 534773760                   ? 153
                                    : luma <= 1069547520                  ? 156
                                                                          : 186;
            seq.general_tier_flag = rate > 20000000;
            seq.intra_period = seq.intra_idr_period = 240;
            seq.ip_period = 1;
            seq.bits_per_second = rate;
            seq.pic_width_in_luma_samples = cfg.width;
            seq.pic_height_in_luma_samples = cfg.height;
            auto &s = seq.seq_fields.bits;
            s.chroma_format_idc = 1;
            s.bit_depth_luma_minus8 = s.bit_depth_chroma_minus8 = cfg.ten ? 2 : 0;
            s.strong_intra_smoothing_enabled_flag = 1;
            s.amp_enabled_flag = 1;
            seq.log2_diff_max_min_luma_coding_block_size = ctb == 64 ? 3 : ctb == 32 ? 2 : 1;
            seq.log2_diff_max_min_transform_block_size = ctb >= 32 ? 3 : 2;
            seq.vui_parameters_present_flag = 1;
            seq.vui_fields.bits.vui_timing_info_present_flag = 1;
            seq.vui_num_units_in_tick = 1;
            seq.vui_time_scale = cfg.fps;
            b.add(VAEncSequenceParameterBufferType, seq);
        }
        VAPictureHEVC invalid{};
        invalid.picture_id = VA_INVALID_SURFACE;
        invalid.flags = VA_PICTURE_HEVC_INVALID;
        VAEncPictureParameterBufferHEVC pic{};
        pic.decoded_curr_pic.picture_id = surfaces[1 + frame % 2];
        pic.decoded_curr_pic.pic_order_cnt = frame;
        for (auto &r : pic.reference_frames)
            r = invalid;
        if (frame) {
            auto &r = pic.reference_frames[0];
            r.picture_id = surfaces[1 + (frame - 1) % 2];
            r.pic_order_cnt = frame - 1;
            r.flags = VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE;
        }
        pic.coded_buf = coded;
        pic.collocated_ref_pic_index = 0xff;
        pic.pic_init_qp = 26;
        pic.nal_unit_type = frame ? 1 : 19;
        pic.pic_fields.bits.idr_pic_flag = !frame;
        pic.pic_fields.bits.coding_type = frame ? 2 : 1;
        pic.pic_fields.bits.reference_pic_flag = 1;
        b.add(VAEncPictureParameterBufferType, pic);
        VAEncSliceParameterBufferHEVC slice{};
        slice.num_ctu_in_slice = ((cfg.width + ctb - 1) / ctb) * ((cfg.height + ctb - 1) / ctb);
        slice.slice_type = frame ? 1 : 2;
        slice.max_num_merge_cand = 5;
        slice.slice_fields.bits.last_slice_of_pic_flag = 1;
        for (auto &r : slice.ref_pic_list0)
            r = invalid;
        for (auto &r : slice.ref_pic_list1)
            r = invalid;
        slice.ref_pic_list0[0] = pic.reference_frames[0];
        b.add(VAEncSliceParameterBufferType, slice);
    }
    void encode(const Frame &src, bool force, uint32_t rate, Bytes &bytes) override {
        Surface input{display};
        import_frame(src, input);
        VAProcPipelineParameterBuffer params{};
        params.surface = input.id;
        params.output_background_color = 0xff000000;
        params.output_color_standard = VAProcColorStandardBT709;
        params.surface_color_standard = VAProcColorStandardNone;
        params.input_color_properties.color_range = VA_SOURCE_RANGE_FULL;
        params.output_color_properties.color_range = VA_SOURCE_RANGE_REDUCED;
        if (cfg.hdr) {
            params.surface_color_standard = params.output_color_standard =
                VAProcColorStandardExplicit;
            auto &in = params.input_color_properties;
            auto &out = params.output_color_properties;
            in.colour_primaries = out.colour_primaries = 9;
            in.transfer_characteristics = out.transfer_characteristics = 16;
            in.matrix_coefficients = 0;
            out.matrix_coefficients = 9;
        }
        VARectangle visible{0, 0, uint16_t(cfg.width), uint16_t(cfg.height)};
        params.output_region = &visible;
        auto write = [&](VASurfaceID output) {
            Buffers convert(display, vpp);
            convert.add(VAProcPipelineParameterBufferType, params);
            convert.submit(output);
            ok(vaSyncSurface(display, output));
        };
        if (av1) {
            av1->encode(display, force, rate, bytes, write);
            return;
        }
        write(surfaces[0]);
        if (force || frame >= 240)
            frame = 0;
        Buffers b(display, encoder);
        if (!frame || rate != last_rate) {
            VAEncMiscParameterRateControl rc{};
            rc.bits_per_second = rate;
            rc.target_percentage = 100;
            rc.window_size = std::max(1u, 1000 / cfg.fps);
            rc.initial_qp = cfg.codec == 3 ? 100 : 26;
            rc.min_qp = 1;
            b.misc(VAEncMiscParameterTypeRateControl, rc);
            VAEncMiscParameterFrameRate timing{};
            timing.framerate = cfg.fps;
            b.misc(VAEncMiscParameterTypeFrameRate, timing);
            last_rate = rate;
        }
        if (cfg.codec == 1)
            avc(b, rate);
        else if (cfg.codec == 3)
            av1_picture(b, rate);
        else
            hevc(b, rate);
        b.submit(surfaces[0]);
        ok(vaSyncSurface(display, surfaces[0]));
        // Only compressed elementary-stream bytes cross into host memory.
        void *data = nullptr;
        ok(vaMapBuffer(display, coded, &data));
        struct Unlock {
            Va *owner;
            ~Unlock() { vaUnmapBuffer(owner->display, owner->coded); }
        } unlock{this};
        for (auto seg = static_cast<VACodedBufferSegment *>(data); seg;
             seg = static_cast<VACodedBufferSegment *>(seg->next)) {
            check(seg->buf && !seg->bit_offset && seg->size <= 4194304 - bytes.size() &&
                      !(seg->status & (VA_CODED_BUF_STATUS_SLICE_OVERFLOW_MASK |
                                       VA_CODED_BUF_STATUS_FRAME_SIZE_OVERFLOW)),
                  "VA bitstream overflow");
            auto p = static_cast<uint8_t *>(seg->buf);
            bytes.insert(bytes.end(), p, p + seg->size);
        }
        frame++;
    }
};
} // namespace
std::unique_ptr<Encoder> va_encoder(const Config &cfg, const char *path) {
    auto v = std::make_unique<Va>();
    v->open(cfg, path);
    return v;
}

extern "C" bool epq_vpl_available() { return Vpl{}.available(); }
