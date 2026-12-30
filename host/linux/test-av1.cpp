// Independent syntax check. The test parser is not linked into either product.
#define GST_USE_UNSTABLE_API
#include "../../crates/evoparseq-core/src/linux_host/native/av1.hpp"
#include <cassert>
#include <gst/codecparsers/gstav1parser.h>
static void test(Config c, unsigned filter, unsigned tx) {
    VaAv1 av;
    VAConfigAttribValEncAV1Ext1 first{};
    VAConfigAttribValEncAV1Ext2 second{};
    first.bits.interpolation_filter = filter;
    second.bits.tx_mode_support = tx;
    second.bits.obu_size_bytes_minus1 = 3;
    assert(!av.select(c, VA_ATTRIB_NOT_SUPPORTED, first.value, second.value));
    assert(av.select(c, 0, first.value, second.value));
    auto parser = gst_av1_parser_new();
    gst_av1_parser_reset(parser, false);
    auto identify = [&](const Bytes &data) {
        GstAV1OBU obu{};
        guint32 consumed = 0;
        assert(gst_av1_parser_identify_one_obu(parser, data.data(), data.size(), &obu, &consumed) ==
               GST_AV1_PARSER_OK);
        assert(consumed == data.size());
        return obu;
    };
    VAEncSequenceParameterBufferAV1 seq{};
    auto s = av.sequence(c, c.bitrate, VaLevel::choose(c), seq);
    auto sequence = identify(s.data);
    GstAV1SequenceHeaderOBU header{};
    assert(gst_av1_parser_parse_sequence_header_obu(parser, &sequence, &header) ==
           GST_AV1_PARSER_OK);
    assert(unsigned(header.max_frame_width_minus_1 + 1) == c.width);
    assert(unsigned(header.max_frame_height_minus_1 + 1) == c.height);
    assert(header.operating_points[0].seq_level_idx == seq.seq_level_idx);
    assert(header.operating_points[0].seq_tier == seq.seq_tier);
    assert(header.color_config.high_bitdepth == bool(c.ten));
    assert(header.color_config.transfer_characteristics == (c.hdr ? 16 : 1));
    assert(header.color_config.color_primaries == (c.hdr ? 9 : 1));
    assert(header.color_config.matrix_coefficients == (c.hdr ? 9 : 1));
    VASurfaceID surfaces[]{1, 2, 3};
    for (unsigned frame : {0, 1, 2, 0, 1}) {
        VAEncPictureParameterBufferAV1 pic{};
        auto data = av.picture(c, frame, surfaces, 17, pic);
        // A synthetic tile byte exercises the boundary without any video decoding.
        data.data.push_back(0x80);
        data.finish();
        auto obu = identify(data.data);
        GstAV1FrameOBU unit{};
        assert(gst_av1_parser_parse_frame_obu(parser, &obu, &unit) == GST_AV1_PARSER_OK);
        auto &f = unit.frame_header;
        assert(f.frame_width == c.width && f.frame_height == c.height && f.show_frame);
        assert(f.order_hint == frame && unsigned(f.frame_type) == unsigned(frame != 0));
        assert(f.primary_ref_frame == pic.primary_ref_frame &&
               f.refresh_frame_flags == pic.refresh_frame_flags);
        assert(f.quantization_params.base_q_idx == pic.base_qindex);
        assert(f.tx_mode_select == (tx == 4));
        assert(pic.size_in_bits_frame_hdr_obu == data.bits &&
               pic.bit_offset_qindex < pic.bit_offset_loopfilter_params);
        assert(pic.bit_offset_cdef_params + pic.size_in_bits_cdef_params < data.bits);
        assert(pic.reference_frames[0] ==
               (frame ? surfaces[1 + (frame - 1) % 2] : VA_INVALID_SURFACE));
        assert(gst_av1_parser_reference_frame_update(parser, &f) == GST_AV1_PARSER_OK);
    }
    gst_av1_parser_free(parser);
}
int main() {
    gst_init(nullptr, nullptr);
    for (unsigned hdr : {0, 1}) {
        Config c{1920, 1080, 60, 20000000, 3, hdr, hdr, 0, 0, 0, 0x1002};
        test(c, 16, 4);
        c.bitrate = 50000000;
        test(c, 16, 4);
        c.bitrate = 20000000;
        c.width = 3840;
        c.height = 2160;
        c.ten = 1;
        test(c, 1, 2);
        c.width = c.height = 64;
        test(c, 1, 4);
    }
}
