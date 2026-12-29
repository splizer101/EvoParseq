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
}
