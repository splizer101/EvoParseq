// Run only on a disposable D-Bus. This service never provides a device FD.
#include "../../crates/evoparseq-core/src/linux_host/native/desktop.hpp"
#include <atomic>
#include <cassert>
#include <gio/gio.h>
#include <string_view>

extern "C" bool epq_cancelled(const uint8_t *stop) { return *stop != 0; }

struct NoPixels final : Encoder {
    void encode(const Frame &, bool, uint32_t, Bytes &) override { std::abort(); }
};

namespace {
constexpr auto desktop = "org.freedesktop.portal.Desktop";
constexpr auto screen = "org.freedesktop.portal.ScreenCast";
constexpr auto remote = "org.freedesktop.portal.RemoteDesktop";
constexpr auto request = "/org/freedesktop/portal/desktop/request/test/epq";
constexpr auto session = "/org/freedesktop/portal/desktop/session/test/epq";
enum class Scenario { Denied, Partial, View, Virtual, Cancelled };
std::atomic<Scenario> scenario{};
std::atomic<unsigned> devices{}, selections{}, opens{}, sessions{}, cancellations{};
void send(GDBusConnection *bus, GDBusMessage *out, GVariant *body) {
    if (body)
        g_dbus_message_set_body(out, body);
    assert(
        g_dbus_connection_send_message(bus, out, G_DBUS_SEND_MESSAGE_FLAGS_NONE, nullptr, nullptr));
    g_object_unref(out);
}
GDBusMessage *filter(GDBusConnection *bus, GDBusMessage *msg, gboolean incoming, gpointer) {
    if (!incoming || g_dbus_message_get_message_type(msg) != G_DBUS_MESSAGE_TYPE_METHOD_CALL)
        return msg;
    const std::string_view method = g_dbus_message_get_member(msg);
    const std::string_view iface = g_dbus_message_get_interface(msg);
    GVariant *args = g_dbus_message_get_body(msg);
    auto answer = [&](GVariant *body) { send(bus, g_dbus_message_new_method_reply(msg), body); };
    if (method == "Get") {
        const char *type, *name;
        g_variant_get(args, "(&s&s)", &type, &name);
        assert(!strcmp(type, screen));
        answer(g_variant_new("(v)",
                             g_variant_new_uint32(!strcmp(name, "AvailableSourceTypes") ? 5 : 7)));
    } else if (method == "Close") {
        if (iface == "org.freedesktop.portal.Request")
            ++cancellations;
        else {
            assert(iface == "org.freedesktop.portal.Session");
            ++sessions;
        }
        answer(nullptr);
    } else if (method == "OpenPipeWireRemote") {
        ++opens;
        send(bus,
             g_dbus_message_new_method_error_literal(msg, "org.freedesktop.DBus.Error.Failed",
                                                     "fixture has no PipeWire device"),
             nullptr);
    } else {
        const auto mode = scenario.load();
        const auto control = mode != Scenario::View;
        auto options = g_variant_get_child_value(args, g_variant_n_children(args) - 1);
        GVariantBuilder result;
        g_variant_builder_init(&result, G_VARIANT_TYPE_VARDICT);
        unsigned code = 0;
        if (method == "CreateSession") {
            const char *token = nullptr;
            assert(iface == (control ? remote : screen));
            assert(g_variant_lookup(options, "session_handle_token", "&s", &token) && *token);
            g_variant_builder_add(&result, "{sv}", "session_handle", g_variant_new_string(session));
        } else if (method == "SelectDevices") {
            unsigned mask = 0;
            assert(control && iface == remote && g_variant_lookup(options, "types", "u", &mask) &&
                   mask == 3);
            ++devices;
        } else if (method == "SelectSources") {
            unsigned sources = 0, cursors = 0;
            gboolean multiple = true;
            assert(iface == screen && g_variant_lookup(options, "types", "u", &sources));
            assert(sources == (mode == Scenario::Virtual ? 4u : 1u));
            assert(g_variant_lookup(options, "multiple", "b", &multiple) && !multiple);
            assert(g_variant_lookup(options, "cursor_mode", "u", &cursors) && cursors == 4);
            ++selections;
            if (mode == Scenario::Denied)
                code = 1;
        } else {
            assert(method == "Start" && iface == (control ? remote : screen));
            if (control)
                g_variant_builder_add(&result, "{sv}", "devices",
                                      g_variant_new_uint32(mode == Scenario::Partial ? 1 : 3));
            GVariantBuilder streams;
            g_variant_builder_init(&streams, G_VARIANT_TYPE("a(ua{sv})"));
            g_variant_builder_add(&streams, "(ua{sv})", 42u, nullptr);
            g_variant_builder_add(&result, "{sv}", "streams", g_variant_builder_end(&streams));
        }
        g_variant_unref(options);
        answer(g_variant_new("(o)", request));
        if (mode != Scenario::Cancelled) {
            auto signal =
                g_dbus_message_new_signal(request, "org.freedesktop.portal.Request", "Response");
            g_dbus_message_set_destination(signal, g_dbus_message_get_sender(msg));
            send(bus, signal, g_variant_new("(ua{sv})", code, &result));
        } else {
            g_variant_builder_clear(&result);
        }
    }
    g_object_unref(msg);
    return nullptr;
}
} // namespace
int main() {
    assert(g_getenv("GITHUB_ACTIONS") && !strcmp(g_getenv("GITHUB_ACTIONS"), "true"));
    assert(!g_getenv("EVOPARSEQ_RESTORE_PROFILE"));
    auto flags = GDBusConnectionFlags(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                      G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION);
    auto bus = g_dbus_connection_new_for_address_sync(g_getenv("DBUS_SESSION_BUS_ADDRESS"), flags,
                                                      nullptr, nullptr, nullptr);
    assert(bus);
    auto name = g_dbus_connection_call_sync(
        bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
        g_variant_new("(su)", desktop, 4u), G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 3000,
        nullptr, nullptr);
    unsigned owned = 0;
    assert(name);
    g_variant_get(name, "(u)", &owned);
    g_variant_unref(name);
    assert(owned == 1);
    // Hold the caller's connection across attempts so asynchronous Close
    // messages are delivered even when the last Portal is dropped.
    auto client = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    assert(client);
    auto id = g_dbus_connection_add_filter(bus, filter, nullptr, nullptr);
    auto run = [](Scenario next, std::string_view expected) {
        scenario = next;
        uint8_t cancel = next == Scenario::Cancelled;
        try {
            portal(60, 0, next != Scenario::View, next == Scenario::Virtual, &cancel, NoPixels{});
            assert(false);
        } catch (const std::runtime_error &error) {
            g_print("Portal test returned %s\n", error.what());
            assert(std::string_view(error.what()).find(expected) != std::string_view::npos);
        }
    };
    run(Scenario::Denied, "declined");
    run(Scenario::Partial, "keyboard and pointer authorization");
    assert(opens == 0);
    run(Scenario::View, "PipeWire remote");
    assert(devices == 2);
    run(Scenario::Virtual, "PipeWire remote");
    run(Scenario::Cancelled, "cancelled");
    for (int i = 0; i < 200 && (!cancellations || sessions < 4); ++i)
        g_usleep(5000);
    assert(devices == 3 && selections == 4 && opens == 2 && sessions == 4 && cancellations == 1);
    g_object_unref(client);
    g_dbus_connection_remove_filter(bus, id);
    g_object_unref(bus);
}
