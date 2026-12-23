// Vídeo del SDK de Switch 2 (MH Stories 3): nn::movie::MediaExtractor en "media source mode", nn::movie::Buffer y
// MediaProperty, los decoders de vídeo de nn::codec (H.264, VP9, AV1, VP8) con su pool de imágenes y sus syncs
// (nn::gs::NativeSyncHandle), nvn::NativeImage (una textura RGBA8 sobre una imagen del pool) y el ThreadManager de
// nn::movie. Es otra API que la de movie.cpp (movie::Extractor/Decoder, la de Switch 1 que usan MH Rise y P3R).
//
// Cómo lo usa el reproductor del juego (OuncePlayer, main+0x259d58 en adelante):
// - Extractor: Initialize, GetEventsForMediaSourceMode (dos eventos) y su hilo 'OuncePlayer IO Thread' (main+0x11ded18)
//   espera los dos. Con el primero ("faltan datos") lee 64 KB del archivo desde su posición y llama a
//   AppendMediaSourceData (con 0 bytes al llegar al final). Con el segundo ("salta") pide la posición nueva con
//   GetMediaSourceModeSeekPosition. Luego SetUpMediaSourceMode, que aquí abre un AMediaExtractor cuya fuente de datos
//   son esos trozos (source_read pide lo que falta y espera a que el hilo del juego lo añada).
// - Pistas: GetTrackCount, GetTrackProperties (claves de MediaFormat de Android: "mime", "width", "max-input-size",
//   "color-range"…), GetTrackMimeType (0 H.264, 1 VP9, 3 AV1, 4 VP8: el índice de las tablas de main+0x3ed2240),
//   GetTrackConfiguration, SelectTrack, Start.
// - Muestras: cada vez que señala el evento "hay muestra" de la pista (y el del decoder, "admite entrada") el juego
//   lo limpia, suma uno a su contador y lee una (main+0x82e150): ReadSamples, y la manda al decoder. Así que cada
//   señal es una muestra: se vuelve a señalar al leer cada una. Fin de stream: el resultado 0x40100 (el juego pone él
//   el flag 8). 0x40300: el buffer es pequeño (lo agranda con GetSampleBufferSize).
// - Decoder: Register…DecoderBuffer de cada frame y Acquire…OutputBuffer, que da un sync (NativeSyncHandle) que se
//   señala cuando el decoder ha escrito ese buffer. Los buffers se llenan en el orden en que se entregan (registro o
//   Release); el hilo 'OuncePlayer Decoder Handler' mira el sync del primero con nn::gs::TryWaitNativeSync y pide sus
//   propiedades (tamaño, tiempo, fin de stream). El frame se lee con ReadDecoderOutputImageRgba/Nv12 (copia) o se
//   muestra con una textura de nvn::NativeImage sobre la imagen (RGBA8).
// Sin decoder (no hay MediaCodec para el formato, o el interruptor saltar_videos): cada buffer pedido se entrega
// enseguida como fin de stream, y el juego da el vídeo por terminado.
// El audio de los vídeos no se enseña (el juego lo decodificaría con nn::codec::AacDecoder, que no existe aquí): sin
// pista de audio el reproductor sigue el reloj del vídeo. Interruptor video_audio: enseñarla.

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaDataSource.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "nnsdk/nvn/flags.h"
#include "nnsdk/os.h"
#include "nnsdk/types.h"

namespace nn::os {
void InitializeMultiWaitHolder(MultiWaitHolderType* h, SystemEventType* e);
Result CreateThread(ThreadType* t, ThreadFunction fn, void* arg, void* stack, size_t stack_size, int priority);
void SetThreadName(ThreadType* type, const char* name);
}  // namespace nn::os

namespace nvn {
void note_cpu_flush(uint64_t address, uint64_t size);
}

extern "C" {
void nvnMemoryPoolBuilderSetDefaults(void* b);
void nvnMemoryPoolBuilderSetDevice(void* b, void* device);
void nvnMemoryPoolBuilderSetStorage(void* b, void* storage, size_t size);
void nvnMemoryPoolBuilderSetFlags(void* b, int flags);
int nvnMemoryPoolInitialize(void* pool, const void* b);
void nvnTextureBuilderSetDefaults(void* b);
void nvnTextureBuilderSetDevice(void* b, void* device);
void nvnTextureBuilderSetFlags(void* b, int flags);
void nvnTextureBuilderSetTarget(void* b, int target);
void nvnTextureBuilderSetFormat(void* b, int format);
void nvnTextureBuilderSetSize2D(void* b, int w, int h);
void nvnTextureBuilderSetStride(void* b, int64_t stride);
void nvnTextureBuilderSetStorage(void* b, void* pool, int64_t offset);
int nvnTextureInitialize(void* texture, const void* b);
}

namespace {

constexpr uint32_t kResultEndOfStream = 0x40100;    // main+0x82e198: (r & 0x3fffff) == 0x40100
constexpr uint32_t kResultBufferTooSmall = 0x40300;  // main+0x82e1a8: agranda el buffer
constexpr uint32_t kResultFailed = 0x40500;

int64_t now_ms() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

bool log_first(std::atomic<int>& n, int max) { return n.fetch_add(1, std::memory_order_relaxed) < max; }

// Un SystemEvent nuestro (el juego solo lo espera y lo limpia): memoria propia, nunca se libera.
nn::os::SystemEventType* new_event() {
    auto* e = static_cast<nn::os::SystemEventType*>(calloc(1, 0x100));
    nnsdk::create_system_event(e, false, false);
    return e;
}
void signal_event(nn::os::SystemEventType* e) {
    if (e) nnsdk::signal_system_event(e);
}

std::shared_ptr<AMediaFormat> share(AMediaFormat* f) {
    return std::shared_ptr<AMediaFormat>(f, [](AMediaFormat* p) {
        if (p) AMediaFormat_delete(p);
    });
}

// El tipo de pista de GetTrackMimeType: el índice de las tablas de saltos de main+0x3ed2240 (decoders de vídeo).
int mime_type_of(const std::string& mime) {
    if (mime == "video/avc") return 0;
    if (mime == "video/x-vnd.on2.vp9") return 1;
    if (mime == "video/hevc") return 2;
    if (mime == "video/av01") return 3;
    if (mime == "video/x-vnd.on2.vp8") return 4;
    if (mime == "audio/mp4a-latm") return 5;
    if (mime == "audio/opus") return 6;
    if (mime == "audio/vorbis") return 7;
    return 8;
}
const char* mime_of_codec(int codec) {
    switch (codec) {
    case 0: return "video/avc";
    case 1: return "video/x-vnd.on2.vp9";
    case 3: return "video/av01";
    case 4: return "video/x-vnd.on2.vp8";
    default: return "video/avc";
    }
}

// La última pista de vídeo que abrió un extractor, por tipo: el decoder la usa para configurar MediaCodec (csd-0/csd-1,
// el SPS/PPS de H.264), que el juego no le pasa entera.
std::mutex g_formats_m;
std::map<int, std::shared_ptr<AMediaFormat>> g_last_video_format;
// El extractor no pudo abrir el vídeo y enseñó una pista de vídeo vacía: el próximo decoder lo da por terminado.
std::atomic<bool> g_phantom_pending{false};

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------
// nn::movie: Buffer, MediaProperty, MediaExtractor
// ---------------------------------------------------------------------------------------------------------------------

namespace nn::movie {

enum MediaMimeType : int {};
enum SeekMode : int {};
enum BufferFlags : int {};

// 40 bytes: el juego reserva 0x28 y los pone a cero antes del constructor (main+0x82e314).
class Buffer {
public:
    Buffer();
    Result GetBuffer(void** data, unsigned long* capacity, unsigned long* filled) const;
    Result GetBufferCapacity(unsigned long* out) const;
    Result GetBufferFlags(BufferFlags* out) const;
    Result GetFilledBufferSize(unsigned long* out) const;
    Result GetTimeStamp(TimeSpan* out) const;
    Result SetBuffer(void* data, unsigned long capacity, unsigned long filled);
    Result SetBufferFlags(BufferFlags flags);
    Result SetFilledBufferSize(unsigned long size);
    Result SetTimeStamp(TimeSpan t);

    void* data_ = nullptr;
    uint64_t capacity_ = 0;
    uint64_t filled_ = 0;
    int64_t time_ns_ = 0;
    int32_t flags_ = 0;
};
static_assert(sizeof(Buffer) <= 0x28);

Buffer::Buffer() {}
Result Buffer::GetBuffer(void** data, unsigned long* capacity, unsigned long* filled) const {
    if (data) *data = data_;
    if (capacity) *capacity = capacity_;
    if (filled) *filled = filled_;
    return ResultSuccess;
}
Result Buffer::GetBufferCapacity(unsigned long* out) const {
    if (out) *out = capacity_;
    return ResultSuccess;
}
Result Buffer::GetBufferFlags(BufferFlags* out) const {
    if (out) *out = static_cast<BufferFlags>(flags_);
    return ResultSuccess;
}
Result Buffer::GetFilledBufferSize(unsigned long* out) const {
    if (out) *out = filled_;
    return ResultSuccess;
}
Result Buffer::GetTimeStamp(TimeSpan* out) const {
    if (out) out->ns = time_ns_;
    return ResultSuccess;
}
Result Buffer::SetBuffer(void* data, unsigned long capacity, unsigned long filled) {
    data_ = data;
    capacity_ = capacity;
    filled_ = std::min<uint64_t>(filled, capacity);
    flags_ = 0;
    return ResultSuccess;
}
Result Buffer::SetBufferFlags(BufferFlags flags) {
    flags_ = flags;
    return ResultSuccess;
}
Result Buffer::SetFilledBufferSize(unsigned long size) {
    filled_ = std::min<uint64_t>(size, capacity_);
    return ResultSuccess;
}
Result Buffer::SetTimeStamp(TimeSpan t) {
    time_ns_ = t.ns;
    return ResultSuccess;
}

// El juego la reserva (0x608 bytes, main+0x25a4b4, o en la pila) y no tiene destructor: el estado va en una tabla por
// dirección. Lo que se lee: primero lo que el juego puso con Set*, luego el formato de la pista (AMediaFormat).
class MediaProperty {
public:
    MediaProperty();
    void Clear();
    bool ContainsKey(const char* key) const;
    bool GetInt32(int* out, const char* key) const;
    bool GetInt64(long* out, const char* key) const;
    bool GetSize(unsigned long* out, const char* key) const;
    bool GetString(char* out, int size, const char* key) const;
    void SetInt32(const char* key, int value);
    void SetInt64(const char* key, long value);
    void SetSize(const char* key, unsigned long value);
    void SetString(const char* key, const char* value, int size);
};

}  // namespace nn::movie

namespace {

struct PropValue {
    bool is_string = false;
    int64_t number = 0;
    std::string text;
};
struct PropState {
    std::map<std::string, PropValue> values;
    std::shared_ptr<AMediaFormat> format;
};
std::mutex g_props_m;
std::unordered_map<const void*, PropState> g_props;

PropState& props_of(const void* p) { return g_props[p]; }

bool prop_number(const void* p, const char* key, int64_t* out) {
    std::lock_guard lock(g_props_m);
    auto it = g_props.find(p);
    if (it == g_props.end() || !key) return false;
    auto v = it->second.values.find(key);
    if (v != it->second.values.end()) {
        if (v->second.is_string) return false;
        *out = v->second.number;
        return true;
    }
    AMediaFormat* f = it->second.format.get();
    if (!f) return false;
    int32_t i32;
    int64_t i64;
    size_t sz;
    float fl;
    if (AMediaFormat_getInt32(f, key, &i32)) return *out = i32, true;
    if (AMediaFormat_getInt64(f, key, &i64)) return *out = i64, true;
    if (AMediaFormat_getSize(f, key, &sz)) return *out = static_cast<int64_t>(sz), true;
    if (AMediaFormat_getFloat(f, key, &fl)) return *out = static_cast<int64_t>(fl + 0.5f), true;
    // Android las guarda con otro nombre.
    if (!strcmp(key, "duration-us") && AMediaFormat_getInt64(f, "durationUs", &i64)) return *out = i64, true;
    if (!strcmp(key, "video-frame-count") && AMediaFormat_getInt32(f, "frame-count", &i32)) return *out = i32, true;
    return false;
}

std::atomic<int> g_prop_logs{0};
void log_prop(const char* what, const char* key, bool ok, int64_t v) {
    if (log_first(g_prop_logs, 120))
        printf("[movie2] MediaProperty::%s(\"%s\") -> %s %lld\n", what, key ? key : "", ok ? "sí" : "no",
               static_cast<long long>(v));
}

}  // namespace

namespace nn::movie {

MediaProperty::MediaProperty() {
    std::lock_guard lock(g_props_m);
    props_of(this) = PropState{};
}
void MediaProperty::Clear() {
    std::lock_guard lock(g_props_m);
    props_of(this) = PropState{};
}
bool MediaProperty::ContainsKey(const char* key) const {
    int64_t v;
    if (prop_number(this, key, &v)) return true;
    char s[8];
    return GetString(s, sizeof s, key);
}
bool MediaProperty::GetInt32(int* out, const char* key) const {
    int64_t v = 0;
    const bool ok = prop_number(this, key, &v);
    if (ok && out) *out = static_cast<int>(v);
    log_prop("GetInt32", key, ok, v);
    return ok;
}
bool MediaProperty::GetInt64(long* out, const char* key) const {
    int64_t v = 0;
    const bool ok = prop_number(this, key, &v);
    if (ok && out) *out = v;
    log_prop("GetInt64", key, ok, v);
    return ok;
}
bool MediaProperty::GetSize(unsigned long* out, const char* key) const {
    int64_t v = 0;
    const bool ok = prop_number(this, key, &v);
    if (ok && out) *out = static_cast<unsigned long>(v);
    log_prop("GetSize", key, ok, v);
    return ok;
}
bool MediaProperty::GetString(char* out, int size, const char* key) const {
    std::string s;
    bool ok = false;
    {
        std::lock_guard lock(g_props_m);
        auto it = g_props.find(this);
        if (it != g_props.end() && key) {
            auto v = it->second.values.find(key);
            if (v != it->second.values.end()) {
                ok = v->second.is_string;
                s = v->second.text;
            } else if (it->second.format) {
                const char* c = nullptr;
                if (AMediaFormat_getString(it->second.format.get(), key, &c) && c) ok = true, s = c;
            }
        }
    }
    if (ok && out && size > 0) {
        const size_t n = std::min<size_t>(s.size(), static_cast<size_t>(size) - 1);
        memcpy(out, s.data(), n);
        out[n] = 0;
    }
    if (log_first(g_prop_logs, 120))
        printf("[movie2] MediaProperty::GetString(\"%s\") -> %s\n", key ? key : "", ok ? s.c_str() : "(no)");
    return ok;
}
void MediaProperty::SetInt32(const char* key, int value) { SetInt64(key, value); }
void MediaProperty::SetInt64(const char* key, long value) {
    if (!key) return;
    std::lock_guard lock(g_props_m);
    PropValue& v = props_of(this).values[key];
    v.is_string = false;
    v.number = value;
}
void MediaProperty::SetSize(const char* key, unsigned long value) { SetInt64(key, static_cast<long>(value)); }
void MediaProperty::SetString(const char* key, const char* value, int size) {
    if (!key) return;
    std::lock_guard lock(g_props_m);
    PropValue& v = props_of(this).values[key];
    v.is_string = true;
    v.text = value ? std::string(value, strnlen(value, size > 0 ? static_cast<size_t>(size) : 4096)) : std::string();
}

Result Initialize() { return ResultSuccess; }
// El juego aborta si no da cero (main+0x25f548): es un Result.
Result IsInitialized() { return ResultSuccess; }

class MediaExtractor {
public:
    MediaExtractor();
    ~MediaExtractor();
    Result Initialize(void* work, unsigned long work_size, unsigned long cache_size);
    Result Finalize();
    Result SetUpMediaSourceMode();
    Result GetEventsForMediaSourceMode(os::SystemEventType** data_needed, os::SystemEventType** seek_needed);
    Result AppendMediaSourceData(const void* data, unsigned long size);
    Result GetMediaSourceModeSeekPosition(long* position);
    Result GetTrackCount(int* count);
    Result GetTrackProperties(MediaProperty* out, int track);
    Result GetTrackMimeType(MediaMimeType* out, int track);
    Result GetTrackConfigurationSize(unsigned long* size, int track);
    Result GetTrackConfiguration(void* out, unsigned long size, int track);
    Result SelectTrack(int track);
    Result Start();
    Result Stop();
    Result SeekTo(TimeSpan time, SeekMode mode);
    Result GetSeekCompletedEvent(os::SystemEventType** out);
    Result GetSampleAvailableEvent(os::SystemEventType** out, int track);
    Result GetSampleBufferSize(unsigned long* size, int track);
    Result ReadSamples(Buffer* buffer, int track);
    void add_phantom();

    struct Impl;
    Impl* impl_;
};
static_assert(sizeof(MediaExtractor) <= 0x50);  // el juego reserva 0x50 (main+0x259d8c)

}  // namespace nn::movie

namespace {

struct Sample {
    std::vector<uint8_t> bytes;
    int64_t time_us = 0;
    uint32_t flags = 0;
};

struct Track {
    int android_index = -1;
    std::shared_ptr<AMediaFormat> format;
    std::string mime;
    int64_t max_input = 0;
    bool selected = false;
    bool eos_given = false;  // ya devolvió fin de stream: no se vuelve a señalar su evento
    bool phantom = false;    // no hay vídeo que leer (el extractor no lo abrió): solo fin de stream
    std::deque<Sample> queue;
    nn::os::SystemEventType* available = nullptr;
};

// Los bytes del archivo que el juego va añadiendo: una ventana [base, base + bytes.size()).
struct Stream {
    std::mutex m;
    std::condition_variable cv;
    int64_t base = 0;
    std::vector<uint8_t> bytes;
    bool eof = false;
    int64_t size = -1;          // conocido al llegar al final
    bool seek_pending = false;  // se pidió saltar y el juego aún no preguntó a dónde
    int64_t seek_to = 0;
    bool want_data = false;     // hay una petición de datos sin contestar
    int64_t read_end = 0;       // hasta dónde ha leído el extractor (para pedir por delante)
    bool closed = false;
    bool logged_magic = false;
    int requests = 0, appends = 0, seeks = 0;
    nn::os::SystemEventType* data_needed = nullptr;
    nn::os::SystemEventType* seek_needed = nullptr;
    std::atomic<int> refs{2};  // el extractor y el close del framework

    void release() {
        if (--refs == 0) delete this;
    }

    // Con m tomado: pide más datos si no hay una petición pendiente.
    void request_data() {
        if (want_data || eof || closed) return;
        want_data = true;
        requests++;
        signal_event(data_needed);
    }
};

constexpr int64_t kKeepBehind = 4 << 20, kTrimAt = 24 << 20, kReadAhead = 2 << 20, kSeekForward = 1 << 20;

ssize_t stream_read(void* user, off64_t offset, void* out, size_t size) {
    auto* s = static_cast<Stream*>(user);
    if (size == 0) return 0;
    std::unique_lock lock(s->m);
    const int64_t deadline = now_ms() + 8000;
    while (!s->closed) {
        const int64_t end = s->base + static_cast<int64_t>(s->bytes.size());
        if (!s->seek_pending && offset >= s->base && offset < end) {
            const size_t n = std::min<size_t>(size, static_cast<size_t>(end - offset));
            memcpy(out, s->bytes.data() + (offset - s->base), n);
            s->read_end = std::max<int64_t>(s->read_end, offset + static_cast<int64_t>(n));
            if (end - s->read_end < kReadAhead) s->request_data();
            return static_cast<ssize_t>(n);
        }
        if (!s->seek_pending && s->eof && offset >= end) return -1;
        if (!s->seek_pending && (offset < s->base || offset > end + kSeekForward)) {
            // Fuera de la ventana: que el juego salte ahí (y descartar lo que aún traiga de antes).
            s->seek_pending = true;
            s->seek_to = offset;
            s->base = offset;
            s->bytes.clear();
            s->eof = false;
            s->want_data = false;
            s->read_end = offset;
            s->seeks++;
            if (s->seeks <= 20) printf("[movie2] el extractor lee en %lld: se pide al juego que salte ahí\n", static_cast<long long>(offset));
            signal_event(s->seek_needed);
        } else if (!s->seek_pending) {
            s->request_data();
        }
        if (now_ms() > deadline) {
            printf("[movie2] el juego no trae los bytes de %lld (+%zu) en 8 s: error de lectura\n",
                   static_cast<long long>(offset), size);
            return -1;
        }
        s->cv.wait_for(lock, std::chrono::milliseconds(50));
    }
    return -1;
}

ssize_t stream_size(void* user) {
    auto* s = static_cast<Stream*>(user);
    std::lock_guard lock(s->m);
    return s->size;
}

void stream_close(void* user) { static_cast<Stream*>(user)->release(); }

}  // namespace

namespace nn::movie {

struct MediaExtractor::Impl {
    Stream* stream = nullptr;
    AMediaDataSource* source = nullptr;
    AMediaExtractor* ex = nullptr;
    std::mutex m;  // el extractor y las pistas (no la ventana de bytes)
    std::vector<Track> tracks;  // las que se enseñan al juego
    os::SystemEventType* seek_done = nullptr;
    bool started = false;
    bool all_eos = false;
    int reads = 0;

    Track* track(int i) { return i >= 0 && i < static_cast<int>(tracks.size()) ? &tracks[i] : nullptr; }

    // Saca muestras del extractor hasta que la pista tenga una (las de otras pistas elegidas se guardan en su cola).
    bool fill(Track& t) {
        if (t.phantom || !ex) return false;
        while (t.queue.empty() && !all_eos) {
            const ssize_t index = AMediaExtractor_getSampleTrackIndex(ex);
            if (index < 0) {
                all_eos = true;
                break;
            }
            const ssize_t size = AMediaExtractor_getSampleSize(ex);
            Track* dst = nullptr;
            for (Track& o : tracks)
                if (o.android_index == index && o.selected) dst = &o;
            if (dst && size >= 0) {
                Sample s;
                s.bytes.resize(static_cast<size_t>(size));
                const ssize_t n = size ? AMediaExtractor_readSampleData(ex, s.bytes.data(), s.bytes.size()) : 0;
                if (n < 0) {
                    all_eos = true;
                    break;
                }
                s.bytes.resize(static_cast<size_t>(n));
                s.time_us = AMediaExtractor_getSampleTime(ex);
                s.flags = AMediaExtractor_getSampleFlags(ex);
                dst->queue.push_back(std::move(s));
            }
            if (!AMediaExtractor_advance(ex)) all_eos = true;
        }
        return !t.queue.empty();
    }

    void close() {
        if (ex) AMediaExtractor_delete(ex);
        ex = nullptr;
        if (source) AMediaDataSource_delete(source);
        source = nullptr;
        if (stream) {
            {
                std::lock_guard lock(stream->m);
                stream->closed = true;
            }
            stream->cv.notify_all();
            stream->release();
        }
        stream = nullptr;
        tracks.clear();
    }
};

MediaExtractor::MediaExtractor() : impl_(new Impl) {}
MediaExtractor::~MediaExtractor() {
    Finalize();
    delete impl_;
    impl_ = nullptr;
}

Result MediaExtractor::Initialize(void*, unsigned long work_size, unsigned long cache_size) {
    std::lock_guard lock(impl_->m);
    impl_->close();
    impl_->stream = new Stream;
    impl_->stream->data_needed = new_event();
    impl_->stream->seek_needed = new_event();
    if (!impl_->seek_done) impl_->seek_done = new_event();
    impl_->started = impl_->all_eos = false;
    printf("[movie2] MediaExtractor %p: Initialize (trabajo %lu KB, caché %lu KB)\n", this, work_size >> 10, cache_size >> 10);
    return ResultSuccess;
}

Result MediaExtractor::Finalize() {
    if (!impl_) return ResultSuccess;
    std::lock_guard lock(impl_->m);
    if (impl_->ex || impl_->stream) printf("[movie2] MediaExtractor %p: Finalize tras %d muestras\n", this, impl_->reads);
    impl_->close();
    return ResultSuccess;
}

Result MediaExtractor::GetEventsForMediaSourceMode(os::SystemEventType** data_needed, os::SystemEventType** seek_needed) {
    if (!impl_->stream) Initialize(nullptr, 0, 0);
    if (data_needed) *data_needed = impl_->stream->data_needed;
    if (seek_needed) *seek_needed = impl_->stream->seek_needed;
    return ResultSuccess;
}

Result MediaExtractor::AppendMediaSourceData(const void* data, unsigned long size) {
    Stream* s = impl_->stream;
    if (!s) return {kResultFailed};
    {
        std::lock_guard lock(s->m);
        s->want_data = false;
        s->appends++;
        if (s->seek_pending) {
            // Bytes de antes del salto (el juego aún no ha preguntado a dónde): se tiran.
        } else if (!size || !data) {
            s->eof = true;
            s->size = s->base + static_cast<int64_t>(s->bytes.size());
            printf("[movie2] fin del archivo de vídeo: %lld bytes\n", static_cast<long long>(s->size));
        } else {
            if (!s->logged_magic && s->base == 0 && s->bytes.empty()) {
                s->logged_magic = true;
                const auto* p = static_cast<const uint8_t*>(data);
                printf("[movie2] primeros bytes del vídeo:");
                for (unsigned long i = 0; i < std::min<unsigned long>(size, 16); i++) printf(" %02x", p[i]);
                printf("\n");
            }
            const auto* p = static_cast<const uint8_t*>(data);
            s->bytes.insert(s->bytes.end(), p, p + size);
            // Lo ya leído muy atrás sobra (una lectura de ahí salta).
            if (static_cast<int64_t>(s->bytes.size()) > kTrimAt) {
                const int64_t drop = std::max<int64_t>(0, (s->read_end - s->base) - kKeepBehind);
                if (drop > 0) {
                    s->bytes.erase(s->bytes.begin(), s->bytes.begin() + drop);
                    s->base += drop;
                }
            }
            const int64_t end = s->base + static_cast<int64_t>(s->bytes.size());
            if (end - s->read_end < kReadAhead) s->request_data();
        }
    }
    s->cv.notify_all();
    return ResultSuccess;
}

Result MediaExtractor::GetMediaSourceModeSeekPosition(long* position) {
    Stream* s = impl_->stream;
    if (!s) return {kResultFailed};
    {
        std::lock_guard lock(s->m);
        if (position) *position = s->seek_to;
        s->seek_pending = false;
        s->request_data();
    }
    s->cv.notify_all();
    return ResultSuccess;
}

Result MediaExtractor::SetUpMediaSourceMode() {
    std::lock_guard lock(impl_->m);
    Stream* s = impl_->stream;
    if (!s) return {kResultFailed};
    s->refs++;  // el close del framework
    impl_->source = AMediaDataSource_new();
    AMediaDataSource_setUserdata(impl_->source, s);
    AMediaDataSource_setReadAt(impl_->source, stream_read);
    AMediaDataSource_setGetSize(impl_->source, stream_size);
    AMediaDataSource_setClose(impl_->source, stream_close);
    impl_->ex = AMediaExtractor_new();
    const int64_t t0 = now_ms();
    const media_status_t r = AMediaExtractor_setDataSourceCustom(impl_->ex, impl_->source);
    {
        std::lock_guard sl(s->m);
        printf("[movie2] SetUpMediaSourceMode: %d en %lld ms (%d peticiones de datos, %d trozos, %d saltos)\n", r,
               static_cast<long long>(now_ms() - t0), s->requests, s->appends, s->seeks);
    }
    if (r != AMEDIA_OK) {
        printf("[movie2] el extractor no reconoce el vídeo (%d): se salta\n", r);
        AMediaExtractor_delete(impl_->ex);
        impl_->ex = nullptr;
        add_phantom();
        return ResultSuccess;
    }
    const bool with_audio = NVN_FLAG("video_audio");
    const size_t n = AMediaExtractor_getTrackCount(impl_->ex);
    for (size_t i = 0; i < n; i++) {
        auto f = share(AMediaExtractor_getTrackFormat(impl_->ex, i));
        const char* mime = nullptr;
        AMediaFormat_getString(f.get(), AMEDIAFORMAT_KEY_MIME, &mime);
        const std::string m = mime ? mime : "";
        printf("[movie2]   pista %zu: %s\n", i, AMediaFormat_toString(f.get()));
        const bool video = m.rfind("video/", 0) == 0, audio = m.rfind("audio/", 0) == 0;
        if (!video && !(audio && with_audio)) {
            printf("[movie2]   (la pista %zu no se enseña al juego)\n", i);
            continue;
        }
        Track t;
        t.android_index = static_cast<int>(i);
        t.format = f;
        t.mime = m;
        int32_t max_input = 0;
        if (AMediaFormat_getInt32(f.get(), AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, &max_input)) t.max_input = max_input;
        t.available = new_event();
        if (video) {
            std::lock_guard fl(g_formats_m);
            g_last_video_format[mime_type_of(m)] = f;
        }
        impl_->tracks.push_back(std::move(t));
    }
    bool any_video = false;
    for (const Track& t : impl_->tracks) any_video |= t.mime.rfind("video/", 0) == 0;
    if (!any_video) {
        printf("[movie2] el vídeo no trae pista de vídeo: se salta\n");
        add_phantom();
    }
    return ResultSuccess;
}

// Sin pistas el reproductor del juego espera para siempre (main+0x82dc2c, sin decoders gira sin fin): una pista de
// vídeo vacía, que da fin de stream enseguida, y un decoder que entrega el fin de stream, y el vídeo termina.
void MediaExtractor::add_phantom() {
    Track t;
    t.phantom = true;
    t.mime = "video/avc";
    t.format = share(AMediaFormat_new());
    AMediaFormat_setString(t.format.get(), AMEDIAFORMAT_KEY_MIME, "video/avc");
    AMediaFormat_setInt32(t.format.get(), AMEDIAFORMAT_KEY_WIDTH, 1280);
    AMediaFormat_setInt32(t.format.get(), AMEDIAFORMAT_KEY_HEIGHT, 720);
    AMediaFormat_setInt32(t.format.get(), "frame-rate", 30);
    AMediaFormat_setInt64(t.format.get(), "duration-us", 0);
    t.max_input = 1 << 20;
    t.available = new_event();
    impl_->tracks.push_back(std::move(t));
    g_phantom_pending = true;
}

Result MediaExtractor::GetTrackCount(int* count) {
    std::lock_guard lock(impl_->m);
    if (count) *count = static_cast<int>(impl_->tracks.size());
    printf("[movie2] GetTrackCount: %zu\n", impl_->tracks.size());
    return ResultSuccess;
}

Result MediaExtractor::GetTrackProperties(MediaProperty* out, int index) {
    std::lock_guard lock(impl_->m);
    Track* t = impl_->track(index);
    if (!t || !out) return {kResultFailed};
    auto copy = share(AMediaFormat_new());
    AMediaFormat_copy(copy.get(), t->format.get());
    int32_t v, w = 0, h = 0;
    AMediaFormat_getInt32(copy.get(), AMEDIAFORMAT_KEY_WIDTH, &w);
    AMediaFormat_getInt32(copy.get(), AMEDIAFORMAT_KEY_HEIGHT, &h);
    // Lo que el juego exige (main+0x25a570: sin ellas aborta) y el extractor no siempre trae.
    if (t->mime.rfind("video/", 0) == 0) {
        if (!AMediaFormat_getInt32(copy.get(), "color-range", &v)) AMediaFormat_setInt32(copy.get(), "color-range", 2);
        if (!AMediaFormat_getInt32(copy.get(), "color-standard", &v))
            AMediaFormat_setInt32(copy.get(), "color-standard", h >= 720 ? 1 : 4);
        if (!AMediaFormat_getInt32(copy.get(), "color-transfer", &v)) AMediaFormat_setInt32(copy.get(), "color-transfer", 3);
        if (!AMediaFormat_getInt32(copy.get(), "max-width", &v)) AMediaFormat_setInt32(copy.get(), "max-width", w);
        if (!AMediaFormat_getInt32(copy.get(), "max-height", &v)) AMediaFormat_setInt32(copy.get(), "max-height", h);
        float fr;
        if (!AMediaFormat_getInt32(copy.get(), "frame-rate", &v)) {
            AMediaFormat_setInt32(copy.get(), "frame-rate",
                                  AMediaFormat_getFloat(copy.get(), "frame-rate", &fr) ? static_cast<int>(fr + 0.5f) : 30);
        }
    }
    if (!AMediaFormat_getInt32(copy.get(), AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, &v))
        AMediaFormat_setInt32(copy.get(), AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, std::max(w * h * 3 / 2, 1 << 20));
    std::lock_guard pl(g_props_m);
    PropState& p = props_of(out);
    p.values.clear();
    p.format = copy;
    return ResultSuccess;
}

Result MediaExtractor::GetTrackMimeType(MediaMimeType* out, int index) {
    std::lock_guard lock(impl_->m);
    Track* t = impl_->track(index);
    if (!t || !out) return {kResultFailed};
    *reinterpret_cast<int32_t*>(out) = mime_type_of(t->mime);
    printf("[movie2] GetTrackMimeType(%d): %s -> %d\n", index, t->mime.c_str(), mime_type_of(t->mime));
    return ResultSuccess;
}

namespace {
std::vector<uint8_t> track_config(AMediaFormat* f) {
    std::vector<uint8_t> out;
    for (const char* key : {"csd-0", "csd-1", "csd-2"}) {
        void* data = nullptr;
        size_t size = 0;
        if (AMediaFormat_getBuffer(f, key, &data, &size) && data && size) {
            const auto* p = static_cast<const uint8_t*>(data);
            out.insert(out.end(), p, p + size);
        }
    }
    return out;
}
}  // namespace

Result MediaExtractor::GetTrackConfigurationSize(unsigned long* size, int index) {
    std::lock_guard lock(impl_->m);
    Track* t = impl_->track(index);
    if (!t || !size) return {kResultFailed};
    *size = track_config(t->format.get()).size();
    return ResultSuccess;
}

Result MediaExtractor::GetTrackConfiguration(void* out, unsigned long size, int index) {
    std::lock_guard lock(impl_->m);
    Track* t = impl_->track(index);
    if (!t) return {kResultFailed};
    const auto c = track_config(t->format.get());
    if (out && size) memcpy(out, c.data(), std::min<size_t>(size, c.size()));
    return ResultSuccess;
}

Result MediaExtractor::SelectTrack(int index) {
    std::lock_guard lock(impl_->m);
    Track* t = impl_->track(index);
    if (!t) return {kResultFailed};
    if (!t->selected && impl_->ex && !t->phantom) AMediaExtractor_selectTrack(impl_->ex, t->android_index);
    t->selected = true;
    printf("[movie2] SelectTrack(%d) (pista %d de Android, %s)\n", index, t->android_index, t->mime.c_str());
    return ResultSuccess;
}

Result MediaExtractor::Start() {
    std::lock_guard lock(impl_->m);
    impl_->started = true;
    for (Track& t : impl_->tracks)
        if (t.selected) signal_event(t.available);
    printf("[movie2] Start\n");
    return ResultSuccess;
}

Result MediaExtractor::Stop() {
    std::lock_guard lock(impl_->m);
    printf("[movie2] Stop tras %d muestras\n", impl_->reads);
    impl_->started = false;
    return ResultSuccess;
}

Result MediaExtractor::SeekTo(TimeSpan time, SeekMode mode) {
    {
        std::lock_guard lock(impl_->m);
        if (impl_->ex) AMediaExtractor_seekTo(impl_->ex, time.ns / 1000, AMEDIAEXTRACTOR_SEEK_PREVIOUS_SYNC);
        impl_->all_eos = false;
        for (Track& t : impl_->tracks) {
            t.queue.clear();
            t.eos_given = false;
            if (t.selected && impl_->started) signal_event(t.available);
        }
        printf("[movie2] SeekTo %lld ms (modo %d)\n", static_cast<long long>(time.ns / 1000000), static_cast<int>(mode));
    }
    signal_event(impl_->seek_done);
    return ResultSuccess;
}

Result MediaExtractor::GetSeekCompletedEvent(os::SystemEventType** out) {
    std::lock_guard lock(impl_->m);
    if (!impl_->seek_done) impl_->seek_done = new_event();
    if (out) *out = impl_->seek_done;
    return ResultSuccess;
}

Result MediaExtractor::GetSampleAvailableEvent(os::SystemEventType** out, int index) {
    std::lock_guard lock(impl_->m);
    Track* t = impl_->track(index);
    if (!t || !out) return {kResultFailed};
    *out = t->available;
    return ResultSuccess;
}

Result MediaExtractor::GetSampleBufferSize(unsigned long* size, int index) {
    std::lock_guard lock(impl_->m);
    Track* t = impl_->track(index);
    if (!t || !size) return {kResultFailed};
    uint64_t n = std::max<int64_t>(t->max_input, 1 << 20);
    if (!t->queue.empty()) n = std::max<uint64_t>(n, t->queue.front().bytes.size());
    *size = n;
    return ResultSuccess;
}

// Una muestra de la pista. Se vuelve a señalar su evento (el juego lee una por señal) hasta dar el fin de stream.
Result MediaExtractor::ReadSamples(Buffer* buffer, int index) {
    std::lock_guard lock(impl_->m);
    Track* t = impl_->track(index);
    if (!t || !buffer) return {kResultFailed};
    if (!impl_->fill(*t)) {
        if (!t->eos_given) printf("[movie2] pista %d: fin de stream tras %d muestras\n", index, impl_->reads);
        t->eos_given = true;
        buffer->filled_ = 0;
        return {kResultEndOfStream};
    }
    Sample& s = t->queue.front();
    if (s.bytes.size() > buffer->capacity_ || !buffer->data_) {
        signal_event(t->available);
        return {kResultBufferTooSmall};
    }
    memcpy(buffer->data_, s.bytes.data(), s.bytes.size());
    buffer->filled_ = s.bytes.size();
    buffer->time_ns_ = s.time_us * 1000;
    buffer->flags_ = (s.flags & AMEDIAEXTRACTOR_SAMPLE_FLAG_SYNC) ? 1 : 0;
    impl_->reads++;
    if (impl_->reads <= 3 || impl_->reads % 300 == 0)
        printf("[movie2] muestra %d de la pista %d: %zu bytes, t=%lld ms\n", impl_->reads, index, s.bytes.size(),
               static_cast<long long>(s.time_us / 1000));
    t->queue.pop_front();
    signal_event(t->available);
    return ResultSuccess;
}

namespace detail {

struct ThreadInfo {
    enum ComponentType : int {};
};

class ThreadManager {
public:
    static ThreadManager* GetInstance();
    int _GetThreadPriorityByComponentType(ThreadInfo::ComponentType type);
    unsigned long _GetThreadCoreMaskByComponentType(ThreadInfo::ComponentType type);
    int _GetThreadPriorityByInstance(void* instance);
    unsigned long _GetThreadCoreMaskByInstance(void* instance);
    void _RemoveThreadConfigurationByInstance(void* instance);
    static Result _StaticCreate(ThreadInfo::ComponentType type, ThreadInfo** out, void (*fn)(void*), void* arg,
                                void* stack, unsigned long stack_size, int priority, const char* name,
                                unsigned long core_mask, void* instance);
};

// El juego lleva compiladas funciones del ThreadManager que leen su objeto: la de destruir un hilo (main+0x3eca840)
// toma el SdkMutex de +0x28 y recorre la lista de hilos creados (centinela en +0x08: anterior en +0x08, siguiente en
// +0x10; cada nodo, siguiente en +0x08 y el ThreadType en +0x10). Con un objeto vacío de 1 byte leía memoria ajena,
// daba vueltas sin fin y el GameThread se quedaba colgado al acabar el primer vídeo (CPU y GPU paradas). Aquí la lista
// está vacía (los hilos de _StaticCreate no se apuntan: el juego libraría sus nodos con su propio allocator), así que
// el juego no destruye esos hilos: ya terminaron (lo hace después de WaitThread) y su ThreadType es nuestro.
ThreadManager* ThreadManager::GetInstance() {
    alignas(16) static uint8_t storage[0x400];
    static const bool ready = [] {
        memset(storage, 0, sizeof storage);
        uint8_t* sentinel = storage + 0x08;
        memcpy(storage + 0x08, &sentinel, sizeof sentinel);  // anterior
        memcpy(storage + 0x10, &sentinel, sizeof sentinel);  // siguiente
        return true;
    }();
    (void)ready;
    return reinterpret_cast<ThreadManager*>(storage);
}
int ThreadManager::_GetThreadPriorityByComponentType(ThreadInfo::ComponentType) { return 16; }
unsigned long ThreadManager::_GetThreadCoreMaskByComponentType(ThreadInfo::ComponentType) { return 0; }
int ThreadManager::_GetThreadPriorityByInstance(void*) { return 16; }
unsigned long ThreadManager::_GetThreadCoreMaskByInstance(void*) { return 0; }
void ThreadManager::_RemoveThreadConfigurationByInstance(void*) {}
// Crea el hilo sin arrancarlo (el juego llama luego a nn::os::StartThread con lo que deja en *out, main+0x3ecacac):
// lo de *out es su nn::os::ThreadType.
Result ThreadManager::_StaticCreate(ThreadInfo::ComponentType type, ThreadInfo** out, void (*fn)(void*), void* arg,
                                    void* stack, unsigned long stack_size, int priority, const char* name,
                                    unsigned long, void*) {
    auto* t = static_cast<os::ThreadType*>(calloc(1, 0x400));
    const Result r = os::CreateThread(t, fn, arg, stack, stack_size ? stack_size : 0x40000, priority);
    if (r.value) {
        printf("[movie2] ThreadManager: no se pudo crear el hilo '%s' (0x%x)\n", name ? name : "", r.value);
        free(t);
        return r;
    }
    if (name) os::SetThreadName(t, name);
    if (out) *out = reinterpret_cast<ThreadInfo*>(t);
    printf("[movie2] ThreadManager: hilo '%s' (tipo %d, prioridad %d, pila %lu KB)\n", name ? name : "",
           static_cast<int>(type), priority, stack_size >> 10);
    return ResultSuccess;
}

class AllocatorInfo {
public:
    static unsigned long CalculateLeakedMemory();
};
unsigned long AllocatorInfo::CalculateLeakedMemory() { return 0; }

}  // namespace detail
}  // namespace nn::movie

// ---------------------------------------------------------------------------------------------------------------------
// nn::gs: los syncs de los buffers del decoder
// ---------------------------------------------------------------------------------------------------------------------

namespace nn::gs {

struct NativeSyncHandle {
    uint64_t a, b;
};
struct NativeImageHandle {
    uint32_t value;
};

bool TryWaitNativeSync(const NativeSyncHandle& handle);

}  // namespace nn::gs

namespace {

constexpr uint64_t kSyncMagic = 0x434e5953'00000000ull;  // "SYNC"
std::mutex g_sync_m;
std::unordered_set<uint64_t> g_pending_syncs;
std::atomic<uint64_t> g_next_sync{1};
// nn::syncpt: eventos que esperan un sync (el hilo 'VideoDecoderThread' del juego espera así el frame más antiguo,
// main+0x3ed2780). Cada SyncPointEventType es un SystemEvent nuestro en su dirección.
std::unordered_map<uint64_t, std::vector<nn::os::SystemEventType*>> g_sync_waiters;

nn::gs::NativeSyncHandle new_sync() {
    const uint64_t id = g_next_sync++;
    std::lock_guard lock(g_sync_m);
    g_pending_syncs.insert(id);
    return {kSyncMagic, id};
}
void signal_sync(uint64_t id) {
    std::lock_guard lock(g_sync_m);
    g_pending_syncs.erase(id);
    auto it = g_sync_waiters.find(id);
    if (it != g_sync_waiters.end()) {
        for (nn::os::SystemEventType* e : it->second) nnsdk::signal_system_event(e);
        g_sync_waiters.erase(it);
    }
}

}  // namespace

bool nn::gs::TryWaitNativeSync(const NativeSyncHandle& handle) {
    if (handle.a != kSyncMagic) return true;  // uno que no es nuestro (o vacío): ya pasó
    std::lock_guard lock(g_sync_m);
    return !g_pending_syncs.count(handle.b);
}

namespace nn::syncpt::sdk {

struct SyncPointEventType;
struct SyncPointHandle {
    uint64_t a, b;
};

Result CreateSyncPointEvent(SyncPointEventType* e) {
    nnsdk::create_system_event(reinterpret_cast<os::SystemEventType*>(e), false, false);
    return ResultSuccess;
}
void DestroySyncPointEvent(SyncPointEventType* e);
void InitializeMultiWaitHolder(os::MultiWaitHolderType* h, SyncPointEventType* e) {
    os::InitializeMultiWaitHolder(h, reinterpret_cast<os::SystemEventType*>(e));
}
void CancelSyncPointEvent(SyncPointEventType* e) {
    auto* ev = reinterpret_cast<os::SystemEventType*>(e);
    std::lock_guard lock(g_sync_m);
    for (auto it = g_sync_waiters.begin(); it != g_sync_waiters.end();) {
        std::erase(it->second, ev);
        it = it->second.empty() ? g_sync_waiters.erase(it) : std::next(it);
    }
    nnsdk::clear_system_event_if_alive(ev);
}
void DestroySyncPointEvent(SyncPointEventType* e) { CancelSyncPointEvent(e); }
// Se señala cuando pasa el sync (enseguida si ya pasó o no es nuestro).
Result RequestSyncPointEvent(SyncPointEventType* e, const SyncPointHandle& handle) {
    auto* ev = reinterpret_cast<os::SystemEventType*>(e);
    std::lock_guard lock(g_sync_m);
    nnsdk::clear_system_event_if_alive(ev);
    if (handle.a == kSyncMagic && g_pending_syncs.count(handle.b)) {
        g_sync_waiters[handle.b].push_back(ev);
    } else {
        nnsdk::signal_system_event(ev);
    }
    return ResultSuccess;
}

}  // namespace nn::syncpt::sdk

// ---------------------------------------------------------------------------------------------------------------------
// nn::codec: pool de imágenes y decoders de vídeo
// ---------------------------------------------------------------------------------------------------------------------

namespace nn::codec {

enum VideoDecoderInputFormat : int {};
enum VideoDecoderOutputFormat : int {};
enum CodecMode : int {};

// Por valor y por x8 (main+0x3ed1aec): más de 16 bytes. El juego le deja hasta 0x44.
struct VideoDecoderImagePreference {
    uint32_t magic;
    uint16_t width, height;
    int32_t format, mode;
    uint32_t reserved[4];
};
static_assert(sizeof(VideoDecoderImagePreference) == 32);

struct VideoDecoderImagePoolType;
struct H264DecoderType;
struct Av1DecoderType;
struct Vp8DecoderType;
struct Vp9DecoderType;

}  // namespace nn::codec

namespace {

constexpr uint32_t kPrefMagic = 0x46455250;  // "PREF"

bool is_rgba(int format) { return format == 2; }  // VideoDecoderOutputFormat: 2 RGBA (main+0x3ed1be0), 3 y 6 NV12

size_t image_bytes(int w, int h, int format) {
    const size_t ww = (w + 1) & ~1, hh = (h + 1) & ~1;
    return is_rgba(format) ? ww * hh * 4 : ww * hh * 3 / 2;
}

struct PoolImage {
    uint8_t* memory = nullptr;
    size_t size = 0;
    int width = 0, height = 0, format = 2;
    uint32_t handle = 0;
    // Lo que dicen las propiedades del último frame escrito.
    int64_t time_ns = 0;
    bool eos = false;
    int frame_w = 0, frame_h = 0;
    // La textura de nvn::NativeImage: un memory pool nuestro sobre la imagen.
    void* nvn_pool = nullptr;
};

std::mutex g_pools_m;
std::unordered_map<const void*, PoolImage*> g_pools;           // VideoDecoderImagePoolType* -> imagen
std::unordered_map<uint32_t, PoolImage*> g_pool_handles;       // NativeImageHandle -> imagen
std::atomic<uint32_t> g_next_handle{1};

PoolImage* pool_of(const void* p) {
    std::lock_guard lock(g_pools_m);
    auto it = g_pools.find(p);
    return it == g_pools.end() ? nullptr : it->second;
}

struct FrameLayout {
    int width = 0, height = 0, stride = 0, slice = 0, color = 21;
    int crop[4] = {};
};

FrameLayout layout_of(AMediaFormat* f, int w, int h) {
    FrameLayout l;
    l.width = w, l.height = h;
    AMediaFormat_getInt32(f, "width", &l.width);
    AMediaFormat_getInt32(f, "height", &l.height);
    if (!AMediaFormat_getInt32(f, "stride", &l.stride) || l.stride <= 0) l.stride = l.width;
    if (!AMediaFormat_getInt32(f, "slice-height", &l.slice) || l.slice <= 0) l.slice = l.height;
    AMediaFormat_getInt32(f, "color-format", &l.color);
    if (!AMediaFormat_getRect(f, "crop", &l.crop[0], &l.crop[1], &l.crop[2], &l.crop[3]))
        l.crop[0] = 0, l.crop[1] = 0, l.crop[2] = l.width - 1, l.crop[3] = l.height - 1;
    return l;
}

// COLOR_FormatYUV420Planar (19) y Flexible (decoders por software, en buffers es I420): planos U y V separados.
bool is_planar(int color) { return color == 19 || color == 0x7F420888; }

inline uint8_t clamp8(int v) { return static_cast<uint8_t>(v < 0 ? 0 : v > 255 ? 255 : v); }

// Del buffer de MediaCodec a la imagen del pool (RGBA8 o NV12 compacto, del tamaño de la imagen).
void write_frame(const FrameLayout& l, const uint8_t* src, size_t src_size, PoolImage& img, bool bt709) {
    const int cw = l.crop[2] - l.crop[0] + 1, ch = l.crop[3] - l.crop[1] + 1;
    const int w = std::min(cw, img.width) & ~1, h = std::min(ch, img.height) & ~1;
    if (w <= 0 || h <= 0 || l.stride < w) return;
    const bool planar = is_planar(l.color);
    const size_t chroma = static_cast<size_t>(l.stride) * l.slice;
    const size_t c_stride = planar ? l.stride / 2 : l.stride, c_rows = (l.slice + 1) / 2;
    if (chroma + c_stride * c_rows * (planar ? 2 : 1) > src_size) return;
    const uint8_t* y0 = src + static_cast<size_t>(l.crop[1]) * l.stride + l.crop[0];
    const uint8_t* u0 = src + chroma + static_cast<size_t>(l.crop[1] / 2) * c_stride + (planar ? l.crop[0] / 2 : (l.crop[0] & ~1));
    const uint8_t* v0 = planar ? u0 + c_stride * c_rows : u0 + 1;
    const int cstep = planar ? 1 : 2;
    if (is_rgba(img.format)) {
        // Rango limitado; BT.709 (HD) o BT.601. Coeficientes ×64.
        const int ky = 75, krv = bt709 ? 115 : 102, kgu = bt709 ? 14 : 25, kgv = bt709 ? 34 : 52, kbu = bt709 ? 135 : 129;
        const size_t out_stride = static_cast<size_t>(img.width) * 4;
        for (int r = 0; r < h; r++) {
            const uint8_t* yr = y0 + static_cast<size_t>(r) * l.stride;
            const uint8_t* ur = u0 + static_cast<size_t>(r / 2) * c_stride;
            const uint8_t* vr = v0 + static_cast<size_t>(r / 2) * c_stride;
            uint8_t* out = img.memory + static_cast<size_t>(r) * out_stride;
            for (int c = 0; c < w; c++) {
                const int yy = (yr[c] - 16) * ky;
                const int u = ur[(c / 2) * cstep] - 128, v = vr[(c / 2) * cstep] - 128;
                out[4 * c + 0] = clamp8((yy + krv * v + 32) >> 6);
                out[4 * c + 1] = clamp8((yy - kgu * u - kgv * v + 32) >> 6);
                out[4 * c + 2] = clamp8((yy + kbu * u + 32) >> 6);
                out[4 * c + 3] = 255;
            }
        }
    } else {
        const size_t ow = static_cast<size_t>(img.width);
        for (int r = 0; r < h; r++) memcpy(img.memory + r * ow, y0 + static_cast<size_t>(r) * l.stride, w);
        uint8_t* uv = img.memory + ow * img.height;
        for (int r = 0; r < h / 2; r++) {
            const uint8_t* ur = u0 + static_cast<size_t>(r) * c_stride;
            const uint8_t* vr = v0 + static_cast<size_t>(r) * c_stride;
            uint8_t* out = uv + r * ow;
            if (!planar) {
                memcpy(out, ur, w);
            } else {
                for (int c = 0; c < w / 2; c++) out[2 * c] = ur[c], out[2 * c + 1] = vr[c];
            }
        }
    }
    img.frame_w = w, img.frame_h = h;
}

struct Input {
    std::vector<uint8_t> bytes;
    int64_t time_ns = 0;
    bool eos = false;
};
struct Waiting {
    uint32_t index;
    uint64_t sync;
};

constexpr size_t kInputsReady = 4;  // con menos en cola se señala "admite entrada"

struct VideoDecoder {
    int codec = 0;  // 0 H.264, 1 VP9, 3 AV1, 4 VP8
    int width = 0, height = 0, out_format = 2;
    std::vector<uint8_t> config;  // el SPS/PPS que pasa el juego a InitializeH264Decoder
    AMediaCodec* mc = nullptr;
    bool skip = false;  // sin MediaCodec: cada buffer pedido sale como fin de stream
    bool bt709 = true;
    FrameLayout layout;
    std::mutex m;
    std::condition_variable cv;
    std::deque<Input> inputs;
    std::map<uint32_t, PoolImage*> buffers;  // índice registrado -> imagen
    std::deque<uint32_t> handed;             // entregados al decoder y aún sin Acquire
    std::deque<Waiting> waiting;             // con Acquire hecho: se llenan en este orden
    bool ready_owed = false;                 // se dejó de señalar "admite entrada" con la cola llena
    bool running = false, stop = false;
    bool eos_in = false, eos_out = false;
    std::thread thread;
    nn::os::SystemEventType* ready = nullptr;
    int submitted = 0, decoded = 0;
    int64_t last_time_ns = 0;

    void signal_ready_locked() {
        if (inputs.size() < kInputsReady) {
            ready_owed = false;
            signal_event(ready);
        } else {
            ready_owed = true;
        }
    }

    // El primer buffer en espera recibe el frame (o el fin de stream) y se señala su sync.
    void deliver_locked(bool eos, int64_t time_ns, const uint8_t* data, size_t size) {
        Waiting w = waiting.front();
        waiting.pop_front();
        auto it = buffers.find(w.index);
        if (it != buffers.end() && it->second) {
            PoolImage& img = *it->second;
            if (data && size && img.memory) {
                write_frame(layout, data, size, img, bt709);
                nvn::note_cpu_flush(reinterpret_cast<uint64_t>(img.memory), img.size);
            } else if (!img.frame_w) {
                img.frame_w = img.width, img.frame_h = img.height;
            }
            img.time_ns = time_ns;
            img.eos = eos;
        }
        signal_sync(w.sync);
    }

    void run() {
        std::unique_lock lock(m);
        while (!stop) {
            bool busy = false;
            if (skip) {
                // Sin decoder: cada buffer pedido sale como fin de stream.
                while (!waiting.empty()) deliver_locked(true, last_time_ns, nullptr, 0);
                inputs.clear();
                if (ready_owed) signal_ready_locked();
                cv.wait_for(lock, std::chrono::milliseconds(20));
                continue;
            }
            while (!inputs.empty()) {
                const ssize_t i = AMediaCodec_dequeueInputBuffer(mc, 0);
                if (i < 0) break;
                Input in = std::move(inputs.front());
                inputs.pop_front();
                size_t cap = 0;
                uint8_t* buf = AMediaCodec_getInputBuffer(mc, static_cast<size_t>(i), &cap);
                const size_t n = buf ? std::min(cap, in.bytes.size()) : 0;
                if (n) memcpy(buf, in.bytes.data(), n);
                AMediaCodec_queueInputBuffer(mc, static_cast<size_t>(i), 0, n, in.time_ns / 1000,
                                             in.eos ? AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM : 0);
                busy = true;
                if (ready_owed) signal_ready_locked();
            }
            if (!waiting.empty() && !eos_out) {
                AMediaCodecBufferInfo info;
                lock.unlock();
                const ssize_t o = AMediaCodec_dequeueOutputBuffer(mc, &info, 2000);
                lock.lock();
                if (o >= 0) {
                    size_t size = 0;
                    uint8_t* data = AMediaCodec_getOutputBuffer(mc, static_cast<size_t>(o), &size);
                    const bool eos = info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM;
                    if (!waiting.empty() && (info.size > 0 || eos)) {
                        const int64_t t = info.presentationTimeUs * 1000;
                        if (info.size > 0) last_time_ns = t;
                        deliver_locked(eos, info.size > 0 ? t : last_time_ns,
                                       info.size > 0 && data ? data + info.offset : nullptr,
                                       info.size > 0 ? static_cast<size_t>(info.size) : 0);
                        decoded++;
                        if (decoded <= 3 || decoded % 300 == 0 || eos)
                            printf("[movie2] decoder: frame %d (t=%lld ms%s)\n", decoded,
                                   static_cast<long long>(info.presentationTimeUs / 1000), eos ? ", fin de stream" : "");
                    }
                    if (eos) eos_out = true;
                    AMediaCodec_releaseOutputBuffer(mc, static_cast<size_t>(o), false);
                    busy = true;
                } else if (o == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                    AMediaFormat* f = AMediaCodec_getOutputFormat(mc);
                    layout = layout_of(f, width, height);
                    printf("[movie2] decoder: salida %dx%d stride %d alto %d color %d recorte (%d,%d)-(%d,%d)\n",
                           layout.width, layout.height, layout.stride, layout.slice, layout.color, layout.crop[0],
                           layout.crop[1], layout.crop[2], layout.crop[3]);
                    AMediaFormat_delete(f);
                    busy = true;
                }
            } else if (eos_out) {
                while (!waiting.empty()) deliver_locked(true, last_time_ns, nullptr, 0);
            }
            if (!busy) cv.wait_for(lock, std::chrono::milliseconds(inputs.empty() ? 4 : 1));
        }
    }

    bool open() {
        const char* mime = mime_of_codec(codec);
        if (NVN_FLAG("saltar_videos")) {
            printf("[movie2] decoder %s %dx%d: saltar_videos, el vídeo acaba enseguida\n", mime, width, height);
            skip = true;
            return true;
        }
        mc = AMediaCodec_createDecoderByType(mime);
        if (!mc) {
            printf("[movie2] no hay decoder de %s en este móvil: el vídeo se salta\n", mime);
            skip = true;
            return true;
        }
        AMediaFormat* f = AMediaFormat_new();
        {
            std::lock_guard fl(g_formats_m);
            auto it = g_last_video_format.find(codec);
            if (it != g_last_video_format.end()) AMediaFormat_copy(f, it->second.get());
        }
        AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, mime);
        int32_t v;
        if (!AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_WIDTH, &v)) AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, width);
        if (!AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_HEIGHT, &v)) AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, height);
        void* csd = nullptr;
        size_t csd_size = 0;
        if (!AMediaFormat_getBuffer(f, "csd-0", &csd, &csd_size) && !config.empty())
            AMediaFormat_setBuffer(f, "csd-0", config.data(), config.size());
        if (AMediaFormat_getInt32(f, "color-standard", &v)) bt709 = v == 1;
        else bt709 = height >= 720;
        AMediaFormat_setInt32(f, "color-format", 21);  // NV12 (como movie.cpp)
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, std::max(width * height * 3 / 2, 1 << 20));
        printf("[movie2] decoder %s %dx%d: %s\n", mime, width, height, AMediaFormat_toString(f));
        media_status_t r = AMediaCodec_configure(mc, f, nullptr, nullptr, 0);
        if (r != AMEDIA_OK) {  // sin el color pedido
            AMediaFormat_setInt32(f, "color-format", 0x7F420888);
            r = AMediaCodec_configure(mc, f, nullptr, nullptr, 0);
        }
        AMediaFormat_delete(f);
        if (r == AMEDIA_OK) r = AMediaCodec_start(mc);
        if (r != AMEDIA_OK) {
            printf("[movie2] MediaCodec no arranca (%d): el vídeo se salta\n", r);
            AMediaCodec_delete(mc);
            mc = nullptr;
            skip = true;
            return true;
        }
        layout.width = width, layout.height = height, layout.stride = width, layout.slice = height;
        layout.crop[2] = width - 1, layout.crop[3] = height - 1;
        return true;
    }

    void start() {
        std::lock_guard lock(m);
        if (running) return;
        if (!mc && !skip) open();
        running = true;
        stop = false;
        thread = std::thread([this] { run(); });
        signal_ready_locked();
    }

    void halt() {
        {
            std::lock_guard lock(m);
            if (!running) return;
            stop = true;
        }
        cv.notify_all();
        if (thread.joinable()) thread.join();
        running = false;
    }

    void flush() {
        std::lock_guard lock(m);
        inputs.clear();
        eos_in = eos_out = false;
        if (mc) AMediaCodec_flush(mc);
        signal_ready_locked();
    }

    ~VideoDecoder() {
        halt();
        if (mc) {
            AMediaCodec_stop(mc);
            AMediaCodec_delete(mc);
        }
    }
};

std::mutex g_decoders_m;
std::unordered_map<const void*, VideoDecoder*> g_decoders;

VideoDecoder* decoder_of(const void* type) {
    std::lock_guard lock(g_decoders_m);
    auto it = g_decoders.find(type);
    return it == g_decoders.end() ? nullptr : it->second;
}

nn::Result init_decoder(const void* type, int codec, int w, int h, int out_format, const void* config, size_t config_size) {
    auto* d = new VideoDecoder;
    d->codec = codec;
    d->width = w, d->height = h, d->out_format = out_format;
    if (config && config_size) d->config.assign(static_cast<const uint8_t*>(config), static_cast<const uint8_t*>(config) + config_size);
    d->ready = new_event();
    printf("[movie2] Initialize decoder %p: %s %dx%d salida %d (config %zu bytes)\n", type, mime_of_codec(codec), w, h,
           out_format, config_size);
    if (g_phantom_pending.exchange(false)) {
        printf("[movie2] (decoder de un vídeo que no se pudo abrir: da fin de stream)\n");
        d->skip = true;
    }
    VideoDecoder* old = nullptr;
    {
        std::lock_guard lock(g_decoders_m);
        auto& slot = g_decoders[type];
        old = slot;
        slot = d;
    }
    delete old;
    return nn::ResultSuccess;
}

nn::Result finalize_decoder(const void* type) {
    printf("[movie2] Finalize decoder %p\n", type);
    VideoDecoder* d = nullptr;
    {
        std::lock_guard lock(g_decoders_m);
        auto it = g_decoders.find(type);
        if (it != g_decoders.end()) d = it->second, g_decoders.erase(it);
    }
    delete d;
    return nn::ResultSuccess;
}

nn::Result work_buffer(unsigned long* size, unsigned long* align) {
    if (size) *size = 0x10000;
    if (align) *align = 0x1000;
    return nn::ResultSuccess;
}

nn::Result register_buffer(const void* type, uint32_t index, nn::codec::VideoDecoderImagePoolType* pool) {
    VideoDecoder* d = decoder_of(type);
    if (!d) return {kResultFailed};
    PoolImage* img = pool_of(pool);
    std::lock_guard lock(d->m);
    d->buffers[index] = img;
    d->handed.push_back(index);
    return nn::ResultSuccess;
}

nn::Result start_decoder(const void* type) {
    VideoDecoder* d = decoder_of(type);
    if (!d) return {kResultFailed};
    d->start();
    return nn::ResultSuccess;
}
nn::Result stop_decoder(const void* type) {
    printf("[movie2] Stop decoder %p\n", type);
    if (VideoDecoder* d = decoder_of(type)) d->halt();
    return nn::ResultSuccess;
}
nn::Result flush_decoder(const void* type) {
    if (VideoDecoder* d = decoder_of(type)) d->flush();
    return nn::ResultSuccess;
}
nn::Result ready_event(nn::os::SystemEventType** out, const void* type) {
    VideoDecoder* d = decoder_of(type);
    if (!d || !out) return {kResultFailed};
    *out = d->ready;
    return nn::ResultSuccess;
}

// Nunca "otra vez luego": el juego tira la muestra si se lo dice (main+0x82e1d4 no mira el resultado). La cola se
// regula con el evento "admite entrada".
nn::Result submit(unsigned long* out, const void* type, const void* data, unsigned long size, nn::TimeSpan time, bool eos) {
    VideoDecoder* d = decoder_of(type);
    if (!d) return {kResultFailed};
    {
        std::lock_guard lock(d->m);
        Input in;
        if (data && size) in.bytes.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
        in.time_ns = time.ns;
        in.eos = eos;
        if (eos) d->eos_in = true;
        d->inputs.push_back(std::move(in));
        d->submitted++;
        if (d->submitted <= 3 || eos) printf("[movie2] Submit %d: %lu bytes t=%lld ms%s\n", d->submitted, size,
                                             static_cast<long long>(time.ns / 1000000), eos ? " (fin de stream)" : "");
        d->signal_ready_locked();
    }
    d->cv.notify_all();
    if (out) *out = size;
    return nn::ResultSuccess;
}

// El sync del siguiente buffer que se llenará: el que se entregó antes (registro o Release).
nn::Result acquire(unsigned int* index, nn::gs::NativeSyncHandle* sync, const void* type) {
    VideoDecoder* d = decoder_of(type);
    if (!d) return {kResultFailed};
    {
        std::lock_guard lock(d->m);
        uint32_t i = 0;
        if (!d->handed.empty()) {
            i = d->handed.front();
            d->handed.pop_front();
        } else if (!d->buffers.empty()) {
            i = d->buffers.begin()->first;
        }
        const nn::gs::NativeSyncHandle s = new_sync();
        d->waiting.push_back({i, s.b});
        if (index) *index = i;
        if (sync) *sync = s;
    }
    d->cv.notify_all();
    return nn::ResultSuccess;
}

nn::Result release(const void* type, unsigned int index, nn::gs::NativeSyncHandle) {
    VideoDecoder* d = decoder_of(type);
    if (!d) return {kResultFailed};
    std::lock_guard lock(d->m);
    d->handed.push_back(index);
    static std::atomic<int> logged{0};
    if (log_first(logged, 6)) printf("[movie2] Release del buffer %u (el juego ya mostró el frame)\n", index);
    return nn::ResultSuccess;
}

nn::Result properties(unsigned short* w, unsigned short* h, unsigned short* dw, unsigned short* dh, nn::TimeSpan* time,
                      bool* eos, const void* type, unsigned int index) {
    VideoDecoder* d = decoder_of(type);
    if (!d) return {kResultFailed};
    std::lock_guard lock(d->m);
    auto it = d->buffers.find(index);
    PoolImage* img = it == d->buffers.end() ? nullptr : it->second;
    const int fw = img && img->frame_w ? img->frame_w : d->width, fh = img && img->frame_h ? img->frame_h : d->height;
    if (w) *w = static_cast<unsigned short>(img ? img->width : d->width);
    if (h) *h = static_cast<unsigned short>(img ? img->height : d->height);
    if (dw) *dw = static_cast<unsigned short>(fw);
    if (dh) *dh = static_cast<unsigned short>(fh);
    if (time) time->ns = img ? img->time_ns : 0;
    if (eos) *eos = img ? img->eos : true;
    return nn::ResultSuccess;
}

}  // namespace

namespace nn::codec {

namespace video {
Result Initialize() { return ResultSuccess; }
Result Finalize() { return ResultSuccess; }
}  // namespace video

VideoDecoderImagePreference MakeDecodeImagePreference(unsigned short w, unsigned short h, VideoDecoderOutputFormat format,
                                                      CodecMode mode) {
    VideoDecoderImagePreference p{};
    p.magic = kPrefMagic;
    p.width = w, p.height = h;
    p.format = format, p.mode = mode;
    return p;
}

Result CalculateDecoderImagePoolBuffer(unsigned long* size, unsigned long* align, const VideoDecoderImagePreference& p,
                                       unsigned int count) {
    const size_t one = (image_bytes(p.width, p.height, p.format) + 0xffff) & ~size_t{0xffff};
    if (size) *size = one * std::max(count, 1u);
    if (align) *align = 0x1000;
    return ResultSuccess;
}

Result InitializeDecoderImagePool(VideoDecoderImagePoolType* pool, void* memory, unsigned long size,
                                  const VideoDecoderImagePreference& p, unsigned int count, CodecMode) {
    auto* img = new PoolImage;
    img->memory = static_cast<uint8_t*>(memory);
    img->size = std::min<size_t>(size, image_bytes(p.width, p.height, p.format));
    img->width = p.width, img->height = p.height, img->format = p.format;
    img->handle = g_next_handle++;
    if (img->memory) memset(img->memory, 0, img->size);  // negro (y Y=0 en NV12)
    static std::atomic<int> logged{0};
    if (log_first(logged, 4))
        printf("[movie2] pool de imágenes %p: %dx%d formato %d, %u imagen(es), %lu KB en %p\n", pool, p.width, p.height,
               p.format, count, size >> 10, memory);
    std::lock_guard lock(g_pools_m);
    PoolImage*& slot = g_pools[pool];
    if (slot) g_pool_handles.erase(slot->handle);
    slot = img;  // la anterior, si había, se queda (su textura puede seguir viva)
    g_pool_handles[img->handle] = img;
    return ResultSuccess;
}

Result FinalizeDecoderImagePool(VideoDecoderImagePoolType* pool) {
    std::lock_guard lock(g_pools_m);
    auto it = g_pools.find(pool);
    if (it != g_pools.end()) {
        it->second->memory = nullptr;  // la memoria vuelve al juego; el objeto queda por si hay una textura
        g_pools.erase(it);
    }
    return ResultSuccess;
}

gs::NativeImageHandle GetDecoderImagePoolNativeImageHandle(const VideoDecoderImagePoolType* pool, unsigned int) {
    PoolImage* img = pool_of(pool);
    static std::atomic<int> logged{0};
    if (log_first(logged, 4)) printf("[movie2] imagen nativa del pool %p: %u\n", pool, img ? img->handle : 0);
    return {img ? img->handle : 0};
}

Result ReadDecoderOutputImageRgba(const VideoDecoderImagePoolType* pool, unsigned int, unsigned short x, unsigned short y,
                                  unsigned short w, unsigned short h, void* dst, unsigned long stride, unsigned long size) {
    PoolImage* img = pool_of(pool);
    static std::atomic<int> logged{0};
    if (log_first(logged, 3)) printf("[movie2] ReadDecoderOutputImageRgba %ux%u (pool formato %d)\n", w, h, img ? img->format : -1);
    if (!img || !img->memory || !dst || !is_rgba(img->format)) return ResultSuccess;
    const size_t src_stride = static_cast<size_t>(img->width) * 4;
    for (unsigned r = 0; r < h && y + r < static_cast<unsigned>(img->height); r++) {
        const size_t off = static_cast<size_t>(r) * stride;
        if (off >= size) break;
        const size_t n = std::min<size_t>({static_cast<size_t>(w) * 4, src_stride - x * 4u, size - off});
        memcpy(static_cast<uint8_t*>(dst) + off, img->memory + (y + r) * src_stride + x * 4u, n);
    }
    return ResultSuccess;
}

Result ReadDecoderOutputImageNv12(const VideoDecoderImagePoolType* pool, unsigned int, unsigned short x, unsigned short y,
                                  unsigned short w, unsigned short h, void* ydst, unsigned long ystride,
                                  unsigned long ysize, void* uvdst, unsigned long uvstride, unsigned long uvsize) {
    PoolImage* img = pool_of(pool);
    static std::atomic<int> logged{0};
    if (log_first(logged, 3)) printf("[movie2] ReadDecoderOutputImageNv12 %ux%u (pool formato %d)\n", w, h, img ? img->format : -1);
    if (!img || !img->memory || is_rgba(img->format)) return ResultSuccess;
    const size_t sw = static_cast<size_t>(img->width);
    const uint8_t* uv = img->memory + sw * img->height;
    for (unsigned r = 0; r < h && y + r < static_cast<unsigned>(img->height); r++) {
        const size_t off = static_cast<size_t>(r) * ystride;
        if (!ydst || off >= ysize) break;
        memcpy(static_cast<uint8_t*>(ydst) + off, img->memory + (y + r) * sw + x, std::min<size_t>({w, sw - x, ysize - off}));
    }
    for (unsigned r = 0; r < h / 2u && (y / 2u + r) < static_cast<unsigned>(img->height / 2); r++) {
        const size_t off = static_cast<size_t>(r) * uvstride;
        if (!uvdst || off >= uvsize) break;
        memcpy(static_cast<uint8_t*>(uvdst) + off, uv + (y / 2u + r) * sw + (x & ~1u),
               std::min<size_t>({w, sw - (x & ~1u), uvsize - off}));
    }
    return ResultSuccess;
}

#define VIDEO_CODEC(Name, codec)                                                                                         \
    Result Calculate##Name##DecoderWorkBuffer(unsigned long* size, unsigned long* align, unsigned long, unsigned short,  \
                                              unsigned short) {                                                         \
        return work_buffer(size, align);                                                                                 \
    }                                                                                                                    \
    Result Initialize##Name##Decoder(Name##DecoderType* t, void*, unsigned long, unsigned long, unsigned short w,        \
                                     unsigned short h, unsigned int, VideoDecoderInputFormat, VideoDecoderOutputFormat o) { \
        return init_decoder(t, codec, w, h, o, nullptr, 0);                                                              \
    }                                                                                                                    \
    Result Initialize##Name##Decoder(Name##DecoderType* t, unsigned long, unsigned short w, unsigned short h,            \
                                     unsigned int, VideoDecoderInputFormat, VideoDecoderOutputFormat o) {                \
        return init_decoder(t, codec, w, h, o, nullptr, 0);                                                              \
    }                                                                                                                    \
    Result Finalize##Name##Decoder(Name##DecoderType* t) { return finalize_decoder(t); }                                \
    Result Register##Name##DecoderBuffer(Name##DecoderType* t, unsigned int i, VideoDecoderImagePoolType* p, unsigned int) { \
        return register_buffer(t, i, p);                                                                                 \
    }                                                                                                                    \
    Result Start##Name##Decoder(Name##DecoderType* t) { return start_decoder(t); }                                      \
    Result Stop##Name##Decoder(Name##DecoderType* t) { return stop_decoder(t); }                                        \
    Result Flush##Name##Decoder(Name##DecoderType* t) { return flush_decoder(t); }                                      \
    Result Get##Name##DecoderSubmissionReadyEvent(os::SystemEventType** e, Name##DecoderType* t) {                      \
        return ready_event(e, t);                                                                                        \
    }                                                                                                                    \
    Result Submit##Name##DecoderInputBuffer(unsigned long* out, Name##DecoderType* t, const void* d, unsigned long n,    \
                                            TimeSpan ts, bool eos) {                                                     \
        return submit(out, t, d, n, ts, eos);                                                                            \
    }                                                                                                                    \
    Result Acquire##Name##DecoderOutputBuffer(unsigned int* i, gs::NativeSyncHandle* s, Name##DecoderType* t) {         \
        return acquire(i, s, t);                                                                                         \
    }                                                                                                                    \
    Result Release##Name##DecoderOutputBuffer(Name##DecoderType* t, unsigned int i, gs::NativeSyncHandle s) {          \
        return release(t, i, s);                                                                                         \
    }                                                                                                                    \
    Result Get##Name##DecoderOutputBufferProperties(unsigned short* w, unsigned short* h, unsigned short* dw,           \
                                                    unsigned short* dh, TimeSpan* ts, bool* eos, Name##DecoderType* t,  \
                                                    unsigned int i) {                                                    \
        return properties(w, h, dw, dh, ts, eos, t, i);                                                                  \
    }

VIDEO_CODEC(Av1, 3)
VIDEO_CODEC(Vp8, 4)
VIDEO_CODEC(Vp9, 1)

// H.264: como los demás, más el SPS/PPS en Initialize.
Result CalculateH264DecoderWorkBuffer(unsigned long* size, unsigned long* align, unsigned long, unsigned short,
                                      unsigned short) {
    return work_buffer(size, align);
}
Result InitializeH264Decoder(H264DecoderType* t, void*, unsigned long, unsigned long, unsigned short w, unsigned short h,
                             unsigned int, VideoDecoderInputFormat, VideoDecoderOutputFormat o, const void* config,
                             unsigned long config_size) {
    return init_decoder(t, 0, w, h, o, config, config_size);
}
Result InitializeH264Decoder(H264DecoderType* t, unsigned long, unsigned short w, unsigned short h, unsigned int,
                             VideoDecoderInputFormat, VideoDecoderOutputFormat o, const void* config,
                             unsigned long config_size) {
    return init_decoder(t, 0, w, h, o, config, config_size);
}
Result FinalizeH264Decoder(H264DecoderType* t) { return finalize_decoder(t); }
Result RegisterH264DecoderBuffer(H264DecoderType* t, unsigned int i, VideoDecoderImagePoolType* p, unsigned int) {
    return register_buffer(t, i, p);
}
Result StartH264Decoder(H264DecoderType* t) { return start_decoder(t); }
Result StopH264Decoder(H264DecoderType* t) { return stop_decoder(t); }
Result FlushH264Decoder(H264DecoderType* t) { return flush_decoder(t); }
Result GetH264DecoderSubmissionReadyEvent(os::SystemEventType** e, H264DecoderType* t) { return ready_event(e, t); }
Result SubmitH264DecoderInputBuffer(unsigned long* out, H264DecoderType* t, const void* d, unsigned long n, TimeSpan ts,
                                    bool eos) {
    return submit(out, t, d, n, ts, eos);
}
Result AcquireH264DecoderOutputBuffer(unsigned int* i, gs::NativeSyncHandle* s, H264DecoderType* t) {
    return acquire(i, s, t);
}
Result ReleaseH264DecoderOutputBuffer(H264DecoderType* t, unsigned int i, gs::NativeSyncHandle s) {
    return release(t, i, s);
}
Result GetH264DecoderOutputBufferProperties(unsigned short* w, unsigned short* h, unsigned short* dw, unsigned short* dh,
                                            TimeSpan* ts, bool* eos, H264DecoderType* t, unsigned int i) {
    return properties(w, h, dw, dh, ts, eos, t, i);
}

}  // namespace nn::codec

// ---------------------------------------------------------------------------------------------------------------------
// nvn::NativeImage: una textura RGBA8 lineal sobre la imagen del pool (main+0x53e5a0)
// ---------------------------------------------------------------------------------------------------------------------

namespace nvn {

struct Device;
struct Texture;
enum Format : int {};
enum NativeImageMemoryPermission : int {};

// 256 bytes del juego (main+0x53e5d8 los pone a cero).
class NativeImageBuilder {
public:
    NativeImageBuilder* SetDevice(Device* device);
    NativeImageBuilder* SetDefaults();
    NativeImageBuilder* SetNativeImageHandle(nn::gs::NativeImageHandle handle);
    NativeImageBuilder* SetMemoryPermission(NativeImageMemoryPermission permission);
    NativeImageBuilder* SetFormat(Format format);

    Device* device_;
    uint32_t handle_;
    int32_t permission_;
    int32_t format_;
};

// 512 bytes del juego (main+0x53e614).
class NativeImage {
public:
    bool Initialize(const NativeImageBuilder* builder);
    bool InitializeTexture(Texture* texture);
    void Finalize();

    Device* device_;
    uint32_t handle_;
    int32_t format_;
};

NativeImageBuilder* NativeImageBuilder::SetDevice(Device* device) {
    device_ = device;
    return this;
}
NativeImageBuilder* NativeImageBuilder::SetDefaults() {  // el dispositivo se queda (el juego lo pone antes)
    handle_ = 0;
    permission_ = 0;
    format_ = 0x25;  // RGBA8
    return this;
}
NativeImageBuilder* NativeImageBuilder::SetNativeImageHandle(nn::gs::NativeImageHandle handle) {
    handle_ = handle.value;
    return this;
}
NativeImageBuilder* NativeImageBuilder::SetMemoryPermission(NativeImageMemoryPermission permission) {
    permission_ = permission;
    return this;
}
NativeImageBuilder* NativeImageBuilder::SetFormat(Format format) {
    format_ = format;
    return this;
}

bool NativeImage::Initialize(const NativeImageBuilder* b) {
    device_ = b->device_;
    handle_ = b->handle_;
    format_ = b->format_ ? b->format_ : 0x25;
    return true;
}

bool NativeImage::InitializeTexture(Texture* texture) {
    PoolImage* img = nullptr;
    {
        std::lock_guard lock(g_pools_m);
        auto it = g_pool_handles.find(handle_);
        if (it != g_pool_handles.end()) img = it->second;
    }
    static std::atomic<int> logged{0};
    if (!img || !img->memory) {
        printf("[movie2] NativeImage::InitializeTexture: la imagen %u no existe\n", handle_);
        return false;
    }
    if (!is_rgba(img->format) && log_first(logged, 2))
        printf("[movie2] NativeImage sobre una imagen NV12 (formato %d): se verá mal\n", img->format);
    if (!img->nvn_pool) {
        img->nvn_pool = calloc(1, 0x100);
        alignas(16) uint8_t pb[64] = {};
        nvnMemoryPoolBuilderSetDefaults(pb);
        nvnMemoryPoolBuilderSetDevice(pb, device_);
        nvnMemoryPoolBuilderSetStorage(pb, img->memory, img->size);
        nvnMemoryPoolBuilderSetFlags(pb, 0x2 | 0x20);  // CPU_UNCACHED | GPU_CACHED
        nvnMemoryPoolInitialize(img->nvn_pool, pb);
    }
    alignas(16) uint8_t tb[128] = {};
    nvnTextureBuilderSetDefaults(tb);
    nvnTextureBuilderSetDevice(tb, device_);
    nvnTextureBuilderSetTarget(tb, 1);       // 2D
    nvnTextureBuilderSetFlags(tb, 0x10);     // LINEAR
    nvnTextureBuilderSetFormat(tb, format_);
    nvnTextureBuilderSetSize2D(tb, img->width, img->height);
    nvnTextureBuilderSetStride(tb, static_cast<int64_t>(img->width) * 4);
    nvnTextureBuilderSetStorage(tb, img->nvn_pool, 0);
    const bool ok = nvnTextureInitialize(texture, tb) != 0;
    if (log_first(logged, 4))
        printf("[movie2] NativeImage %u: textura %p de %dx%d formato 0x%x sobre %p (%s)\n", handle_, texture, img->width,
               img->height, format_, img->memory, ok ? "bien" : "FALLO");
    return ok;
}

void NativeImage::Finalize() {}

}  // namespace nvn
