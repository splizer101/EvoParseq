#pragma once
#include "desktop.hpp"
#include <va/va.h>
#include <va/va_enc_av1.h>

// AV1 Main, low-overhead OBU syntax (AV1 sections 5.5 and 5.9). The encoder
// owns the entropy-coded tile. The host supplies the header and VA bit offsets
// so the driver's rate controller can update Q, filters and the final OBU size.
namespace {
struct Av1Obu {
    Bytes data;
    unsigned bits = 0;
    unsigned size_bytes;
    Av1Obu(unsigned type, unsigned size) : size_bytes(size) {
        check(size > 0 && size <= 4, "invalid AV1 size field");
        put((type << 3) | 2, 8);
        put(0, size * 8);
    }
    void put(uint32_t value, unsigned n = 1) {
        while (n) {
            if (bits % 8 == 0)
                data.push_back(0);
            data.back() |= ((value >> --n) & 1u) << (7 - bits % 8);
            ++bits;
        }
    }
    void finish() {
        auto size = data.size() - size_bytes - 1;
        for (unsigned i = 1; i <= size_bytes; i++) {
            data[i] = (size & 127) | (i == size_bytes ? 0 : 128);
            size >>= 7;
        }
        check(!size, "AV1 OBU size overflow");
    }
};
struct VaAv1 {
    unsigned size_bytes = 0, tx = 0, filter = 0, level = 0, tier = 0;
    bool select(const Config &cfg, uint32_t features, uint32_t first, uint32_t second) {
        if (features == VA_ATTRIB_NOT_SUPPORTED || first == VA_ATTRIB_NOT_SUPPORTED ||
            second == VA_ATTRIB_NOT_SUPPORTED)
            return false;
        VAConfigAttribValEncAV1Ext1 ext1{};
        VAConfigAttribValEncAV1Ext2 ext2{};
        ext1.value = first;
        ext2.value = second;
        // One uniform tile with 64x64 superblocks and a single LAST reference.
        auto cols = (cfg.width + 63) / 64, rows = (cfg.height + 63) / 64;
        if (cols > 64 || cols * rows > 64 * 36 || !(ext2.bits.tx_mode_support & 6) ||
            !(ext1.bits.interpolation_filter & 17))
            return false;
        VAConfigAttribValEncAV1 caps{};
        caps.value = features;
        if (caps.bits.support_128x128_superblock == VA_FEATURE_REQUIRED)
            return false;
        filter = ext1.bits.interpolation_filter & 16 ? 4 : 0;
        tx = ext2.bits.tx_mode_support & 4 ? 2 : 1;
        size_bytes = ext2.bits.obu_size_bytes_minus1 + 1;
        if (size_bytes < 4)
            return false;
        // Annex A. Hold the sequence level constant across rate changes.
        struct Limits {
            unsigned index, area, height, main_mbps, high_mbps;
            uint64_t samples;
        };
        constexpr Limits limits[] = {
            {8, 2359296, 3456, 12, 30, 70778880},       {9, 2359296, 3456, 20, 50, 141557760},
            {12, 8912896, 4352, 30, 100, 267386880},    {13, 8912896, 4352, 40, 160, 534773760},
            {14, 8912896, 4352, 60, 240, 1069547520},   {16, 35651584, 8704, 60, 240, 1069547520},
            {17, 35651584, 8704, 100, 480, 2139095040}, {18, 35651584, 8704, 160, 800, 4278190080}};
        uint64_t area = uint64_t(cfg.width) * cfg.height;
        for (auto cap : limits) {
            if (area <= cap.area && cfg.height <= cap.height && area * cfg.fps <= cap.samples &&
                cfg.bitrate <= cap.high_mbps * 1000000) {
                level = cap.index;
                tier = cfg.bitrate > cap.main_mbps * 1000000;
                return true;
            }
        }
        return false;
    }
    Av1Obu sequence(const Config &cfg, unsigned rate, VAEncSequenceParameterBufferAV1 &seq) const {
        seq.seq_level_idx = level;
        seq.seq_tier = tier;
        seq.intra_period = 240;
        seq.ip_period = 1;
        seq.bits_per_second = rate;
        auto &s = seq.seq_fields.bits;
        s.bit_depth_minus8 = cfg.ten ? 2 : 0;
        s.subsampling_x = s.subsampling_y = 1;
        s.enable_order_hint = s.enable_cdef = 1;
        seq.order_hint_bits_minus_1 = 7;
        Av1Obu b(1, 1);
        b.put(0, 5); // Main, video, full sequence header
        b.put(0, 7); // no timing or initial delay, one operating point
        b.put(0, 12);
        b.put(level, 5);
        b.put(tier);
        b.put(15, 4);
        b.put(15, 4);
        b.put(cfg.width - 1, 16);
        b.put(cfg.height - 1, 16);
        b.put(0, 8); // frame IDs through enable_dual_filter
        b.put(s.enable_order_hint);
        b.put(0, 4); // joint compound, ref MVs and screen content tools disabled
        b.put(seq.order_hint_bits_minus_1, 3);
        b.put(0);
        b.put(s.enable_cdef);
        b.put(0);
        b.put(cfg.ten);
        b.put(0); // monochrome
        b.put(1); // color description
        b.put(cfg.hdr ? 9 : 1, 8);
        b.put(cfg.hdr ? 16 : 1, 8);
        b.put(cfg.hdr ? 9 : 1, 8);
        b.put(0, 5); // limited range, unknown chroma position, shared UV, no grain
        b.put(1);    // trailing one, zero fill
        b.finish();
        return b;
    }
    Av1Obu picture(const Config &cfg, unsigned index, const VASurfaceID *surfaces, VABufferID coded,
                   VAEncPictureParameterBufferAV1 &p) const {
        const bool inter = index != 0;
        p.frame_width_minus_1 = cfg.width - 1;
        p.frame_height_minus_1 = cfg.height - 1;
        p.reconstructed_frame = surfaces[1 + index % 2];
        p.coded_buf = coded;
        std::fill(std::begin(p.reference_frames), std::end(p.reference_frames), VA_INVALID_SURFACE);
        if (inter) {
            p.reference_frames[0] = surfaces[1 + (index - 1) % 2];
            p.ref_frame_ctrl_l0.fields.search_idx0 = 1;
        }
        p.primary_ref_frame = inter ? 0 : 7;
        p.order_hint = index;
        p.refresh_frame_flags = inter ? 1 : 255;
        auto &f = p.picture_flags.bits;
        f.frame_type = inter;
        f.error_resilient_mode = !inter;
        f.enable_frame_obu = 1;
        p.seg_id_block_size = 2;
        p.filter_level[0] = p.filter_level[1] = 12;
        p.filter_level_u = p.filter_level_v = 6;
        p.superres_scale_denominator = 8;
        p.interpolation_filter = filter;
        p.base_qindex = 100;
        p.min_base_qindex = 1;
        p.max_base_qindex = 255;
        p.mode_control_flags.bits.tx_mode = tx;
        p.tile_cols = p.tile_rows = 1;
        p.cdef_y_strengths[0] = 4;
        p.cdef_uv_strengths[0] = 4;
        p.tile_group_obu_hdr_info.bits.obu_has_size_field = 1;
        Av1Obu b(6, size_bytes);
        p.byte_offset_frame_hdr_obu_size = 1;
        b.put(0); // show_existing_frame
        b.put(f.frame_type, 2);
        b.put(1); // show_frame
        if (inter)
            b.put(f.error_resilient_mode);
        b.put(0, 2); // CDF updates allowed, no size override
        b.put(p.order_hint, 8);
        if (inter) {
            b.put(p.primary_ref_frame, 3);
            b.put(p.refresh_frame_flags, 8);
            b.put(0); // full reference indices, all LAST
            b.put(0, 21);
        }
        b.put(0); // render size = coded size
        if (inter) {
            b.put(0); // integer or quarter-pixel MVs
            b.put(filter == 4);
            if (filter != 4)
                b.put(filter, 2);
            b.put(0); // fixed motion mode
        }
        b.put(0); // update frame-end CDF
        b.put(1); // uniform tile spacing
        if (cfg.width > 64)
            b.put(0);
        if (cfg.height > 64)
            b.put(0);
        p.bit_offset_qindex = b.bits;
        b.put(p.base_qindex, 8);
        b.put(0, 4); // three absent quantizer deltas and no quantization matrix
        b.put(0);    // segmentation disabled
        b.put(0);    // delta_q_present
        p.bit_offset_loopfilter_params = b.bits;
        for (auto value : p.filter_level)
            b.put(value, 6);
        b.put(p.filter_level_u, 6);
        b.put(p.filter_level_v, 6);
        b.put(0, 4);
        p.bit_offset_cdef_params = b.bits;
        b.put(0, 4);
        b.put(p.cdef_y_strengths[0], 6);
        b.put(p.cdef_uv_strengths[0], 6);
        p.size_in_bits_cdef_params = b.bits - p.bit_offset_cdef_params;
        b.put(tx == 2);
        if (inter)
            b.put(0); // single reference
        b.put(0);     // reduced_tx_set
        if (inter)
            b.put(0, 7); // identity global motion
        p.size_in_bits_frame_hdr_obu = b.bits;
        b.finish();
        return b;
    }
};
} // namespace
