#include "desktop.hpp"
#include <pulse/pulseaudio.h>
#ifdef EPQ_AAC
#include <vo-aacenc/cmnMemory.h>
#include <vo-aacenc/voAAC.h>
namespace {
#ifdef EPQ_STATIC_AAC
struct AacLibrary {
    decltype(&voGetAACEncAPI) api = &voGetAACEncAPI;
    VO_MEM_OPERATOR ops{cmnMemAlloc, cmnMemFree, cmnMemSet, cmnMemCopy, cmnMemCheck, cmnMemCompare,
                        cmnMemMove};
    bool ready() const { return true; }
};
#else
struct AacLibrary : OptionalLibrary {
    AacLibrary() : OptionalLibrary("libvo-aacenc.so.0") {}
    decltype(&voGetAACEncAPI) api = lookup<decltype(api)>("voGetAACEncAPI");
    VO_MEM_OPERATOR ops{lookup<decltype(&cmnMemAlloc)>("cmnMemAlloc"),
                        lookup<decltype(&cmnMemFree)>("cmnMemFree"),
                        lookup<decltype(&cmnMemSet)>("cmnMemSet"),
                        lookup<decltype(&cmnMemCopy)>("cmnMemCopy"),
                        lookup<decltype(&cmnMemCheck)>("cmnMemCheck"),
                        lookup<decltype(&cmnMemCompare)>("cmnMemCompare"),
                        lookup<decltype(&cmnMemMove)>("cmnMemMove")};
    bool ready() const {
        return api && ops.Alloc && ops.Free && ops.Set && ops.Copy && ops.Check && ops.Compare &&
               ops.Move;
    }
};
#endif
} // namespace
extern "C" bool epq_has_aac() { return AacLibrary{}.ready(); }
#else
extern "C" bool epq_has_aac() { return false; }
#endif

// Use asynchronous PulseAudio (including PipeWire's Pulse server) so a
// suspended sink cannot strand the session when its peer disconnects.
namespace {
struct Monitor {
    pa_mainloop *loop = pa_mainloop_new();
    pa_context *ctx = nullptr;
    pa_stream *stream = nullptr;
    ~Monitor() {
        if (stream) {
            pa_stream_disconnect(stream);
            pa_stream_unref(stream);
        }
        if (ctx) {
            pa_context_disconnect(ctx);
            pa_context_unref(ctx);
        }
        if (loop)
            pa_mainloop_free(loop);
    }
    int poll(uint8_t *out, size_t cap) {
        if (pa_mainloop_iterate(loop, 0, nullptr) < 0)
            return -1;
        auto state = pa_context_get_state(ctx);
        if (!PA_CONTEXT_IS_GOOD(state))
            return -1;
        if (state != PA_CONTEXT_READY)
            return 0;
        if (!stream) {
            pa_sample_spec spec{PA_SAMPLE_S16LE, 48000, 2};
            stream = pa_stream_new(ctx, "Desktop output monitor", &spec, nullptr);
            pa_buffer_attr attr{32768, UINT32_MAX, UINT32_MAX, UINT32_MAX, 480};
            if (!stream || pa_stream_connect_record(stream, "@DEFAULT_MONITOR@", &attr,
                                                    PA_STREAM_ADJUST_LATENCY) < 0)
                return -1;
        }
        auto ready = pa_stream_get_state(stream);
        if (!PA_STREAM_IS_GOOD(ready))
            return -1;
        if (ready != PA_STREAM_READY)
            return 0;
        const void *samples = nullptr;
        size_t n = 0;
        if (pa_stream_peek(stream, &samples, &n) < 0 || n > cap || n % 4)
            return -1;
        if (!n)
            return 0;
        if (samples)
            memcpy(out, samples, n);
        else
            memset(out, 0, n);
        return pa_stream_drop(stream) < 0 ? -1 : int(n);
    }
};
struct Audio {
#ifdef EPQ_AAC
    VO_AUDIO_CODECAPI api{};
    VO_HANDLE encoder = nullptr;
    AacLibrary library;
    ~Audio() {
        if (encoder)
            api.Uninit(encoder);
    }
    bool init() {
        VO_CODEC_INIT_USERDATA data{};
        data.memflag = VO_IMF_USERMEMOPERATOR;
        data.memData = &library.ops;
        AACENC_PARAM format{48000, 160000, 2, 0};
        return library.ready() && library.api(&api) == 0 &&
               api.Init(&encoder, VO_AUDIO_CodingAAC, &data) == 0 &&
               api.SetParam(encoder, VO_PID_AAC_ENCPARAM, &format) == 0;
    }
    int encode(const uint8_t *pcm, uint8_t *out) {
        // The codec API takes mutable, aligned PCM, borrowed until GetOutputData.
        int16_t samples[2048];
        memcpy(samples, pcm, sizeof(samples));
        VO_CODECBUFFER in{}, encoded{};
        VO_AUDIO_OUTPUTINFO info{};
        in.Buffer = reinterpret_cast<VO_PBYTE>(samples);
        in.Length = sizeof(samples);
        encoded.Buffer = out;
        encoded.Length = 8192;
        if (api.SetInputData(encoder, &in) != 0 ||
            api.GetOutputData(encoder, &encoded, &info) != 0 || encoded.Length > 8192)
            return -1;
        return encoded.Length;
    }
#else
    bool init() { return false; }
    int encode(const uint8_t *, uint8_t *) { return -1; }
#endif
};
} // namespace
extern "C" {
Monitor *epq_monitor() {
    auto m = std::unique_ptr<Monitor>(new (std::nothrow) Monitor);
    if (!m || !m->loop)
        return nullptr;
    m->ctx = pa_context_new(pa_mainloop_get_api(m->loop), "EvoParseq Host");
    if (!m->ctx || pa_context_connect(m->ctx, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0)
        return nullptr;
    return m.release();
}
int epq_pcm(Monitor *m, uint8_t *out, size_t n) { return m->poll(out, n); }
void epq_monitor_free(Monitor *m) { delete m; }
Audio *epq_aac() {
    auto a = std::unique_ptr<Audio>(new (std::nothrow) Audio);
    return a && a->init() ? a.release() : nullptr;
}
int epq_encode_audio(Audio *a, const uint8_t *pcm, uint8_t *out) { return a->encode(pcm, out); }
void epq_aac_free(Audio *a) { delete a; }
}
