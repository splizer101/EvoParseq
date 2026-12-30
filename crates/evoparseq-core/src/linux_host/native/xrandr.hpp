#pragma once
#include "desktop.hpp"
#include <cstdio>
#include <xcb/randr.h>
#include <xcb/xcbext.h>

namespace {
template <class T> auto reply(T *p) { return std::unique_ptr<T, decltype(&free)>(p, free); }
struct Display {
    int screen = 0;
    xcb_connection_t *conn = xcb_connect(nullptr, &screen);
    xcb_screen_t *root = nullptr;
    ~Display() {
        if (conn)
            xcb_disconnect(conn);
    }
    void open() {
        check(conn && !xcb_connection_has_error(conn), "cannot connect to DISPLAY");
        auto it = xcb_setup_roots_iterator(xcb_get_setup(conn));
        while (screen-- > 0 && it.rem)
            xcb_screen_next(&it);
        check(it.rem, "no X screen");
        root = it.data;
    }
    void checked(xcb_void_cookie_t cookie) {
        auto error = reply(xcb_request_check(conn, cookie));
        if (error)
            throw std::runtime_error("X11 error " + std::to_string(error->error_code) +
                                     " on request " + std::to_string(error->major_code) + "." +
                                     std::to_string(error->minor_code));
        check(!xcb_connection_has_error(conn), "X connection lost");
    }
};
// Keep the read/modify/verify sequence atomic with respect to other X clients.
// There are no driver imports, waits for frames or user callbacks in a grab.
struct ServerLock {
    Display &d;
    explicit ServerLock(Display &display) : d(display) {
        d.checked(xcb_grab_server_checked(d.conn));
    }
    ~ServerLock() {
        xcb_ungrab_server(d.conn);
        xcb_flush(d.conn);
    }
};
struct Extent {
    unsigned w, h;
    bool operator==(Extent other) const { return w == other.w && h == other.h; }
    Extent combined(Extent other) const { return {std::max(w, other.w), std::max(h, other.h)}; }
};
inline bool matches_timing(const xcb_randr_mode_info_t &mode, Config c) {
    if (mode.width != c.width || mode.height != c.height || !mode.htotal || !mode.vtotal ||
        mode.mode_flags & (XCB_RANDR_MODE_FLAG_INTERLACE | XCB_RANDR_MODE_FLAG_DOUBLE_SCAN |
                           XCB_RANDR_MODE_FLAG_DOUBLE_CLOCK | XCB_RANDR_MODE_FLAG_HALVE_CLOCK))
        return false;
    uint64_t clocks = uint64_t(mode.htotal) * mode.vtotal;
    return (mode.dot_clock + clocks / 2) / clocks == c.fps;
}
struct RandrLayout {
    Display &d;
    Extent original{}, applied{};
    xcb_randr_monitor_info_t added{};
    xcb_randr_output_t output{};
    xcb_randr_crtc_t crtc{};
    xcb_randr_mode_t old_mode{}, applied_mode{};
    bool resized = false;
    explicit RandrLayout(Display &d) : d(d) {}
    auto monitors(bool active) const {
        auto list = reply(xcb_randr_get_monitors_reply(
            d.conn, xcb_randr_get_monitors(d.conn, d.root->root, active), nullptr));
        check(bool(list), "cannot list RandR monitors");
        return list;
    }
    Extent size() const {
        auto g =
            reply(xcb_get_geometry_reply(d.conn, xcb_get_geometry(d.conn, d.root->root), nullptr));
        check(bool(g), "cannot read the X11 root window");
        return {g->width, g->height};
    }
    void begin() {
        original = applied = size();
        check(original == Extent{d.root->width_in_pixels, d.root->height_in_pixels},
              "Xorg configuration changed during setup");
    }
    void resize(Extent next) {
        if (next == applied)
            return;
        auto range = reply(xcb_randr_get_screen_size_range_reply(
            d.conn, xcb_randr_get_screen_size_range(d.conn, d.root->root), nullptr));
        check(range && next.w >= range->min_width && next.h >= range->min_height &&
                  next.w <= range->max_width && next.h <= range->max_height &&
                  next.w <= INT16_MAX && next.h <= INT16_MAX,
              "Xorg screen size outside the supported range");
        auto mm = [](unsigned pixels, unsigned old, unsigned extent) {
            return std::max(1u, (pixels * extent + old / 2) / old);
        };
        d.checked(xcb_randr_set_screen_size_checked(
            d.conn, d.root->root, next.w, next.h,
            mm(next.w, original.w, d.root->width_in_millimeters),
            mm(next.h, original.h, d.root->height_in_millimeters)));
        applied = next;
        resized = true;
        check(size() == next, "Xorg rejected the requested screen size");
    }
    void add(Extent extent) {
        begin();
        const std::string name = "EvoParseq-" + std::to_string(xcb_generate_id(d.conn));
        auto atom = reply(xcb_intern_atom_reply(
            d.conn, xcb_intern_atom(d.conn, false, name.size(), name.data()), nullptr));
        check(atom && atom->atom, "Xorg monitor name unavailable");
        auto list = monitors(false);
        for (auto m = xcb_randr_get_monitors_monitors_iterator(list.get()); m.rem;
             xcb_randr_monitor_info_next(&m)) {
            check(m.data->name != atom->atom && int(m.data->x) + m.data->width <= int(original.w),
                  "virtual monitor would overlap an existing Xorg assignment");
        }
        // Extend to the right. No real connector or CRTC is reassigned.
        resize({original.w + extent.w, std::max(original.h, extent.h)});
        xcb_randr_monitor_info_t info{};
        info.name = atom->atom;
        info.x = original.w;
        info.width = extent.w;
        info.height = extent.h;
        info.width_in_millimeters = (extent.w * 254 + 480) / 960;
        info.height_in_millimeters = (extent.h * 254 + 480) / 960;
        // RandR 1.5 RRSetMonitor, no outputs. libxcb 1.15's generated
        // variable-list wrapper includes an extra iovec on this request.
        // Submit the fixed 32-byte form through XCB's public extension API.
        struct Request {
            xcb_randr_set_monitor_request_t header;
            xcb_randr_monitor_info_t monitor;
        } request{};
        static_assert(sizeof(Request) == 32 && offsetof(Request, monitor) == 8);
        request.header.window = d.root->root;
        request.monitor = info;
        const xcb_protocol_request_t op{1, &xcb_randr_id, XCB_RANDR_SET_MONITOR, 1};
        iovec parts[3]{}; // XCB requires two preceding slots for internal use.
        parts[2] = {&request, sizeof(request)};
        auto sequence = xcb_send_request(d.conn, XCB_REQUEST_CHECKED, parts + 2, &op);
        check(sequence != 0, "cannot send RandR monitor request");
        d.checked({sequence});
        added = info;
    }
    bool owned(const xcb_randr_monitor_info_t &m) const {
        return added.name && m.name == added.name && !m.automatic && !m.nOutput && m.x == added.x &&
               m.y == added.y && m.width == added.width && m.height == added.height &&
               m.width_in_millimeters == added.width_in_millimeters &&
               m.height_in_millimeters == added.height_in_millimeters;
    }
    auto resources() const {
        auto r = reply(xcb_randr_get_screen_resources_current_reply(
            d.conn, xcb_randr_get_screen_resources_current(d.conn, d.root->root), nullptr));
        check(bool(r), "cannot read Xorg screen resources");
        return r;
    }
    auto controller(xcb_timestamp_t time) const {
        auto r = reply(xcb_randr_get_crtc_info_reply(
            d.conn, xcb_randr_get_crtc_info(d.conn, crtc, time), nullptr));
        check(r && !r->status && r->num_outputs == 1 &&
                  *xcb_randr_get_crtc_info_outputs(r.get()) == output &&
                  r->rotation == XCB_RANDR_ROTATION_ROTATE_0 && !r->x && !r->y,
              "mode switching requires an unrotated single Xorg output");
        return r;
    }
    void change(xcb_randr_mode_t mode) {
        auto r = resources();
        auto result = reply(xcb_randr_set_crtc_config_reply(
            d.conn,
            xcb_randr_set_crtc_config(d.conn, crtc, XCB_CURRENT_TIME, r->config_timestamp, 0, 0,
                                      mode, XCB_RANDR_ROTATION_ROTATE_0, 1, &output),
            nullptr));
        check(result && !result->status, "Xorg mode change failed");
        applied_mode = mode;
    }
    void match(Config config, const xcb_randr_monitor_info_t &monitor, unsigned count) {
        begin();
        check(count == 1 && monitor.automatic && monitor.nOutput == 1 && !monitor.x && !monitor.y &&
                  original == Extent{monitor.width, monitor.height},
              "mode switching requires one physical monitor covering the Xorg screen");
        output = *xcb_randr_monitor_info_outputs(&monitor);
        auto r = resources();
        auto info = reply(xcb_randr_get_output_info_reply(
            d.conn, xcb_randr_get_output_info(d.conn, output, r->config_timestamp), nullptr));
        check(info && !info->status && info->crtc, "Xorg output has no active controller");
        crtc = info->crtc;
        auto state = controller(r->config_timestamp);
        check(original == Extent{state->width, state->height}, "scaled Xorg display");
        old_mode = state->mode;
        auto allowed = xcb_randr_get_output_info_modes(info.get());
        auto modes = xcb_randr_get_screen_resources_current_modes(r.get());
        xcb_randr_mode_t wanted = 0;
        for (unsigned i = 0; i < r->num_modes; ++i) {
            auto &candidate = modes[i];
            if (matches_timing(candidate, config) &&
                std::find(allowed, allowed + info->num_modes, candidate.id) !=
                    allowed + info->num_modes) {
                if (candidate.id == old_mode)
                    return;
                if (!wanted)
                    wanted = candidate.id;
            }
        }
        check(wanted, "requested Xorg resolution and refresh are not advertised by this output");
        Extent target{config.width, config.height};
        resize(original.combined(target));
        change(wanted);
        resize(target);
    }
    ~RandrLayout() {
        if (!resized && !applied_mode && !added.name)
            return;
        try {
            ServerLock lock(d);
            bool restore_size = size() == applied;
            auto list = monitors(false);
            bool found = false;
            for (auto m = xcb_randr_get_monitors_monitors_iterator(list.get()); m.rem;
                 xcb_randr_monitor_info_next(&m)) {
                if (owned(*m.data)) {
                    d.checked(xcb_randr_delete_monitor_checked(d.conn, d.root->root, added.name));
                    found = true;
                } else if (!applied_mode && (int(m.data->x) + m.data->width > int(original.w) ||
                                             int(m.data->y) + m.data->height > int(original.h))) {
                    restore_size = false;
                }
            }
            if (!restore_size || (added.name && !found))
                return;
            if (applied_mode) {
                if (list->nMonitors != 1 ||
                    controller(resources()->config_timestamp)->mode != applied_mode)
                    return;
                resize(original.combined(applied));
                change(old_mode);
            }
            resize(original);
        } catch (const std::exception &e) {
            std::fprintf(stderr, "Could not restore Xorg layout: %s\n", e.what());
        }
    }
};
} // namespace
