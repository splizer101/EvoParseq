#include "desktop.hpp"
#include <libsecret/secret.h>
#include <xcb/dri3.h>
#include <xcb/randr.h>
#include <xcb/xfixes.h>
#include <xcb/xtest.h>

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
        check(!error && !xcb_connection_has_error(conn), "X server rejected request");
    }
};
struct XInput final : Display {
    OptionalLibrary test{"libxcb-xtest.so.0"};
    decltype(&xcb_test_get_version) version =
        test.lookup<decltype(version)>("xcb_test_get_version");
    decltype(&xcb_test_get_version_reply) read_version =
        test.lookup<decltype(read_version)>("xcb_test_get_version_reply");
    decltype(&xcb_test_fake_input) send = test.lookup<decltype(send)>("xcb_test_fake_input");
};
struct XSource final : Source, Display {
    xcb_pixmap_t pixmap{};
    xcb_gcontext_t gc{};
    Fd planes[4];
    Frame frame;
    bool fixes = false;
    std::unique_ptr<xcb_xfixes_get_cursor_image_reply_t, decltype(&free)> image{nullptr, free};
    XSource(unsigned slot, const char *requested) {
        open();
        auto ver =
            reply(xcb_dri3_query_version_reply(conn, xcb_dri3_query_version(conn, 1, 2), nullptr));
        check(ver && ver->major_version == 1 && ver->minor_version >= 2,
              "X11 requires DRI3 1.2 DMA-BUF export");
        auto randr = reply(
            xcb_randr_query_version_reply(conn, xcb_randr_query_version(conn, 1, 5), nullptr));
        width = root->width_in_pixels;
        height = root->height_in_pixels;
        if (randr && randr->major_version == 1 && randr->minor_version >= 5) {
            checked(xcb_randr_select_input_checked(conn, root->root,
                                                   XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE |
                                                       XCB_RANDR_NOTIFY_MASK_CRTC_CHANGE |
                                                       XCB_RANDR_NOTIFY_MASK_OUTPUT_CHANGE));
            auto r = reply(xcb_randr_get_monitors_reply(
                conn, xcb_randr_get_monitors(conn, root->root, true), nullptr));
            check(r && slot < r->nMonitors, "requested X11 monitor is unavailable");
            auto m = xcb_randr_get_monitors_monitors_iterator(r.get());
            if (requested) {
                while (m.rem) {
                    auto atom = reply(xcb_get_atom_name_reply(
                        conn, xcb_get_atom_name(conn, m.data->name), nullptr));
                    if (atom && strlen(requested) == atom->name_len &&
                        memcmp(requested, xcb_get_atom_name_name(atom.get()), atom->name_len) == 0)
                        break;
                    xcb_randr_monitor_info_next(&m);
                }
            } else {
                for (unsigned i = 0; i < slot && m.rem; i++)
                    xcb_randr_monitor_info_next(&m);
            }
            check(m.rem, "configured RandR monitor is unavailable");
            left = m.data->x;
            top = m.data->y;
            width = m.data->width;
            height = m.data->height;
        } else
            check(!requested && slot == 0, "named X11 outputs require RandR 1.5");
        check(width > 0 && height > 0 && left >= 0 && top >= 0 &&
                  left + width <= root->width_in_pixels && top + height <= root->height_in_pixels,
              "invalid X11 output geometry");
        check(root->root_depth == 24 || root->root_depth == 30, "unsupported X11 root depth");
        fixes = bool(reply(
            xcb_xfixes_query_version_reply(conn, xcb_xfixes_query_version(conn, 4, 0), nullptr)));
        pixmap = xcb_generate_id(conn);
        checked(
            xcb_create_pixmap_checked(conn, root->root_depth, pixmap, root->root, width, height));
        gc = xcb_generate_id(conn);
        uint32_t fields[] = {XCB_SUBWINDOW_MODE_INCLUDE_INFERIORS, 0};
        checked(xcb_create_gc_checked(conn, gc, pixmap,
                                      XCB_GC_SUBWINDOW_MODE | XCB_GC_GRAPHICS_EXPOSURES, fields));
        auto b = reply(xcb_dri3_buffers_from_pixmap_reply(
            conn, xcb_dri3_buffers_from_pixmap(conn, pixmap), nullptr));
        check(bool(b), "X11 pixmap DMA-BUF export failed");
        auto fds = xcb_dri3_buffers_from_pixmap_reply_fds(conn, b.get());
        for (unsigned i = 0; i < b->nfd; i++) {
            if (i < 4)
                planes[i].value = fds[i];
            else
                close(fds[i]);
        }
        check(b->nfd && b->nfd <= 4 && b->bpp == 32, "unsupported X11 buffer layout");
        frame.width = width;
        frame.height = height;
        frame.planes = b->nfd;
        frame.modifier = b->modifier;
        frame.format = b->depth == 30 ? DRM_FORMAT_XRGB2101010 : DRM_FORMAT_XRGB8888;
        for (unsigned i = 0; i < b->nfd; i++) {
            frame.fd[i] = planes[i].value;
            frame.pitch[i] = xcb_dri3_buffers_from_pixmap_strides(b.get())[i];
            frame.offset[i] = xcb_dri3_buffers_from_pixmap_offsets(b.get())[i];
        }
    }
    bool acquire(Frame &out, int, bool) override {
        // DRI3 exports pixmaps, not the root window. This server-side copy
        // snapshots the selected monitor; the application never maps its pixels.
        checked(
            xcb_copy_area_checked(conn, root->root, pixmap, gc, left, top, 0, 0, width, height));
        while (auto event = reply(xcb_poll_for_event(conn))) {
            auto ext = xcb_get_extension_data(conn, &xcb_randr_id);
            auto type = event->response_type & 0x7f;
            check(!ext || !ext->present ||
                      (type != ext->first_event + XCB_RANDR_SCREEN_CHANGE_NOTIFY &&
                       type != ext->first_event + XCB_RANDR_NOTIFY),
                  "monitor layout changed, reconnect to recapture");
        }
        out = frame;
        return true;
    }
    Cursor cursor() override {
        if (!fixes)
            return {};
        image = reply(
            xcb_xfixes_get_cursor_image_reply(conn, xcb_xfixes_get_cursor_image(conn), nullptr));
        if (!image || image->width > 256 || image->height > 256 ||
            xcb_xfixes_get_cursor_image_cursor_image_length(image.get()) !=
                image->width * image->height)
            return {};
        return {image->x,
                image->y,
                image->width,
                image->height,
                image->xhot,
                image->yhot,
                image->cursor_serial,
                xcb_xfixes_get_cursor_image_cursor_image(image.get())};
    }
};
const SecretSchema schema = {
    "org.evoparseq.Host",
    SECRET_SCHEMA_NONE,
    {{"identity", SECRET_SCHEMA_ATTRIBUTE_STRING}, {nullptr, SECRET_SCHEMA_ATTRIBUTE_STRING}},
    0,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr};
} // namespace
std::unique_ptr<Source> x11(unsigned slot, const char *name) {
    return std::make_unique<XSource>(slot, name);
}
extern "C" {
bool epq_store(const char *id, const char *text) {
    return secret_password_store_sync(&schema, SECRET_COLLECTION_DEFAULT, "EvoParseq Host", text,
                                      nullptr, nullptr, "identity", id, nullptr);
}
char *epq_lookup(const char *id) {
    return secret_password_lookup_sync(&schema, nullptr, nullptr, "identity", id, nullptr);
}
void epq_forget(char *text) { secret_password_free(text); }
void *epq_xopen() {
    try {
        auto d = std::make_unique<XInput>();
        check(d->version && d->read_version && d->send, "XTEST library unavailable");
        d->open();
        auto r = reply(d->read_version(d->conn, d->version(d->conn, 2, 2), nullptr));
        check(bool(r), "XTEST unavailable");
        return d.release();
    } catch (...) {
        return nullptr;
    }
}
void epq_xclose(XInput *d) { delete d; }
bool epq_xtest(XInput *d, int type, int code, int x, int y) {
    auto c = d->conn;
    if (type == 0)
        return xcb_flush(c) > 0;
    d->send(c, type, code, XCB_CURRENT_TIME, d->root->root, x, y, 0);
    return !xcb_connection_has_error(c);
}
}
