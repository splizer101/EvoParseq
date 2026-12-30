// Synthetic descriptors exercise negotiation and validation, without mapping a frame.
#include "../../crates/evoparseq-core/src/linux_host/native/pipewire_frame.hpp"
#include <cassert>

struct Importer final : Encoder {
    void encode(const Frame &, bool, uint32_t, Bytes &) override { std::abort(); }
    std::vector<uint64_t> modifiers(uint32_t format) const override {
        if (format == DRM_FORMAT_XBGR2101010)
            return {DRM_FORMAT_MOD_INVALID};
        return Encoder::modifiers(format);
    }
};
int main() {
    DmaFormats formats(Importer{}, 60);
    spa_video_info_raw info{};
    spa_buffer buffer{};
    spa_data data{};
    spa_chunk chunk{};
    data.type = SPA_DATA_DmaBuf;
    data.fd = 42;
    data.chunk = &chunk;
    data.mapoffset = 4096;
    chunk.offset = 32;
    chunk.stride = 256;
    buffer.datas = &data;
    buffer.n_datas = 1;
    Frame frame;
    unsigned index = 0;
    for (auto pixel : pixels) {
        auto param = formats.params[index++];
        auto prop = spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_modifier);
        assert(prop && (prop->flags & SPA_POD_PROP_FLAG_MANDATORY));
        bool only_implicit = pixel.drm == DRM_FORMAT_XBGR2101010;
        assert(bool(prop->flags & SPA_POD_PROP_FLAG_DONT_FIXATE) == !only_implicit);
        assert(SPA_POD_CHOICE_N_VALUES(&prop->value) == (only_implicit ? 2u : 3u));
        uint32_t format = 0;
        auto field = spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_format);
        assert(field && spa_pod_get_id(&field->value, &format) == 0 && format == pixel.spa);
        info.format = pixel.spa;
        info.size = {64, 48};
        assert(!chunk.size && !data.maxsize && dma_frame(buffer, info, frame));
        assert(frame.width == 64 && frame.height == 48 && frame.format == pixel.drm);
        assert(frame.planes == 1 && frame.pitch[0] == 256 && frame.fd[0] == 42 &&
               frame.offset[0] == 4128);
    }
    for (auto flag : {SPA_CHUNK_FLAG_CORRUPTED, SPA_CHUNK_FLAG_EMPTY}) {
        chunk.flags = flag;
        assert(!dma_frame(buffer, info, frame));
    }
    chunk.flags = 0;
    auto rejected = [&] {
        try {
            dma_frame(buffer, info, frame);
            return false;
        } catch (const std::runtime_error &) {
            return true;
        }
    };
    Importer importer;
    importer.require_pq = true;
    DmaFormats hdr(importer, 60);
    assert(hdr.count == 4 && formats.count == 8);
    for (unsigned i = 0; i < hdr.count; i++) {
        auto param = hdr.params[i];
        auto transfer = spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_transferFunction);
        assert(transfer && (transfer->flags & SPA_POD_PROP_FLAG_MANDATORY));
        spa_video_info_raw color{};
        assert(spa_format_video_raw_parse(param, &color) >= 0);
        assert(ten_bit(color.format) && static_cast<unsigned>(color.transfer_function) == 14);
        color.size = info.size;
        assert(dma_frame(buffer, color, frame) && frame.hdr);
    }
    info.transfer_function = static_cast<spa_video_transfer_function>(pq);
    assert(rejected());
    info.color_primaries = SPA_VIDEO_COLOR_PRIMARIES_BT2020;
    info.color_matrix = SPA_VIDEO_COLOR_MATRIX_RGB;
    info.color_range = SPA_VIDEO_COLOR_RANGE_0_255;
    assert(dma_frame(buffer, info, frame) && frame.hdr);
    info.format = SPA_VIDEO_FORMAT_BGRA;
    assert(rejected());
    info.transfer_function = static_cast<spa_video_transfer_function>(hlg);
    assert(rejected());
    info.transfer_function = SPA_VIDEO_TRANSFER_BT709;
    assert(dma_frame(buffer, info, frame) && !frame.hdr);
    data.type = SPA_DATA_MemFd;
    assert(rejected());
    data.type = SPA_DATA_DmaBuf;
    chunk.offset = UINT32_MAX;
    assert(rejected());
    chunk.offset = 0;
    spa_meta_region crop{};
    crop.region.size = info.size;
    spa_meta meta{SPA_META_VideoCrop, sizeof(crop), &crop};
    buffer.metas = &meta;
    buffer.n_metas = 1;
    assert(dma_frame(buffer, info, frame));
    crop.region.size.width--;
    assert(rejected());
    spa_meta_videotransform orientation{};
    orientation.transform = SPA_META_TRANSFORMATION_90;
    meta = {SPA_META_VideoTransform, sizeof(orientation), &orientation};
    assert(rejected());
    spa_meta_header header{};
    header.flags = SPA_META_HEADER_FLAG_CORRUPTED;
    meta = {SPA_META_Header, sizeof(header), &header};
    assert(!dma_frame(buffer, info, frame));
    struct {
        spa_meta_cursor cursor{};
        spa_meta_bitmap bitmap{};
        uint8_t pixels[12]{0x11, 0x22, 0x33, 0xff, 0, 0, 0, 0, 1, 2, 3, 0xff};
    } message;
    auto &c = message.cursor;
    auto &bitmap = message.bitmap;
    meta = {SPA_META_Cursor, sizeof(message), &message};
    PortalCursor pointer;
    pointer.update(buffer);
    assert(!pointer.value.argb);
    c.id = 1;
    c.position = {24, 18};
    c.hotspot = {0, 1};
    c.bitmap_offset = sizeof(c);
    bitmap = {SPA_VIDEO_FORMAT_RGBA, {1, 2}, 8, sizeof(bitmap)};
    pointer.update(buffer);
    auto shape = pointer.get({1920, 1080}, 1280, 720);
    assert(shape.x == 16 && shape.y == 12 && shape.hot_y == 1);
    assert(shape.argb[0] == 0xff112233 && shape.argb[1] == 0xff010203);
    c.bitmap_offset = 0;
    c.position.x = 90;
    pointer.update(buffer);
    assert(pointer.value.serial == shape.serial && pointer.value.x == 90);
    c.bitmap_offset = UINT32_MAX;
    pointer.update(buffer);
    c.bitmap_offset = sizeof(c);
    bitmap.offset = UINT32_MAX;
    pointer.update(buffer);
    bitmap.offset = sizeof(bitmap);
    bitmap.stride = -8;
    pointer.update(buffer);
    bitmap.stride = 8;
    c.hotspot.y = 2;
    pointer.update(buffer);
    assert(pointer.value.serial == shape.serial);
    c.hotspot.y = 1;
    bitmap.format = SPA_VIDEO_FORMAT_BGRA;
    pointer.update(buffer);
    assert(pointer.value.argb[0] == 0xff332211);
    bitmap.offset = 0;
    pointer.update(buffer);
    assert(pointer.value.argb[0] == 0 && pointer.value.width == 1);
}
