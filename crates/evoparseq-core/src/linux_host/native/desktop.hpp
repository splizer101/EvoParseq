#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <drm_fourcc.h>
#include <memory>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>
using Bytes = std::vector<uint8_t>;
inline void check(bool condition, const char *why) {
    if (!condition)
        throw std::runtime_error(why);
}
// A missing optional XTEST or AAC runtime should not prevent startup.
struct OptionalLibrary {
    void *handle;
    explicit OptionalLibrary(const char *soname) : handle(dlopen(soname, RTLD_NOW | RTLD_LOCAL)) {}
    OptionalLibrary(const OptionalLibrary &) = delete;
    OptionalLibrary &operator=(const OptionalLibrary &) = delete;
    ~OptionalLibrary() {
        if (handle)
            dlclose(handle);
    }
    template <class F> F lookup(const char *name) const {
        return handle ? reinterpret_cast<F>(dlsym(handle, name)) : nullptr;
    }
};
struct Fd {
    int value = -1;
    Fd() = default;
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
    ~Fd() {
        if (value >= 0)
            close(value);
    }
};
// Descriptors are borrowed until Source::release. Never map the desktop into CPU memory.
struct Frame {
    unsigned width = 0, height = 0, format = 0, planes = 0;
    uint64_t modifier = DRM_FORMAT_MOD_INVALID;
    int fd[4]{};
    unsigned pitch[4]{}, offset[4]{};
    bool hdr = false;
};
struct Config {
    uint32_t width, height, fps, bitrate, codec, ten, hdr, chroma, rows, evo, vendor;
};
struct Cursor {
    int32_t x = 0, y = 0;
    uint32_t width = 0, height = 0, hot_x = 0, hot_y = 0, serial = 0;
    const uint32_t *argb = nullptr;
};
struct Source {
    int left = 0, top = 0, width = 0, height = 0;
    std::string session;
    uint32_t node = 0;
    bool embedded = false;
    virtual bool acquire(Frame &, int, bool) = 0;
    virtual void release() {}
    virtual Cursor cursor() { return {}; }
    virtual ~Source() = default;
};
struct Encoder {
    bool require_pq = false;
    // VA-API has no general query for supported import modifiers. Offer the
    // portable layouts only unless the graphics API can enumerate more.
    virtual std::vector<uint64_t> modifiers(uint32_t) const {
        return {DRM_FORMAT_MOD_LINEAR, DRM_FORMAT_MOD_INVALID};
    }
    virtual void encode(const Frame &, bool, uint32_t, Bytes &) = 0;
    virtual ~Encoder() = default;
};
std::unique_ptr<Source> portal(unsigned, unsigned, bool, bool, const uint8_t *, const Encoder &);
std::unique_ptr<Source> x11(unsigned, const char *, Config, bool, bool);
std::unique_ptr<Encoder> va_encoder(const Config &, const char *);
std::unique_ptr<Encoder> nv_encoder(const Config &, const char *);
