// nn::audio::OutputStream (el SDK de Switch 2): la salida de Wwise en MH Stories 3 (main+0x3fd1ee8). Sin ella cada
// llamada era un stub, el sink veía 0 frames libres para siempre y Wwise se quedaba en su modo suspendido ('AK
// Suspended': un paso cada 21 ms sin reloj de audio). Va sobre el AudioOut de audio.cpp (la misma salida de AAudio y su
// reloj de reserva): un AudioOut nuestro por stream, un bloque por WriteOutputStream.
//
// Semántica (la de Asterwake, dm/host/hle_audio.c, Xenoblade 2 en SDK 21.4.4): estado 0 sin abrir, 1 parado, 2 en
// marcha; FreeFrameCount = capacidad (frames de Open) menos lo que hay en cola; Write copia el bloque (float -> PCM16)
// y devuelve los frames que aceptó (0 si no caben); el evento de Open se señala al volver cada bloque (el del AudioOut).
// Interruptor sin_audio: el Open falla y Wwise sigue en su modo suspendido, como antes.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <unordered_map>

#include "nnsdk/nvn/flags.h"
#include "nnsdk/types.h"

namespace nn::os {
class SystemEvent;
}
namespace nn::util {
template <int N, typename T>
struct BitFlagSet {
    uint32_t storage[(N + 31) / 32];
};
}  // namespace nn::util

namespace nn::audio {

// Las de audio.cpp (mismas definiciones).
struct AudioOutParameter {
    int32_t sample_rate;
    uint16_t channel_count;
    uint16_t marca;
};
struct AudioOutBuffer {
    void* next;
    void* buffer;
    size_t buffer_size;
    size_t data_size;
    size_t reserved;
};
struct AudioOut {
    uint32_t handle;
};
Result OpenDefaultAudioOut(AudioOut* out, const AudioOutParameter& p);
Result OpenDefaultAudioOut(AudioOut* out, os::SystemEvent* event, const AudioOutParameter& p);
Result StartAudioOut(AudioOut* out);
void StopAudioOut(AudioOut* out);
void CloseAudioOut(AudioOut* out);
bool AppendAudioOutBuffer(AudioOut* out, AudioOutBuffer* b);
AudioOutBuffer* GetReleasedAudioOutBuffer(AudioOut* out);

struct OutputStreamType;
struct AudioDeviceName {
    char name[256];
};
struct StreamFormat {
    int32_t format;  // SampleFormat: 2 PCM16, 5 float
    int32_t channels;
    int32_t rate;
};
enum OutputStreamFlag : int {};
struct OutputStreamStatistics {  // 24 bytes, por x8 (Asterwake)
    int64_t a, b, c;
};

}  // namespace nn::audio

namespace {

using namespace nn::audio;

constexpr int kStopped = 1, kStarted = 2, kFloat = 5, kPcm16 = 2;

struct Block {
    AudioOutBuffer b{};
    int frames = 0;
    int16_t pcm[1];  // frames * channels
};

struct Stream {
    AudioOut out{};  // nuestro: la clave del AudioOut de audio.cpp
    std::mutex m;
    int channels = 2, format = kPcm16, capacity = 0, queued = 0, state = kStopped;
    uint64_t writes = 0, frames = 0, refused = 0, polls = 0, full = 0;
    int64_t last_log_ms = 0;

    void reclaim() {  // con m: los bloques que ya sonaron
        while (AudioOutBuffer* b = GetReleasedAudioOutBuffer(&out)) {
            Block* k = reinterpret_cast<Block*>(b);
            queued -= k->frames;
            free(k);
        }
    }
};

std::mutex g_m;
std::unordered_map<const void*, Stream*> g_streams;

Stream* stream_of(const void* g) {
    std::lock_guard lock(g_m);
    auto it = g_streams.find(g);
    return it == g_streams.end() ? nullptr : it->second;
}

nn::Result open(OutputStreamType* g, nn::os::SystemEvent* event, const StreamFormat& f, int frames) {
    static std::atomic<int> logged{0};
    const bool log = nvn::first_times(logged, 8);
    if (NVN_FLAG("sin_audio")) {
        if (log) printf("[audio] OpenOutputStream %p: interruptor sin_audio, falla\n", static_cast<void*>(g));
        return {0x2b9 | 1u << 9};
    }
    if ((f.format != kFloat && f.format != kPcm16) || f.channels <= 0 || frames <= 0 || (f.rate && f.rate != 48000)) {
        printf("[audio] OpenOutputStream %p: formato %d, %d canales, %d Hz, %d frames: sin soporte, falla\n",
               static_cast<void*>(g), f.format, f.channels, f.rate, frames);
        return {0x2b9 | 1u << 9};
    }
    auto* s = new Stream;
    s->channels = f.channels, s->format = f.format, s->capacity = frames;
    AudioOutParameter p{48000, static_cast<uint16_t>(f.channels), 0};
    const nn::Result r = event ? OpenDefaultAudioOut(&s->out, event, p) : OpenDefaultAudioOut(&s->out, p);
    if (r.value) {
        delete s;
        return r;
    }
    if (log)
        printf("[audio] OpenOutputStream %p: %s, %d canales, %d Hz, %d frames de capacidad%s\n", static_cast<void*>(g),
               f.format == kFloat ? "float" : "PCM16", f.channels, f.rate, frames, event ? ", con evento" : "");
    std::lock_guard lock(g_m);
    Stream*& slot = g_streams[g];
    delete slot;
    slot = s;
    return nn::ResultSuccess;
}

}  // namespace

namespace nn::audio {

void GetDefaultVirtualOutputDevice(AudioDeviceName* name) {
    if (!name) return;
    memset(name, 0, sizeof *name);
    strcpy(name->name, "AudioVirtualOutput");
}
void GetActiveAudioOutputDeviceName(AudioDeviceName* name) { GetDefaultVirtualOutputDevice(name); }

Result OpenOutputStream(OutputStreamType* g, os::SystemEvent* event, void*, unsigned long, const AudioDeviceName&,
                        const StreamFormat& f, int frames, int, util::BitFlagSet<32, OutputStreamFlag>) {
    return open(g, event, f, frames);
}
Result OpenOutputStream(OutputStreamType* g, void*, unsigned long, const AudioDeviceName&, const StreamFormat& f,
                        int frames, util::BitFlagSet<32, OutputStreamFlag>) {
    return open(g, nullptr, f, frames);
}

Result StartOutputStream(OutputStreamType* g) {
    Stream* s = stream_of(g);
    if (!s) return {0x2b9 | 1u << 9};
    s->state = kStarted;
    return StartAudioOut(&s->out);
}
void StopOutputStream(OutputStreamType* g) {
    if (Stream* s = stream_of(g)) {
        StopAudioOut(&s->out);
        s->state = kStopped;
    }
}
// Lo que no ha sonado se queda hasta que la salida lo devuelva (audio.cpp no tiene purga): solo se recoge lo devuelto.
void PurgeOutputStream(OutputStreamType* g) {
    if (Stream* s = stream_of(g)) {
        std::lock_guard lock(s->m);
        s->reclaim();
    }
}
void CloseOutputStream(OutputStreamType* g) {
    Stream* s = nullptr;
    {
        std::lock_guard lock(g_m);
        auto it = g_streams.find(g);
        if (it == g_streams.end()) return;
        s = it->second;
        g_streams.erase(it);
    }
    StopAudioOut(&s->out);
    CloseAudioOut(&s->out);
    {
        std::lock_guard lock(s->m);
        s->reclaim();
    }
    delete s;  // los bloques que la salida no devolvió ya no existen para ella (CloseAudioOut los suelta)
}

int GetOutputStreamState(const OutputStreamType* g) {
    Stream* s = stream_of(g);
    return s ? s->state : 0;
}

int GetOutputStreamFreeFrameCount(const OutputStreamType* g) {
    Stream* s = stream_of(g);
    if (!s) return 0;
    std::lock_guard lock(s->m);
    s->reclaim();
    const int n = s->capacity - s->queued;
    s->polls++;
    if (n <= 0) s->full++;
    return n > 0 ? n : 0;
}

int WriteOutputStream(OutputStreamType* g, const void* data, int frames) {
    Stream* s = stream_of(g);
    if (!s || !data || frames <= 0) return 0;
    std::lock_guard lock(s->m);
    s->reclaim();
    if (frames > s->capacity - s->queued) {
        s->refused++;
        return 0;
    }
    const size_t n = static_cast<size_t>(frames) * s->channels;
    auto* k = static_cast<Block*>(malloc(sizeof(Block) + n * sizeof(int16_t)));
    if (!k) return 0;
    new (&k->b) AudioOutBuffer{};
    if (s->format == kFloat) {
        const float* in = static_cast<const float*>(data);
        for (size_t i = 0; i < n; i++) {
            const float v = in[i] * 32767.0f;
            k->pcm[i] = static_cast<int16_t>(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : v);
        }
    } else {
        memcpy(k->pcm, data, n * sizeof(int16_t));
    }
    k->frames = frames;
    k->b.buffer = k->pcm;
    k->b.buffer_size = k->b.data_size = n * sizeof(int16_t);
    if (!AppendAudioOutBuffer(&s->out, &k->b)) {
        free(k);
        s->refused++;
        return 0;
    }
    s->queued += frames;
    s->writes++;
    s->frames += static_cast<uint64_t>(frames);
    static std::atomic<int> logged{0};
    if (s->writes == 1 || s->writes % 3000 == 0)
        if (nvn::first_times(logged, 12))
            printf("[audio] OutputStream %p: %llu escrituras (%llu frames), %llu rechazadas, sin sitio %llu de %llu veces\n",
                   static_cast<void*>(g), static_cast<unsigned long long>(s->writes),
                   static_cast<unsigned long long>(s->frames), static_cast<unsigned long long>(s->refused),
                   static_cast<unsigned long long>(s->full), static_cast<unsigned long long>(s->polls));
    return frames;
}

void SetOutputStreamGain(OutputStreamType*, float, TimeSpan) {}

OutputStreamStatistics GetOutputStreamStatistics(OutputStreamType*, bool) { return {}; }

}  // namespace nn::audio
