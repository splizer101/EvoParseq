#pragma once
#include "desktop.hpp"
#include <spa/buffer/buffer.h>
#include <spa/buffer/meta.h>
#include <spa/param/video/format-utils.h>

namespace {
// PipeWire SPA ABI IDs from spa/param/video/color.h. Older headers lack
// the enum names but parse the same numeric IDs in format properties.
constexpr unsigned pq = 14, hlg = 15;
inline bool ten_bit(spa_video_format f) {
    return f == SPA_VIDEO_FORMAT_xRGB_210LE || f == SPA_VIDEO_FORMAT_xBGR_210LE ||
           f == SPA_VIDEO_FORMAT_ARGB_210LE || f == SPA_VIDEO_FORMAT_ABGR_210LE;
}
struct PixelFormat {
    spa_video_format spa;
    unsigned drm;
};
constexpr PixelFormat pixels[] = {
    {SPA_VIDEO_FORMAT_BGRx, DRM_FORMAT_XRGB8888},
    {SPA_VIDEO_FORMAT_BGRA, DRM_FORMAT_ARGB8888},
    {SPA_VIDEO_FORMAT_RGBx, DRM_FORMAT_XBGR8888},
    {SPA_VIDEO_FORMAT_RGBA, DRM_FORMAT_ABGR8888},
    {SPA_VIDEO_FORMAT_xRGB_210LE, DRM_FORMAT_XRGB2101010},
    {SPA_VIDEO_FORMAT_xBGR_210LE, DRM_FORMAT_XBGR2101010},
    {SPA_VIDEO_FORMAT_ARGB_210LE, DRM_FORMAT_ARGB2101010},
    {SPA_VIDEO_FORMAT_ABGR_210LE, DRM_FORMAT_ABGR2101010},
};
// Advertise a separate format per fourcc. Modifiers suitable for a particular
// layout may be invalid for a different layout on the same graphics device.
struct DmaFormats {
    alignas(8) uint8_t storage[32768];
    std::array<const spa_pod *, std::size(pixels)> params{};
    unsigned count = 0;
    DmaFormats(const Encoder &encoder, unsigned fps) {
        spa_pod_builder b = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
        spa_rectangle min{1, 1}, def{1920, 1080}, max{16384, 16384};
        spa_fraction rate{fps, 1}, low{0, 1}, high{240, 1};
        for (auto pixel : pixels) {
            if (encoder.require_pq && !ten_bit(pixel.spa))
                continue;
            const auto mods = encoder.modifiers(pixel.drm);
            check(!mods.empty(), "no importable DRM modifier");
            spa_pod_frame object, choice;
            spa_pod_builder_push_object(&b, &object, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
            spa_pod_builder_add(
                &b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
                SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format, SPA_POD_Id(pixel.spa),
                SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&def, &min, &max),
                SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&rate, &low, &high), 0);
            if (encoder.require_pq) {
                auto required = [&](uint32_t key, uint32_t value) {
                    spa_pod_builder_prop(&b, key, SPA_POD_PROP_FLAG_MANDATORY);
                    spa_pod_builder_id(&b, value);
                };
                required(SPA_FORMAT_VIDEO_transferFunction, pq);
                required(SPA_FORMAT_VIDEO_colorPrimaries, SPA_VIDEO_COLOR_PRIMARIES_BT2020);
                required(SPA_FORMAT_VIDEO_colorRange, SPA_VIDEO_COLOR_RANGE_0_255);
                required(SPA_FORMAT_VIDEO_colorMatrix, SPA_VIDEO_COLOR_MATRIX_RGB);
            }
            auto flags = SPA_POD_PROP_FLAG_MANDATORY;
            if (mods.size() > 1)
                flags |= SPA_POD_PROP_FLAG_DONT_FIXATE;
            spa_pod_builder_prop(&b, SPA_FORMAT_VIDEO_modifier, flags);
            spa_pod_builder_push_choice(&b, &choice, SPA_CHOICE_Enum, 0);
            spa_pod_builder_long(&b, mods.front());
            for (auto m : mods)
                spa_pod_builder_long(&b, m);
            spa_pod_builder_pop(&b, &choice);
            auto p = static_cast<spa_pod *>(spa_pod_builder_pop(&b, &object));
            check(p, "PipeWire format exceeds bounds");
            params[count++] = p;
        }
    }
};
inline bool dma_frame(spa_buffer &b, const spa_video_info_raw &info, Frame &out) {
    if (auto header = static_cast<const spa_meta_header *>(
            spa_buffer_find_meta_data(&b, SPA_META_Header, sizeof(spa_meta_header)))) {
        if (header->flags & (SPA_META_HEADER_FLAG_CORRUPTED | SPA_META_HEADER_FLAG_GAP))
            return false;
    }
    check(b.n_datas && b.n_datas <= 4, "invalid PipeWire plane count");
    out.width = info.size.width;
    out.height = info.size.height;
    if (auto crop = static_cast<const spa_meta_region *>(
            spa_buffer_find_meta_data(&b, SPA_META_VideoCrop, sizeof(spa_meta_region)))) {
        const auto &r = crop->region;
        check(!r.position.x && !r.position.y && r.size.width == out.width &&
                  r.size.height == out.height,
              "cropped PipeWire buffer cannot be shared");
    }
    if (auto transform = static_cast<const spa_meta_videotransform *>(spa_buffer_find_meta_data(
            &b, SPA_META_VideoTransform, sizeof(spa_meta_videotransform)))) {
        check(transform->transform == SPA_META_TRANSFORMATION_None,
              "transformed PipeWire buffer cannot be shared");
    }

    auto pixel = std::find_if(std::begin(pixels), std::end(pixels),
                              [&](PixelFormat f) { return info.format == f.spa; });
    check(pixel != std::end(pixels), "unsupported PipeWire pixel format");
    out.hdr = static_cast<unsigned>(info.transfer_function) == pq;
    check(static_cast<unsigned>(info.transfer_function) != hlg, "HLG capture is unsupported");
    if (out.hdr) {
        check(ten_bit(info.format) && info.color_primaries == SPA_VIDEO_COLOR_PRIMARIES_BT2020 &&
                  info.color_range == SPA_VIDEO_COLOR_RANGE_0_255 &&
                  info.color_matrix == SPA_VIDEO_COLOR_MATRIX_RGB,
              "HDR requires full-range 10-bit BT.2020 PQ RGB");
    }
    out.format = pixel->drm;
    out.modifier = info.modifier;
    out.planes = b.n_datas;
    for (unsigned i = 0; i < b.n_datas; i++) {
        auto &d = b.datas[i];
        check(d.type == SPA_DATA_DmaBuf && d.fd >= 0 && d.fd <= INT32_MAX && d.chunk,
              "no DMA-BUF plane");
        // PipeWire permits zero size and maxsize. For graphical imports the
        // driver derives the plane extent from the FD, layout and dimensions.
        if (d.chunk->flags & (SPA_CHUNK_FLAG_CORRUPTED | SPA_CHUNK_FLAG_EMPTY))
            return false;
        check(d.chunk->stride > 0 && d.chunk->offset <= UINT32_MAX - d.mapoffset,
              "invalid DMA-BUF stride or offset");
        out.fd[i] = d.fd;
        out.pitch[i] = d.chunk->stride;
        out.offset[i] = d.mapoffset + d.chunk->offset;
    }
    return true;
}
// Cursor metadata is independent of desktop DMA-BUF storage. A compositor
// can send new positions without sending another bitmap or video frame.
struct PortalCursor {
    static constexpr int capacity =
        sizeof(spa_meta_cursor) + sizeof(spa_meta_bitmap) + 256 * 256 * 4;
    std::array<uint32_t, 256 * 256> pixels{};
    Cursor value{};
    void update(spa_buffer &buffer) {
        auto meta = spa_buffer_find_meta(&buffer, SPA_META_Cursor);
        if (!meta || !meta->data || meta->size < sizeof(spa_meta_cursor))
            return;
        const auto *data = static_cast<const uint8_t *>(meta->data);
        spa_meta_cursor cursor{};
        memcpy(&cursor, data, sizeof(cursor));
        if (!cursor.id)
            return;
        value.x = cursor.position.x;
        value.y = cursor.position.y;
        auto offset = cursor.bitmap_offset;
        if (offset < sizeof(cursor) || offset > meta->size ||
            meta->size - offset < sizeof(spa_meta_bitmap))
            return;
        spa_meta_bitmap image{};
        memcpy(&image, data + offset, sizeof(image));
        if (!image.format)
            return;
        if (!image.offset) {
            pixels[0] = 0;
            value = {value.x, value.y, 1, 1, 0, 0, value.serial + 1, pixels.data()};
            return;
        }
        auto w = image.size.width, h = image.size.height;
        auto hot = cursor.hotspot;
        if ((image.format != SPA_VIDEO_FORMAT_BGRA && image.format != SPA_VIDEO_FORMAT_RGBA) ||
            !w || w > 256 || !h || h > 256 || unsigned(hot.x) >= w || unsigned(hot.y) >= h ||
            image.offset < sizeof(image) || image.stride < int(w * 4) ||
            uint64_t(offset) + image.offset + uint64_t(h - 1) * image.stride + w * 4 > meta->size)
            return;
        auto first = data + offset + image.offset;
        for (unsigned y = 0; y < h; ++y) {
            auto p = first + size_t(y) * image.stride;
            for (unsigned x = 0; x < w; ++x, p += 4) {
                unsigned b = image.format == SPA_VIDEO_FORMAT_BGRA ? 0 : 2;
                pixels[y * w + x] =
                    uint32_t(p[3]) << 24 | uint32_t(p[2 - b]) << 16 | uint32_t(p[1]) << 8 | p[b];
            }
        }
        value = {value.x,          value.y,      w, h, unsigned(hot.x), unsigned(hot.y),
                 value.serial + 1, pixels.data()};
    }
    Cursor get(spa_rectangle frame, int width, int height) const {
        Cursor result = value;
        if (frame.width && frame.height && width > 0 && height > 0) {
            auto scale = [](int x, int length, uint32_t source) {
                return int(std::clamp<int64_t>(int64_t(x) * length / source, INT32_MIN, INT32_MAX));
            };
            result.x = scale(value.x, width, frame.width);
            result.y = scale(value.y, height, frame.height);
        }
        return result;
    }
};
} // namespace
