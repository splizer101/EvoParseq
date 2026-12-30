// Run with no arguments for pure timing tests, or against the CI dummy server.
#include "../../crates/evoparseq-core/src/linux_host/native/xrandr.hpp"
#include <cassert>

void timing() {
    Config c{1920, 1080, 60, 20000000, 1, 0, 0, 0, 0, 0, 0};
    xcb_randr_mode_info_t m{};
    m.dot_clock = 148500000;
    m.width = c.width;
    m.height = c.height;
    m.htotal = 2200;
    m.vtotal = 1125;
    assert(matches_timing(m, c));
    m.dot_clock = 148352000;
    assert(matches_timing(m, c)); // 59.94 Hz
    m.mode_flags = XCB_RANDR_MODE_FLAG_INTERLACE;
    assert(!matches_timing(m, c));
    m.mode_flags = 0;
    c.fps = 50;
    assert(!matches_timing(m, c));
    c.fps = 60;
    c.width = 1280;
    assert(!matches_timing(m, c));
    c.width = m.width;
    m.vtotal = 0;
    assert(!matches_timing(m, c));
    Extent a{1920, 1080}, b{1280, 1440}, both{1920, 1440};
    assert(a.combined(b) == both && b.combined(a) == both);
}
int main(int argc, char **argv) {
    timing();
    if (argc == 1)
        return 0;
    assert(argc == 2 && !strcmp(argv[1], "--dummy") && getenv("GITHUB_ACTIONS") &&
           !strcmp(getenv("GITHUB_ACTIONS"), "true") && getenv("DISPLAY") &&
           !strcmp(getenv("DISPLAY"), ":90"));
    Display d;
    d.open();
    auto ver = reply(
        xcb_randr_query_version_reply(d.conn, xcb_randr_query_version(d.conn, 1, 5), nullptr));
    assert(ver && ver->minor_version >= 5);
    RandrLayout baseline(d);
    Extent original{1280, 720}, expanded{2304, 768}, target{1024, 768};
    assert(baseline.size() == original && baseline.monitors(true)->nMonitors == 1);
    // Simulate an import failure after creating a logical output.
    try {
        RandrLayout l(d);
        ServerLock guard(d);
        l.add(target);
        assert(l.size() == expanded);
        auto list = l.monitors(true);
        assert(list->nMonitors == 2);
        unsigned matching = 0;
        for (auto m = xcb_randr_get_monitors_monitors_iterator(list.get()); m.rem;
             xcb_randr_monitor_info_next(&m))
            matching += l.owned(*m.data);
        assert(matching == 1);
        auto altered = l.added;
        altered.x++;
        assert(!l.owned(altered));
        throw 1;
    } catch (int) {
        assert(baseline.size() == original && baseline.monitors(true)->nMonitors == 1);
    }
    auto set = [&](RandrLayout &l, unsigned fps) {
        ServerLock guard(d);
        auto r = l.monitors(true);
        l.match({target.w, target.h, fps, 20000000, 1, 0, 0, 0, 0, 0, 0},
                *xcb_randr_get_monitors_monitors_iterator(r.get()).data, r->nMonitors);
    };
    {
        RandrLayout l(d);
        set(l, 60);
        assert(l.applied_mode && l.size() == target);
    }
    assert(baseline.size() == original);
    try {
        RandrLayout invalid(d);
        set(invalid, 237);
        assert(false);
    } catch (const std::runtime_error &) {
        assert(baseline.size() == original);
    }
    try {
        RandrLayout too_large(d);
        ServerLock guard(d);
        too_large.add({32000, 1080});
        assert(false);
    } catch (const std::runtime_error &) {
        assert(baseline.size() == original);
    }
    std::puts("RandR timing, layout, rollback and rejection tests passed");
}
