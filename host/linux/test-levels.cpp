#include "../../crates/evoparseq-core/src/linux_host/native/va_level.hpp"
#include <cassert>

int main() {
    Config c{1920, 1080, 60, 20000000, 1, 0, 0, 0, 0, 0, 0x1002};
    auto expect = [&](unsigned id, bool high = false) {
        auto level = VaLevel::choose(c);
        assert(level.id == id && level.high == high);
        assert(!id || level.ceiling >= c.bitrate);
        return level;
    };
    auto avc = expect(42);
    assert(!avc.raise(c, 62500000));
    assert(avc.raise(c, 62500001) && avc.id == 50);
    assert(!avc.raise(c, 20000000) && avc.id == 50);
    c.width = 7680;
    c.height = 4320;
    c.fps = 120;
    expect(62);
    c.fps = 240;
    expect(0);
    c.codec = 2;
    expect(0);
    c.fps = 120;
    expect(186);
    c.fps = 60;
    expect(183);
    c.fps = 15;
    expect(180);
    c.width = 3840;
    c.height = 2160;
    expect(150);
    c.fps = 60;
    auto hevc = expect(153);
    assert(!hevc.raise(c, 40000000));
    assert(hevc.raise(c, 40000001) && hevc.high && hevc.id == 153);
    assert(hevc.raise(c, 200000000) && hevc.high && hevc.id == 156);
    c.width = 5120;
    c.height = 400;
    c.fps = 30;
    expect(150);
    c.codec = 1;
    expect(50);
    c.width = 1920;
    c.height = 1080;
    c.fps = 60;
    c.codec = 3;
    auto av1 = expect(9);
    assert(av1.raise(c, 21000000) && av1.high && av1.id == 9);
    assert(av1.raise(c, 51000000) && av1.id == 12);
    assert(!av1.raise(c, 8000000) && av1.id == 12);
}
