#pragma once
#include "desktop.hpp"

namespace {
// The three VA sequence descriptors use different units and level IDs.
// Check picture size separately from throughput, including very wide screens.
struct VaLevel {
    unsigned id = 0;
    bool high = false;
    unsigned ceiling = 0;

    static VaLevel choose(const Config &cfg) {
        // ITU-T H.264 Annex A, High profile. Sizes and rates in macroblocks.
        if (cfg.codec == 1) {
            constexpr struct {
                unsigned id, size, per_second, max_kbps;
            } levels[] = {{40, 8192, 245760, 25000},      {41, 8192, 245760, 62500},
                          {42, 8704, 522240, 62500},      {50, 22080, 589824, 168750},
                          {51, 36864, 983040, 300000},    {52, 36864, 2073600, 300000},
                          {60, 139264, 4177920, 300000},  {61, 139264, 8355840, 600000},
                          {62, 139264, 16711680, 1000000}};
            uint64_t w = (cfg.width + 15) / 16, h = (cfg.height + 15) / 16;
            for (auto l : levels) {
                if (l.id < 60 && cfg.fps > 172)
                    continue;
                if (w * h <= l.size && std::max(w * w, h * h) <= l.size * 8 &&
                    w * h * cfg.fps <= l.per_second && cfg.bitrate <= l.max_kbps * 1000)
                    return {l.id, false, l.max_kbps * 1000};
            }
            return {};
        }
        struct Limits {
            unsigned id, area, per_second, main_mbps, high_mbps;
            unsigned max_height = 0;
        };
        // ITU-T H.265 Annex A, Main and Main 10. Luma samples and samples/s.
        constexpr Limits hevc[] = {
            {120, 2228224, 66846720, 12, 30},      {123, 2228224, 133693440, 20, 50},
            {150, 8912896, 267386880, 25, 100},    {153, 8912896, 534773760, 40, 160},
            {156, 8912896, 1069547520, 60, 240},   {180, 35651584, 1069547520, 60, 240},
            {183, 35651584, 2139095040, 120, 480}, {186, 35651584, 4278190080u, 240, 800}};
        // AV1 Annex A, Main. One displayed frame per decoded frame. The
        // single VA tile already restricts width to 4096 (below all MaxHSize).
        constexpr Limits av1[] = {{8, 2359296, 70778880, 12, 30, 3456},
                                  {9, 2359296, 141557760, 20, 50, 3456},
                                  {12, 8912896, 267386880, 30, 100, 4352},
                                  {13, 8912896, 534773760, 40, 160, 4352},
                                  {14, 8912896, 1069547520, 60, 240, 4352},
                                  {16, 35651584, 1069547520, 60, 240, 8704},
                                  {17, 35651584, 2139095040, 100, 480, 8704},
                                  {18, 35651584, 4278190080u, 160, 800, 8704}};
        uint64_t w = cfg.width, h = cfg.height;
        if (cfg.codec != 2 && cfg.codec != 3)
            return {};
        for (auto l : cfg.codec == 2 ? hevc : av1) {
            if (l.max_height ? h > l.max_height : std::max(w * w, h * h) > l.area * 8)
                continue;
            if (w * h <= l.area && w * h * cfg.fps <= l.per_second &&
                cfg.bitrate <= l.high_mbps * 1000000) {
                bool high = cfg.bitrate > l.main_mbps * 1000000;
                return {l.id, high, (high ? l.high_mbps : l.main_mbps) * 1000000};
            }
        }
        return {};
    }

    // Congestion changes within the signalled level need no new sequence.
    // A larger live user request can cross either a level or a tier boundary.
    bool raise(Config cfg, unsigned rate) {
        if (rate <= ceiling)
            return false;
        cfg.bitrate = rate;
        auto next = choose(cfg);
        check(next.id, "bitrate exceeds VA sequence level limits");
        *this = next;
        return true;
    }
};
} // namespace
