#include "desktop.hpp"
#include <chrono>

struct Capture {
    std::unique_ptr<Source> source;
    std::unique_ptr<Encoder> encoder;
    Config cfg{};
    Bytes bytes;
    std::string error;
    template <class F> int run(F f) noexcept {
        try {
            return f();
        } catch (const std::exception &e) {
            error = e.what();
            return -1;
        }
    }
};
struct Result {
    const uint8_t *data;
    size_t size;
    const char *session;
    uint32_t node, embedded, acquire_us, encode_us;
    int32_t left, top, width, height;
    Cursor cursor;
};
extern "C" {
Capture *epq_new() noexcept { return new (std::nothrow) Capture; }
void epq_free(Capture *c) { delete c; }
const char *epq_error(Capture *c) { return c->error.c_str(); }
int epq_source(Capture *c, unsigned backend, unsigned slot, unsigned fps, unsigned mode,
               const uint8_t *cancel, const char *name, bool expand, bool timing) {
    return c->run([&] {
        c->source.reset();
        auto source = backend ? portal(fps, slot, backend == 1, mode == 2, cancel, *c->encoder)
                              : x11(slot, name, c->cfg, expand, timing);
        c->source = std::move(source);
        return 0;
    });
}
int epq_config(Capture *c, const Config *cfg, const char *path) {
    return c->run([&] {
        // Commit only after creation succeeds. The current stream survives rejection.
        c->encoder = cfg->vendor == 0x10de ? nv_encoder(*cfg, path) : va_encoder(*cfg, path);
        c->encoder->require_pq = cfg->hdr;
        c->cfg = *cfg;
        return 0;
    });
}
int epq_poll(Capture *c, Result *out, bool force, uint32_t rate) {
    return c->run([&] {
        using namespace std::chrono;
        Frame frame;
        auto &s = *c->source;
        auto start = steady_clock::now();
        if (!s.acquire(frame, 15, force)) {
            out->cursor = s.cursor();
            return 0;
        }
        struct Release {
            Source &s;
            ~Release() { s.release(); }
        } release{s};
        auto acquired = steady_clock::now();
        check(frame.width && frame.height && frame.width <= 16384 && frame.height <= 16384 &&
                  frame.planes && frame.planes <= 4,
              "invalid DMA-BUF dimensions");
        check(frame.hdr == c->encoder->require_pq, "desktop HDR metadata changed, reconnect");
        c->bytes.clear();
        c->encoder->encode(frame, force, rate, c->bytes);
        check(!c->bytes.empty(), "empty hardware bitstream");
        *out = {c->bytes.data(),
                c->bytes.size(),
                s.session.c_str(),
                s.node,
                s.embedded,
                uint32_t(duration_cast<microseconds>(acquired - start).count()),
                uint32_t(duration_cast<microseconds>(steady_clock::now() - acquired).count()),
                s.left,
                s.top,
                s.width,
                s.height,
                s.cursor()};
        return 1;
    });
}
}
