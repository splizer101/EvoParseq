#include "desktop.hpp"
#include <chrono>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <libsecret/secret.h>
#include <mutex>
#include <pipewire/pipewire.h>
#include <spa/param/buffers.h>
#include <spa/param/video/format-utils.h>

extern "C" bool epq_cancelled(const uint8_t *);
namespace {
constexpr auto service = "org.freedesktop.portal.Desktop";
constexpr auto path = "/org/freedesktop/portal/desktop";
constexpr auto remote = "org.freedesktop.portal.RemoteDesktop";
constexpr auto screen = "org.freedesktop.portal.ScreenCast";
using Variant = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;
Variant own(GVariant *v) { return Variant(v, g_variant_unref); }
struct Context {
    GMainContext *ptr = g_main_context_new();
    Context() { g_main_context_push_thread_default(ptr); }
    ~Context() {
        g_main_context_pop_thread_default(ptr);
        g_main_context_unref(ptr);
    }
};
struct Bus {
    GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    ~Bus() {
        if (conn)
            g_object_unref(conn);
    }
};
void close_object(GDBusConnection *bus, const char *object, const char *iface) {
    g_dbus_connection_call(bus, service, object, iface, "Close", nullptr, nullptr,
                           G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr, nullptr);
}
struct Response {
    const char *object = nullptr;
    Variant data = own(nullptr);
    static void received(GDBusConnection *, const char *, const char *object, const char *,
                         const char *, GVariant *params, void *p) {
        auto &r = *static_cast<Response *>(p);
        if (r.object && !strcmp(r.object, object))
            r.data = own(g_variant_ref(params));
    }
};
// Restore tokens are single-use. The local user chooses an explicit profile,
// and the portal still decides whether to persist consent or prompt again.
const SecretSchema restore_schema = {
    "org.evoparseq.Portal",
    SECRET_SCHEMA_NONE,
    {{"profile", SECRET_SCHEMA_ATTRIBUTE_STRING}, {nullptr, SECRET_SCHEMA_ATTRIBUTE_STRING}},
    0,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr};
struct Portal final : Source {
    Context context;
    Bus bus;
    const uint8_t *stop = nullptr;
    pw_loop *loop = nullptr;
    pw_context *pwctx = nullptr;
    pw_core *core = nullptr;
    pw_stream *stream = nullptr;
    spa_hook listener{};
    pw_stream_events events{};
    spa_video_info_raw info{};
    // Keep one compositor buffer leased for explicit keyframe recovery on
    // idle desktops. A replacement is handed back before encoding the next one.
    pw_buffer *pending = nullptr, *current = nullptr, *retained = nullptr;
    bool failed = false, started = false;
    uint32_t granted = 0;
    unsigned closed_id = 0;
    ~Portal() {
        if (closed_id)
            g_dbus_connection_signal_unsubscribe(bus.conn, closed_id);
        if (stream) {
            spa_hook_remove(&listener);
            pw_stream_destroy(stream);
        }
        if (core)
            pw_core_disconnect(core);
        if (pwctx)
            pw_context_destroy(pwctx);
        if (loop) {
            pw_loop_leave(loop);
            pw_loop_destroy(loop);
        }
        if (!session.empty())
            close_object(bus.conn, session.c_str(), "org.freedesktop.portal.Session");
    }
    Variant request(const char *iface, const char *method, GVariant *args) {
        Response r;
        // Subscribe before issuing the call; this private context is only
        // dispatched after its returned request handle is known.
        auto id = g_dbus_connection_signal_subscribe(
            bus.conn, service, "org.freedesktop.portal.Request", "Response", nullptr, nullptr,
            G_DBUS_SIGNAL_FLAGS_NONE, Response::received, &r, nullptr);
        auto handle = own(g_dbus_connection_call_sync(bus.conn, service, path, iface, method, args,
                                                      G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE,
                                                      3000, nullptr, nullptr));
        if (handle) {
            g_variant_get(handle.get(), "(&o)", &r.object);
            auto until = g_get_monotonic_time() + 90000000;
            while (!failed && !r.data && !epq_cancelled(stop) && g_get_monotonic_time() < until) {
                if (!g_main_context_iteration(context.ptr, false))
                    g_usleep(5000);
            }
            if (!r.data)
                close_object(bus.conn, r.object, "org.freedesktop.portal.Request");
        }
        g_dbus_connection_signal_unsubscribe(bus.conn, id);
        check(bool(r.data), "desktop portal request failed, cancelled or timed out");
        uint32_t code = 1;
        GVariant *results = nullptr;
        g_variant_get(r.data.get(), "(u@a{sv})", &code, &results);
        auto out = own(results);
        check(!code, "desktop sharing declined or unavailable");
        return out;
    }
    uint32_t property(const char *iface, const char *name, uint32_t fallback) {
        auto result = own(g_dbus_connection_call_sync(
            bus.conn, service, path, "org.freedesktop.DBus.Properties", "Get",
            g_variant_new("(ss)", iface, name), G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 1500,
            nullptr, nullptr));
        if (!result)
            return fallback;
        GVariant *value = nullptr;
        g_variant_get(result.get(), "(v)", &value);
        auto data = own(value);
        return g_variant_is_of_type(value, G_VARIANT_TYPE_UINT32) ? g_variant_get_uint32(value)
                                                                  : fallback;
    }
    void start(unsigned fps, unsigned slot, bool input, bool virt, const uint8_t *cancel) {
        stop = cancel;
        check(bus.conn, "no desktop session bus");
        auto iface = input ? remote : screen;
        GVariantBuilder opts;
        auto reset = [&] { g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT); };
        auto option = [&](const char *key, GVariant *v) {
            g_variant_builder_add(&opts, "{sv}", key, v);
        };
        auto sources = property(screen, "AvailableSourceTypes", 1);
        check(sources & (virt ? 4 : 1), "requested monitor type is unavailable on this portal");
        auto cursors = property(screen, "AvailableCursorModes", 1);
        embedded = (cursors & 2) != 0;
        check(embedded || (cursors & 1), "no compatible cursor mode");
        std::string key;
        if (const char *name = g_getenv("EVOPARSEQ_RESTORE_PROFILE"); name && *name) {
            check(strlen(name) <= 64 && g_utf8_validate(name, -1, nullptr),
                  "invalid restore profile");
            if (property(iface, "version", 1) >= (input ? 2u : 4u)) {
                key = std::string(name) + (input ? "/control/" : "/view/") +
                      (virt ? "virtual/" : "monitor/") + std::to_string(slot);
            }
        }
        auto persist = [&] {
            if (key.empty())
                return;
            option("persist_mode", g_variant_new_uint32(2));
            auto saved = secret_password_lookup_sync(&restore_schema, nullptr, nullptr, "profile",
                                                     key.c_str(), nullptr);
            if (saved) {
                option("restore_token", g_variant_new_string(saved));
                secret_password_free(saved);
            }
        };
        reset();
        auto token = std::string("epq") + std::to_string(g_get_monotonic_time()) +
                     std::to_string(g_random_int());
        option("session_handle_token", g_variant_new_string(token.c_str()));
        auto created = request(iface, "CreateSession", g_variant_new("(a{sv})", &opts));
        const char *handle = nullptr;
        check(g_variant_lookup(created.get(), "session_handle", "&s", &handle) &&
                  g_variant_is_object_path(handle),
              "invalid portal session");
        session = handle;
        closed_id = g_dbus_connection_signal_subscribe(
            bus.conn, service, "org.freedesktop.portal.Session", "Closed", handle, nullptr,
            G_DBUS_SIGNAL_FLAGS_NONE,
            [](GDBusConnection *, const char *, const char *, const char *, const char *,
               GVariant *, void *p) { static_cast<Portal *>(p)->failed = true; },
            this, nullptr);
        if (input) {
            reset();
            option("types", g_variant_new_uint32(3));
            persist();
            request(remote, "SelectDevices", g_variant_new("(oa{sv})", handle, &opts));
        }
        reset();
        option("types", g_variant_new_uint32(virt ? 4 : 1));
        option("multiple", g_variant_new_boolean(false));
        if (embedded)
            option("cursor_mode", g_variant_new_uint32(2));
        if (!input)
            persist();
        request(screen, "SelectSources", g_variant_new("(oa{sv})", handle, &opts));
        reset();
        auto result = request(iface, "Start", g_variant_new("(osa{sv})", handle, "", &opts));
        if (input)
            check(g_variant_lookup(result.get(), "devices", "u", &granted) && (granted & 3) == 3,
                  "keyboard and pointer authorization required");
        auto streams =
            own(g_variant_lookup_value(result.get(), "streams", G_VARIANT_TYPE("a(ua{sv})")));
        check(streams && g_variant_n_children(streams.get()) == 1, "select one display per output");
        GVariant *props = nullptr;
        g_variant_get_child(streams.get(), 0, "(u@a{sv})", &node, &props);
        auto properties = own(props);
        g_variant_lookup(props, "size", "(ii)", &width, &height);
        const char *next = nullptr;
        if (!key.empty() && g_variant_lookup(result.get(), "restore_token", "&s", &next)) {
            secret_password_store_sync(&restore_schema, SECRET_COLLECTION_DEFAULT,
                                       "EvoParseq desktop consent", next, nullptr, nullptr,
                                       "profile", key.c_str(), nullptr);
        }
        GUnixFDList *list = nullptr;
        reset();
        auto response = own(g_dbus_connection_call_with_unix_fd_list_sync(
            bus.conn, service, path, screen, "OpenPipeWireRemote",
            g_variant_new("(oa{sv})", handle, &opts), G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE,
            3000, nullptr, &list, nullptr, nullptr));
        check(response && list, "failed to open portal PipeWire remote");
        int index = -1;
        g_variant_get(response.get(), "(h)", &index);
        Fd fd;
        fd.value = g_unix_fd_list_get(list, index, nullptr);
        g_object_unref(list);
        check(fd.value >= 0, "invalid PipeWire remote");
        static std::once_flag init;
        std::call_once(init, [] { pw_init(nullptr, nullptr); });
        loop = pw_loop_new(nullptr);
        check(loop, "PipeWire loop creation failed");
        pw_loop_enter(loop);
        pwctx = pw_context_new(loop, nullptr, 0);
        check(pwctx, "PipeWire context creation failed");
        core = pw_context_connect_fd(pwctx, std::exchange(fd.value, -1), nullptr, 0);
        check(core, "PipeWire remote connection failed");
        auto settings = pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY,
                                          "Capture", PW_KEY_MEDIA_ROLE, "Screen", nullptr);
        check(settings, "cannot allocate PipeWire properties");
        uint64_t serial = 0;
        bool by_serial = g_variant_lookup(props, "pipewire-serial", "t", &serial);
        if (by_serial)
            pw_properties_set(settings, PW_KEY_TARGET_OBJECT, std::to_string(serial).c_str());
        stream = pw_stream_new(core, "EvoParseq", settings);
        check(stream, "PipeWire stream creation failed");
        events.version = PW_VERSION_STREAM_EVENTS;
        events.state_changed = [](void *p, pw_stream_state, pw_stream_state state, const char *) {
            auto &s = *static_cast<Portal *>(p);
            if (state == PW_STREAM_STATE_STREAMING)
                s.started = true;
            if (state == PW_STREAM_STATE_ERROR ||
                (s.started && state == PW_STREAM_STATE_UNCONNECTED))
                s.failed = true;
        };
        events.param_changed = [](void *p, uint32_t id, const spa_pod *param) {
            if (param && id == SPA_PARAM_Format)
                static_cast<Portal *>(p)->format(param);
        };
        events.remove_buffer = [](void *p, pw_buffer *b) {
            auto &s = *static_cast<Portal *>(p);
            if (s.retained == b)
                s.retained = nullptr;
            if (s.pending == b)
                s.pending = nullptr;
        };
        events.process = [](void *p) {
            auto &s = *static_cast<Portal *>(p);
            while (auto b = pw_stream_dequeue_buffer(s.stream)) {
                if (s.pending)
                    pw_stream_queue_buffer(s.stream, s.pending);
                s.pending = b;
            }
        };
        pw_stream_add_listener(stream, &listener, &events, this);
        uint8_t storage[2048];
        spa_pod_builder b = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
        spa_rectangle min{1, 1}, def{1920, 1080}, max{16384, 16384};
        spa_fraction rate{fps, 1}, low{0, 1}, high{240, 1};
        auto param = static_cast<spa_pod *>(spa_pod_builder_add_object(
            &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
            SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
            SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format,
            SPA_POD_CHOICE_ENUM_Id(9, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx,
                                   SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBx,
                                   SPA_VIDEO_FORMAT_RGBA, SPA_VIDEO_FORMAT_xRGB_210LE,
                                   SPA_VIDEO_FORMAT_xBGR_210LE, SPA_VIDEO_FORMAT_ARGB_210LE,
                                   SPA_VIDEO_FORMAT_ABGR_210LE),
            SPA_FORMAT_VIDEO_modifier,
            SPA_POD_CHOICE_ENUM_Long(3, int64_t(DRM_FORMAT_MOD_LINEAR),
                                     int64_t(DRM_FORMAT_MOD_LINEAR),
                                     int64_t(DRM_FORMAT_MOD_INVALID)),
            SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&def, &min, &max),
            SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&rate, &low, &high)));
        check(param, "PipeWire format exceeds bounds");
        auto prop = spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_modifier);
        check(prop, "missing modifier property");
        const_cast<spa_pod_prop *>(prop)->flags |= SPA_POD_PROP_FLAG_MANDATORY;
        const spa_pod *params[] = {param};
        check(param && pw_stream_connect(stream, PW_DIRECTION_INPUT, by_serial ? PW_ID_ANY : node,
                                         PW_STREAM_FLAG_AUTOCONNECT, params, 1) >= 0,
              "PipeWire stream connection failed");
    }
    void format(const spa_pod *param) {
        recycle(retained);
        recycle(pending);
        if (spa_format_video_raw_parse(param, &info) < 0 ||
            !(info.flags & SPA_VIDEO_FLAG_MODIFIER) ||
            (info.flags & SPA_VIDEO_FLAG_MODIFIER_FIXATION_REQUIRED)) {
            failed = true;
            return;
        }
        uint8_t storage[512];
        spa_pod_builder b = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
        const spa_pod *params[] = {static_cast<spa_pod *>(spa_pod_builder_add_object(
            &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers,
            SPA_POD_CHOICE_RANGE_Int(3, 2, 8), SPA_PARAM_BUFFERS_dataType,
            SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_DmaBuf)))};
        if (pw_stream_update_params(stream, params, 1) < 0)
            failed = true;
    }
    void recycle(pw_buffer *&buffer) {
        if (buffer)
            pw_stream_queue_buffer(stream, std::exchange(buffer, nullptr));
    }
    bool acquire(Frame &out, int ms, bool force) override {
        for (int i = 0; i < 8 && g_main_context_iteration(context.ptr, false); ++i) {
        }
        check(!failed, "desktop sharing ended");
        auto ret = pw_loop_iterate(loop, ms);
        check((ret >= 0 || ret == -EINTR) && !failed,
              "PipeWire stream closed or DMA-BUF unavailable");
        if (!pending && (!force || !retained))
            return false;
        if (pending) {
            recycle(retained);
            current = std::exchange(pending, nullptr);
        } else {
            current = std::exchange(retained, nullptr);
        }
        auto &b = *current->buffer;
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
        if (width <= 0 || height <= 0) {
            width = out.width;
            height = out.height;
        }
        switch (info.format) {
        case SPA_VIDEO_FORMAT_BGRx:
            out.format = DRM_FORMAT_XRGB8888;
            break;
        case SPA_VIDEO_FORMAT_BGRA:
            out.format = DRM_FORMAT_ARGB8888;
            break;
        case SPA_VIDEO_FORMAT_RGBx:
            out.format = DRM_FORMAT_XBGR8888;
            break;
        case SPA_VIDEO_FORMAT_RGBA:
            out.format = DRM_FORMAT_ABGR8888;
            break;
        case SPA_VIDEO_FORMAT_xRGB_210LE:
            out.format = DRM_FORMAT_XRGB2101010;
            break;
        case SPA_VIDEO_FORMAT_xBGR_210LE:
            out.format = DRM_FORMAT_XBGR2101010;
            break;
        case SPA_VIDEO_FORMAT_ARGB_210LE:
            out.format = DRM_FORMAT_ARGB2101010;
            break;
        case SPA_VIDEO_FORMAT_ABGR_210LE:
            out.format = DRM_FORMAT_ABGR2101010;
            break;
        default:
            throw std::runtime_error("unsupported PipeWire pixel format");
        }
        out.modifier = info.modifier;
        out.planes = b.n_datas;
        for (unsigned i = 0; i < b.n_datas; i++) {
            auto &d = b.datas[i];
            check(d.type == SPA_DATA_DmaBuf && d.fd >= 0 && d.fd <= INT32_MAX && d.chunk,
                  "no DMA-BUF plane");
            if ((d.chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) || !d.chunk->size) {
                recycle(current);
                return false;
            }
            check(d.chunk->stride > 0 && d.chunk->offset <= UINT32_MAX - d.mapoffset,
                  "invalid DMA-BUF stride or offset");
            out.fd[i] = d.fd;
            out.pitch[i] = d.chunk->stride;
            out.offset[i] = d.mapoffset + d.chunk->offset;
        }
        return true;
    }
    void release() override { retained = std::exchange(current, nullptr); }
};
} // namespace
std::unique_ptr<Source> portal(unsigned fps, unsigned slot, bool input, bool virt,
                               const uint8_t *cancel) {
    auto s = std::make_unique<Portal>();
    s->start(fps, slot, input, virt, cancel);
    return s;
}
// g_bus_get_sync shares the session bus connection with the portal owner.
// All authorization is scoped to the returned session object and stream node.
extern "C" bool epq_notify(const char *session, uint32_t node, int type, int code, int x, int y) {
    Bus bus;
    if (!bus.conn || !g_variant_is_object_path(session))
        return false;
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
    const char *method = nullptr;
    GVariant *args = nullptr;
    switch (type) {
    case 2:
    case 3:
        method = "NotifyKeyboardKeycode";
        args = g_variant_new("(oa{sv}iu)", session, &opts, code, unsigned(type == 2));
        break;
    case 4:
    case 5:
        method = "NotifyPointerButton";
        args = g_variant_new("(oa{sv}iu)", session, &opts, code, unsigned(type == 4));
        break;
    case 6:
        method = "NotifyPointerMotionAbsolute";
        args = g_variant_new("(oa{sv}udd)", session, &opts, node, double(x), double(y));
        break;
    case 7:
        method = "NotifyPointerMotion";
        args = g_variant_new("(oa{sv}dd)", session, &opts, double(x), double(y));
        break;
    case 8:
        method = "NotifyPointerAxisDiscrete";
        args = g_variant_new("(oa{sv}ui)", session, &opts, 0u, -code);
        break;
    default:
        return false;
    }
    // Notify methods have no result. No per-key synchronous wait on
    // acknowledgement: release snapshots must never wait behind slow replies.
    GDBusMessage *message = g_dbus_message_new_method_call(service, path, remote, method);
    g_dbus_message_set_body(message, args);
    g_dbus_message_set_flags(message, G_DBUS_MESSAGE_FLAGS_NO_REPLY_EXPECTED);
    bool sent = g_dbus_connection_send_message(bus.conn, message, G_DBUS_SEND_MESSAGE_FLAGS_NONE,
                                               nullptr, nullptr);
    g_object_unref(message);
    return sent;
}
