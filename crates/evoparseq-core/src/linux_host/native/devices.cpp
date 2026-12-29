#include "desktop.hpp"
#include <chrono>
#include <fcntl.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>

namespace {
constexpr unsigned buttons[] = {BTN_SOUTH, BTN_EAST,   BTN_WEST,  BTN_NORTH,  BTN_TL,
                                BTN_TR,    BTN_SELECT, BTN_START, BTN_THUMBL, BTN_THUMBR};
constexpr unsigned masks[] = {4096, 8192, 16384, 32768, 256, 512, 32, 16, 64, 128};
constexpr unsigned axes[] = {ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_Z, ABS_RZ, ABS_HAT0X, ABS_HAT0Y};
using Clock = std::chrono::steady_clock;
struct Pad {
    Fd fd;
    struct Effect {
        uint16_t strength = 0;
        int duration = 0;
        Clock::time_point until{};
    };
    std::array<Effect, 16> effects{};
    void set(unsigned long cmd, int value) {
        check(ioctl(fd.value, cmd, value) == 0, "uinput setup failed");
    }
    Pad() {
        fd.value = open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC);
        check(fd.value >= 0, "uinput unavailable");
        set(UI_SET_EVBIT, EV_KEY);
        set(UI_SET_EVBIT, EV_ABS);
        set(UI_SET_EVBIT, EV_FF);
        set(UI_SET_FFBIT, FF_RUMBLE);
        for (auto b : buttons)
            set(UI_SET_KEYBIT, b);
        unsigned i = 0;
        for (auto a : axes) {
            set(UI_SET_ABSBIT, a);
            uinput_abs_setup cfg{};
            cfg.code = a;
            cfg.absinfo.minimum = i < 4 ? -32768 : i < 6 ? 0 : -1;
            cfg.absinfo.maximum = i < 4 ? 32767 : i < 6 ? 255 : 1;
            check(ioctl(fd.value, UI_ABS_SETUP, &cfg) == 0, "axis setup failed");
            i++;
        }
        uinput_setup setup{};
        strcpy(setup.name, "EvoParseq Gamepad");
        setup.id = {BUS_VIRTUAL, 0x1209, 0x4550, 1};
        setup.ff_effects_max = effects.size();
        check(ioctl(fd.value, UI_DEV_SETUP, &setup) == 0, "gamepad unavailable");
        set(UI_DEV_CREATE, 0);
    }
    ~Pad() { ioctl(fd.value, UI_DEV_DESTROY); }
    uint16_t feedback() {
        input_event e{};
        auto now = Clock::now();
        for (int i = 0; i < 32 && read(fd.value, &e, sizeof(e)) == sizeof(e); i++) {
            if (e.type == EV_UINPUT && e.code == UI_FF_UPLOAD) {
                uinput_ff_upload u{};
                u.request_id = e.value;
                if (ioctl(fd.value, UI_BEGIN_FF_UPLOAD, &u))
                    continue;
                auto id = unsigned(u.effect.id);
                u.retval = -EINVAL;
                if (id < effects.size() && u.effect.type == FF_RUMBLE) {
                    auto &v = u.effect.u.rumble;
                    effects[id].strength = (v.strong_magnitude & 0xff00) | (v.weak_magnitude >> 8);
                    effects[id].duration = u.effect.replay.length;
                    u.retval = 0;
                }
                ioctl(fd.value, UI_END_FF_UPLOAD, &u);
            } else if (e.type == EV_UINPUT && e.code == UI_FF_ERASE) {
                uinput_ff_erase u{};
                u.request_id = e.value;
                if (ioctl(fd.value, UI_BEGIN_FF_ERASE, &u))
                    continue;
                if (u.effect_id < effects.size())
                    effects[u.effect_id] = {};
                ioctl(fd.value, UI_END_FF_ERASE, &u);
            } else if (e.type == EV_FF && e.code < effects.size()) {
                auto &v = effects[e.code];
                v.until = now + std::chrono::milliseconds(v.duration * std::clamp(e.value, 0, 100));
            }
        }
        uint16_t result = 0;
        for (auto &v : effects)
            if (now < v.until)
                result = std::max(result, v.strength);
        return result;
    }
};
} // namespace
extern "C" {
Pad *epq_pad_open() {
    try {
        return new Pad;
    } catch (...) {
        return nullptr;
    }
}
void epq_pad_free(Pad *p) { delete p; }
uint16_t epq_pad_feedback(Pad *p) { return p->feedback(); }
bool epq_pad_send(Pad *p, unsigned bits, const int32_t *values) {
    input_event list[19]{};
    unsigned n = 0;
    for (unsigned i = 0; i < 10; i++)
        list[n++] = {{}, EV_KEY, uint16_t(buttons[i]), !!(bits & masks[i])};
    for (unsigned i = 0; i < 8; i++)
        list[n++] = {{}, EV_ABS, uint16_t(axes[i]), values[i]};
    list[n] = {{}, EV_SYN, SYN_REPORT, 0};
    return write(p->fd.value, list, sizeof(list)) == sizeof(list);
}
}
