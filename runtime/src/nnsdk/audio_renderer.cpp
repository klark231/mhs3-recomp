// nn::audio, la parte del AudioRenderer (voces, mixes, splitters, efectos, device sink, memory pools). La otra mitad,
// AudioOut, está en audio.cpp.
//
// Quién lo usa en Disco Elysium: solo el reproductor de vídeo de Unity para Switch ("SwitchVideoPlayer", el
// MediaDecoderPlayer de los ejemplos de Nintendo), para la pista de audio de un VideoClip. Todas las llamadas de main a
// estas funciones están entre main+0x397420 y main+0x39aa6c. El sonido del juego (FMOD) no pasa por aquí: su salida
// "FMOD NX Output" (fmod_output_nx.cpp, main+0x1184b40) usa AudioOut. Y los dos VideoClip que he encontrado en la RomFS
// (Data/sharedassets1.resource, 128x128, y Data/sharedassets2.resource, 1280x720) solo llevan pista de vídeo: con
// ellos el reproductor no llega a preparar el audio y nada de esto se ejecuta.
//
// Lo que hace el reproductor, y por tanto lo que aquí tiene que funcionar:
//  - Preparar (main+0x399c3c), solo si el vídeo trae audio (main+0x399b40): InitializeAudioRendererParameter y encima
//    sampleRate = el de la pista, sampleCount = sampleRate / 200, mixBufferCount = los canales de la pista sin pasar de
//    los del modo de altavoces de Unity ni de 8 (y 2 si la pista es mono, main+0x399c8c..0x399cb4), voiceCount = los
//    canales de la pista, sinkCount = 1 (constante de main+0x3f4edb0). IsValidAudioRendererParameter (si da false el
//    vídeo se queda sin audio), los dos tamaños de work buffer (memalign de 4096), OpenAudioRenderer con un SystemEvent,
//    InitializeAudioRendererConfig, AcquireFinalMix, AddDeviceSink("MainAudioOut") con las entradas 0, 1…, un
//    RequestUpdate y StartAudioRenderer. Luego una voz PcmInt16 (formato 2) con todos los canales, SetVoiceVolume,
//    SetVoiceDestination al final mix, cuatro memory pools de 32 KB (AcquireMemoryPool + RequestAttachMemoryPool) con su
//    WaveBuffer cada uno, SetVoicePlayState(Play = 0), SetVoiceMixVolume(0.5, canal i -> buffer i) y otro RequestUpdate.
//  - Tocar (hilo "AudioPlayerThread", main+0x3971f0): espera el SystemEvent del renderer con TimedWaitSystemEvent de
//    100 ms (main+0x39733c) y, si no llega, vuelve a esperar: sin ese evento solo avanza cuando el propio reproductor
//    se lo pide por un contador suyo (this+0xfc0, main+0x3972b4). Con él, saca el PCM del decodificador, recoge con
//    GetReleasedWaveBuffer los buffers ya tocados (los compara por dirección con los suyos, main+0x397428), copia el
//    PCM a un pool libre con CopyMemoryPoolData, pone endSampleOffset = bytes / 2 / canales, AppendWaveBuffer y
//    RequestUpdateAudioRenderer. Sin buffer libre repite RequestUpdate + 16,7 ms de espera.
//  - Cerrar (main+0x397b6c): RequestDetachMemoryPool de los cuatro, SetVoicePlayState(Stop = 1) y, mientras alguno siga
//    IsMemoryPoolAttached, WaitSystemEvent + RequestUpdate. Después DestroySystemEvent (¡con el renderer todavía en
//    marcha!), ReleaseMemoryPool, ReleaseVoiceSlot, ReleaseFinalMix, StopAudioRenderer si GetAudioRendererState no es 1,
//    RemoveDeviceSink y CloseAudioRenderer.
//
// MH Stories 2 (MT Framework, SDK 9.6) hace todo su sonido aquí y con el grafo entero (main+0x13d2000..0x13da000):
// 182 voces (PcmInt16 en streaming con intro + bucle, main+0x13d6420, y sobre todo DSP-ADPCM mono, una voz por canal,
// main+0x13d6c58), 140 mix buffers, submixes, un splitter por voz que la manda al final mix y a un submix
// (main+0x13d3fd4), efectos Aux cuyo proceso hace la CPU del juego (main+0x13d56c0: GetAuxSampleCount,
// ReadAuxSendBuffer, su efecto, WriteAuxReturnBuffer de lo mismo que leyó), BufferMixer, I3dl2Reverb, biquad y tono por
// voz, volumen del dispositivo (main+0x13d7904) y un device sink 5.1 con downmix propio (main+0x13d7998).
// Las direcciones "sdk+0x…" de lo que se añadió para él son de su sdk (work/scope/sdk.elf de este repo, SDK 9.6); las
// de las partes de antes (voz PcmInt16, final mix, pools), del de Disco Elysium.
//
// La semántica de cada función sale del SDK de verdad, que viene en el volcado (work/scope/sdk.elf, "sdk+0x…"; se lee
// con tools/sdk_dis.py) y en esta versión trae también el servidor de audio (nn::audio::server). Como en el SDK, lo
// que el juego toca (AudioRendererConfig) es un estado suyo que vive en el work buffer que él reserva, y
// RequestUpdateAudioRenderer es el único punto en que ese estado pasa al mezclador y vuelven de él los buffers
// consumidos y el estado de los pools. El mezclador (un Renderer por handle) vive en nuestro heap y lo toca el callback
// de AAudio (audio.cpp) a través de nnsdk::audio::FuenteExtra: nada de lo que hace el juego fuera de RequestUpdate,
// Start/Stop/Close y los Release/Remove le llega. Los objetos del juego (VoiceType, SubMixType, AuxType…) son, como en
// el SDK, un puntero a su estado en el config (8 bytes: no se escribe más en ellos).
//
// Dos modos por renderer, según su parámetro:
//  - Sin submixes, splitters ni efectos (subMixCount, splitterCount y effectCount a 0, como el reproductor de Disco):
//    el de siempre, cada voz directa a estéreo a 48 kHz con la ganancia que le toca hasta el dispositivo.
//  - Con alguno, el grafo: como el DSP de la consola, por frames de sampleCount muestras a la frecuencia del renderer.
//    Las voces van a sus mix buffers (volumen por mix volume con rampa de un frame, biquad, depop), los mixes se
//    procesan en orden topológico (sus efectos por orden de alta, el volumen y su destino: otro mix o un splitter),
//    el final mix sale por el device sink a estéreo y de ahí, si el renderer no va a 48 kHz, a 48 kHz.
//    Los frames se mezclan cuando AAudio los pide (el reloj es el del audio, como el del DSP).
// Lo que queda fuera: el I3dl2Reverb no reverbera (solo el camino seco con su dryGain, ver aplicar_efecto) y en el
// modo directo no hay biquad (ningún juego de ese modo lo pide).
//
// Interruptor sin_audio_renderer: IsValidAudioRendererParameter da false y el reproductor sigue sin audio, como cuando
// todo esto eran stubs.

#include <pthread.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

#include "nnsdk/audio_grafo.h"
#include "nnsdk/audio_salida.h"
#include "nnsdk/audio_voz.h"
#include "nnsdk/nvn/flags.h"
#include "nnsdk/os.h"
#include "nnsdk/types.h"

namespace nn::os {
class SystemEvent;  // su primer miembro es el SystemEventType: misma dirección
}

namespace nn::audio {

using nnsdk::audio::Biquad;
using nnsdk::audio::ContextoAdpcm;
using nnsdk::audio::ConversorSalida;
using nnsdk::audio::kFormatoAdpcm;
using nnsdk::audio::kFormatoPcm16;
using nnsdk::audio::kFormatoPcmFloat;
using nnsdk::audio::kSalidaHz;
using nnsdk::audio::kVozCanalesMax;
using nnsdk::audio::kVozOndasMax;
using nnsdk::audio::OndaVoz;
using nnsdk::audio::VozMezcla;

// --- Lo que el juego reserva y lee -------------------------------------------------------------------------------

// 0x38 bytes: InitializeAudioRendererParameter los pone todos (sdk+0x3af10) y el reproductor le reserva justo eso en
// la pila (main+0x399c64: sp+0x38, con d8 guardado en sp+0x70).
struct AudioRendererParameter {
    int32_t sampleRate;
    int32_t sampleCount;
    int32_t mixBufferCount;
    int32_t subMixCount;
    int32_t voiceCount;
    int32_t sinkCount;
    int32_t effectCount;
    int32_t performanceFrameCount;
    bool isVoiceDropEnabled;
    int32_t splitterCount;
    int32_t splitterSendChannelCount;
    int32_t renderingDevice;  // 0: el DSP; 1: la CPU
    int32_t executionMode;    // 0: automático; 1: manual
    uint32_t _magic;          // la revisión del SDK
};
static_assert(sizeof(AudioRendererParameter) == 0x38 && offsetof(AudioRendererParameter, splitterCount) == 0x24 &&
              offsetof(AudioRendererParameter, _magic) == 0x34);

// Dos punteros en el SDK (el objeto del servicio y el SystemEvent propio del modo manual, sdk+0x4c39c); el juego lo
// guarda en 16 bytes (main+0x399f4c: this+0xcb0) y lo pasa por valor en x0:x1 (main+0x399fac).
struct AudioRendererHandle {
    uint64_t id;
    uint64_t marca;
};
static_assert(sizeof(AudioRendererHandle) == 16);

namespace {
struct Configuracion;
struct InfoVoz;
struct InfoMix;
struct InfoSumidero;
struct InfoPool;
struct InfoSplitter;
struct InfoEfecto;
}  // namespace

// 0x78 bytes: los 15 punteros que escribe InitializeAudioRendererConfig (sdk+0x3b478..0x3b4bc), y lo que le reserva
// el reproductor (this+0xcc0..0xd38). Aquí solo hace falta uno, al estado que va en el work buffer.
struct AudioRendererConfig {
    uint64_t marca;
    Configuracion* c;
    uint64_t sin_uso[13];
};
static_assert(sizeof(AudioRendererConfig) == 0x78);

// Todos son un puntero a su estado dentro del config, como en el SDK (sdk+0x46288, sdk+0x43378, sdk+0x4453c,
// sdk+0x42850; en el de MH Stories 2 también SubMixType -> MixInfo, sdk+0x14d26c; SplitterType -> SplitterInfo,
// sdk+0x14c084; AuxType, BufferMixerType e I3dl2ReverbType -> EffectInfo, sdk+0x148618). El reproductor reserva 8 bytes
// para cada uno (this+0xd48, +0xd40, +0xd38 y +0x40 de cada ranura), MH Stories 2 igual (AuxType en this+0x30 con su
// buffer de envío en this+0x38, main+0x13d2f70).
struct VoiceType {
    enum PlayState : int { PlayState_Play = 0, PlayState_Stop = 1, PlayState_Pause = 2 };
    InfoVoz* info;
};
struct FinalMixType {
    InfoMix* info;
};
struct SubMixType {
    InfoMix* info;
};
struct DeviceSinkType {
    // 4 coeficientes (DeviceSinkType::DownMixParameter::CoeffCount, sdk+0x9ed948): frontal, central, LFE y trasero.
    struct DownMixParameter {
        float coeff[4];
    };
    InfoSumidero* info;
};
struct MemoryPoolType {
    enum State : int { State_RequestAttach = 0, State_Attached = 1, State_RequestDetach = 2, State_Detached = 3 };
    InfoPool* info;
};
struct SplitterType {
    InfoSplitter* info;
};
struct AuxType {
    InfoEfecto* info;
};
struct BufferMixerType {
    InfoEfecto* info;
};
struct I3dl2ReverbType {
    InfoEfecto* info;
};

// AppendWaveBuffer copia estos campos (sdk+0x46aa4..0x46aec); los tres últimos solo con MemberOptions, que el juego no
// usa. El reproductor rellena hasta contextSize (main+0x39a0ac..0x39a0d4) y deja 0x40 bytes por ranura.
struct WaveBuffer {
    const void* buffer;
    size_t size;
    int32_t startSampleOffset;  // en frames: la muestra es buffer[(start + frame) * canales + canal] (sdk+0x6d5b0)
    int32_t endSampleOffset;
    bool loop;
    bool isEndOfStream;
    const void* pContext;  // ADPCM: AdpcmContext de la muestra 0 (cabecera, h1, h2: 6 bytes)
    size_t contextSize;
    int32_t loopStartSampleOffset;
    int32_t loopEndSampleOffset;
    int32_t loopCount;
};
static_assert(sizeof(WaveBuffer) == 0x40 && offsetof(WaveBuffer, pContext) == 0x20);

enum SampleFormat : int {};  // Invalid 0, PcmInt8 1, PcmInt16 2, PcmInt24 3, PcmInt32 4, PcmFloat 5, Adpcm 6

// SetVoiceBiquadFilterParameter copia los 12 bytes a VoiceInfo+0x64 + 0xc * índice (sdk+0x14ddb0).
struct BiquadFilterParameter {
    bool enable;
    int16_t numerator[3];
    int16_t denominator[2];
};
static_assert(sizeof(BiquadFilterParameter) == 12);

// El mismo que en audio.cpp (el nombre del dispositivo, hasta 256 bytes con el cero).
struct AudioDeviceName {
    char name[256];
};

namespace {

constexpr int kPcmInt16 = 2;
constexpr uint32_t kRevision = 0x38564552;  // "REV8": common::GetCurrentRevision (sdk+0x482f0)
// Lo que dan AddDeviceSink sin sink libre (sdk+0x44550), OpenAudioRenderer con dos ya abiertos (sdk+0x4bf54) y
// EffectManager::Add sin efecto libre (sdk+0x148558).
constexpr Result kSinRecursos{0xa99};
constexpr int kMixBuffersVoz = 24;          // los mixVolume de cada canal de una voz (sdk+0x46344: 0x60 bytes)
constexpr int kMixBuffersMax = 24;          // MixInfo+0x24: mixVolume[24][24] (SetSubMixMixVolume, sdk+0x14d520)
constexpr int kSumideroEntradas = 6;        // AddDeviceSink copia como mucho 6 (sdk+0x444c0)
constexpr int32_t kSinDestino = 0x7fffffff; // VoiceInfo+0x98 hasta SetVoiceDestination (sdk+0x462e0); MixInfo+0x924
constexpr int32_t kSinSplitter = -1;        // VoiceInfo+0x9c y MixInfo+0x928 sin splitter (sdk+0x14d6e0, +0x14a760)
constexpr int32_t kMixFinal = 0;            // el id del final mix (sdk+0x43360); los submixes van de 1 en adelante
constexpr int kMuestrasMax = 240;           // sampleCount de 5 ms a 48 kHz, el mayor que deja pasar el parámetro
constexpr int kI3dl2CanalesMax = 6;         // I3dl2ReverbParameter: entradas y salidas de 6 (sdk+0x147ae8)
// Los que el juego espera del dispositivo con el downmix sin fijar: los habituales (en la consola esa bajada la hace el
// sistema, fuera del SDK).
constexpr float kDownmixDefecto[4] = {1.0f, 0.707f, 0.251f, 0.707f};

// Estados de un memory pool en el cliente (MemoryPoolInfo+0x10). Los pasos de RequestAttach/RequestDetach son los de
// MemoryPoolInfo::Attach (sdk+0x42b30, tabla 0xa36c24) y ::Detach (sdk+0x42c2c).
enum EstadoPool : int32_t {
    kPoolNuevo = 1,
    kPoolPideSoltar = 2,
    kPoolSuelto = 3,
    kPoolPideEnganchar = 4,
    kPoolEnganchado = 5,
    kPoolLiberado = 6,
};

// nn::audio::EffectType de los que hay (EffectManager::Add: BufferMixer 1 sdk+0x1463d4, Aux 2 sdk+0x14583c,
// I3dl2Reverb 5 sdk+0x1475f0) y el estado que el servidor devuelve en EffectInfo+0xc0 (OutStatus): 1 recién añadido,
// 3 en uso, 4 apagado. IsXxxRemovable pide 1 o 4 y el efecto apagado (sdk+0x145bfc, +0x14686c, +0x1479b4).
enum TipoEfecto : uint8_t { kEfectoLibre = 0, kEfectoBufferMixer = 1, kEfectoAux = 2, kEfectoI3dl2 = 5 };
enum UsoEfecto : uint8_t { kUsoNuevo = 1, kUsoEnUso = 3, kUsoQuitado = 4 };

// --- El estado del config, dentro del work buffer del juego (lo que el SDK llama VoiceInfo, MixInfo…) -------------

struct InfoOnda {
    const WaveBuffer* del_juego;  // lo que devuelve GetReleasedWaveBuffer: el juego los reconoce por su dirección
    const void* datos;
    size_t bytes;
    int32_t inicio, fin;
    bool bucle;
    bool hay_contexto;  // ADPCM: copia del pContext al hacer AppendWaveBuffer
    ContextoAdpcm contexto;
};

struct FiltroVoz {  // un BiquadFilterParameter
    bool enable;
    int16_t num[3], den[2];
};

struct InfoVoz {
    bool en_uso;
    uint8_t canales;
    uint8_t formato;  // SampleFormat
    int32_t hz;
    int32_t indice;
    uint32_t generacion;  // cambia en cada AcquireVoiceSlot: el mezclador reinicia su voz (el isNew del SDK)
    // SetVoiceVolume lo puede llamar otro hilo que el que actualiza (en el reproductor, el del juego: main+0x39aa6c).
    std::atomic<float> volumen, tono;
    std::atomic<uint8_t> estado;  // VoiceType::PlayState
    int32_t destino;              // id del mix (kSinDestino si va a un splitter o a ninguna parte)
    int32_t destino_splitter;     // id del splitter (kSinSplitter)
    float mezcla[kVozCanalesMax][kMixBuffersVoz];  // SetVoiceMixVolume(canal, buffer del mix)
    int16_t coef[16];                              // AdpcmParameter (VoiceInfo+0x88 apunta al del juego)
    FiltroVoz biquad[2];
    // El anillo de WaveBuffer del cliente (VoiceInfo+0x10/+0x7c/+0x80/+0x30/+0x1b8/+0x1c8).
    InfoOnda ondas[kVozOndasMax];
    uint32_t adjuntados;  // el n-ésimo va a ondas[n % 4]
    uint32_t enviados;    // de ellos, los que ya tiene el mezclador
    uint32_t devueltos;   // los que ya ha recogido GetReleasedWaveBuffer
    uint32_t consumidos;  // los que el mezclador había tocado en el último RequestUpdate
    int64_t tocados;      // frames que la voz había tocado en el último RequestUpdate (GetVoicePlayedSampleCount)
};

// MixInfo (0x930 bytes en el SDK: MixManager::Acquire, sdk+0x14a6f0): el final mix es el 0 y los submixes del 1 en
// adelante. +0 volumen, +4 frecuencia, +8 buffers, +0x10 id, +0x14 efectos (su orden de proceso), +0x24 la matriz de
// volúmenes hacia los buffers del destino, +0x924 el mix de destino y +0x928 el splitter de destino.
struct InfoMix {
    bool en_uso;
    int32_t buffers;
    float volumen;
    int32_t id;
    int32_t hz;
    int32_t destino;
    int32_t destino_splitter;
    int32_t efectos;
    float mezcla[kMixBuffersMax][kMixBuffersMax];
};

struct InfoSumidero {
    bool en_uso;
    int32_t entradas;
    int8_t entrada[kSumideroEntradas];  // el buffer del final mix que alimenta cada canal del dispositivo
    bool downmix;                       // SetDownMixParameterEnabled (DeviceSinkInfo+0x11b, sdk+0x14b9e0)
    float coef[4];                      // SetDownMixParameter (DeviceSinkInfo+0x11c, sdk+0x14b924)
};

struct InfoPool {
    bool en_uso;
    int32_t estado;
    void* direccion;
    size_t bytes;
};

// SplitterInfo: canales x destinos SplitterDestinationData encadenados, del destino d y el canal c el d*canales + c
// (SplitterInfo::GetDestinationData, sdk+0x14d0d0). Cada uno lleva el mix de destino y 24 volúmenes hacia sus buffers
// (SplitterDestinationData: +0x14 el mix, +0x18 los volúmenes; sdk+0x14ca94).
struct InfoDestino {
    bool en_uso;
    int32_t mix;
    int32_t siguiente;  // -1 al final de la cadena
    float volumen[kMixBuffersMax];
};

struct InfoSplitter {
    bool en_uso;
    int32_t hz, canales, destinos;
    int32_t primero;     // índice en el array de destination data (-1: ninguno)
    InfoDestino* pool;   // Configuracion::destinos: SetSplitterMixVolume no recibe el config
    int32_t n_pool;
};

// EffectInfo (0xe0 bytes en el SDK: EffectManager::Add, sdk+0x148500). Los parámetros, en su orden: BufferMixer
// (+0x20 entradas, +0x38 salidas, +0x50 volúmenes, +0xb0 cuántos: sdk+0x146418), Aux (+0x50 canales, +0x54 frecuencia,
// +0x58 countMax, +0x5c buffers del mix, +0x60..+0x78 los dos AuxBufferInfo y sus datos, +0x80 frames de 1 canal que
// caben, +0x84 muestras que caben, +0x88 sampleCount: sdk+0x1458c0..0x145920) e I3dl2Reverb (I3dl2ReverbParameter:
// +0x20 entradas, +0x26 salidas, +0x2c canales máximos, +0x2e canales, +0x34 frecuencia, +0x38..+0x64 los parámetros
// en el orden de abajo y +0x68 su estado: sdk+0x147628..0x1476d8 los valores por defecto).
struct InfoEfecto {
    uint8_t tipo;
    bool activo;  // enabled (+0x2): AddXxx lo deja a true
    uint8_t uso;  // +0xc0
    int32_t mix;
    int32_t orden;
    int8_t entrada[kMixBuffersMax], salida[kMixBuffersMax];
    int32_t canales;
    float volumen[kMixBuffersMax];  // BufferMixer
    // Aux
    uint8_t* envio;
    uint8_t* retorno;
    int32_t hz, canales_max, muestras, bloques, capacidad;
    uint32_t cuenta_max;
    // I3dl2Reverb
    void* trabajo;
    size_t trabajo_bytes;
    uint8_t estado;  // ParameterState (+0x68)
    float room_hf_gain, hf_reference, decay_time, hf_decay_ratio, room_gain, reflections_gain, reverb_gain, diffusion,
        reflections_delay, reverb_delay, density, dry_gain;
};

constexpr uint64_t kMarcaConfig = 0x31676663'6f647561;  // "audocfg1"
constexpr uint64_t kMarcaHandle = 0x316e6572'6f647561;  // "audoren1"

struct Configuracion {
    uint64_t marca;
    int32_t hz, n_voces, n_pools, n_sumideros, mix_buffers;
    int32_t voces_usadas, canales_usados;
    uint32_t generacion;
    uint64_t renderer;  // el del último RequestUpdate: los Release* le quitan ya lo suyo al mezclador
    InfoMix mix_final;
    InfoVoz* voces;
    InfoPool* pools;
    InfoSumidero* sumideros;
    // Lo del grafo.
    int32_t muestras;           // sampleCount (MixManager::GetMixBufferSampleCount)
    int32_t buffers_usados;     // los de los mixes adquiridos (MixManager+0x14)
    int32_t n_submixes, n_splitters, n_destinos, n_efectos;
    int32_t destinos_libres;
    InfoMix* submixes;
    InfoSplitter* splitters;
    InfoDestino* destinos;
    InfoEfecto* efectos;
};

size_t alinear(size_t n, size_t a) { return (n + a - 1) & ~(a - 1); }

// Las cuentas del config salen del parámetro como en el SDK: voiceCount voces y voiceCount canales entre todas
// (VoiceInfoManager::Initialize, sdk+0x46e28 y sdk+0x46fbc), y effectCount + 4 * voiceCount memory pools
// (MemoryPoolManager::GetWorkBufferSize, sdk+0x42d74). subMixCount submixes, splitterCount splitters con
// splitterSendChannelCount SplitterDestinationData entre todos y effectCount efectos (InitializeAudioRendererConfig de
// MH Stories 2, sdk+0x143718..0x143804).
int pools_de(const AudioRendererParameter& p) { return p.effectCount + 4 * p.voiceCount; }

bool parametro_cabe(const AudioRendererParameter& p) {
    return p.voiceCount >= 1 && p.voiceCount <= 1024 && p.sinkCount >= 0 && p.sinkCount <= 256 && p.effectCount >= 0 &&
           p.effectCount <= 256 && p.subMixCount >= 0 && p.subMixCount <= 256 && p.splitterCount >= 0 &&
           p.splitterCount <= 4096 && p.splitterSendChannelCount >= 0 && p.splitterSendChannelCount <= 65536;
}

size_t bytes_config(const AudioRendererParameter& p) {
    return alinear(sizeof(Configuracion), 16) + alinear(sizeof(InfoVoz) * size_t(p.voiceCount), 16) +
           alinear(sizeof(InfoPool) * size_t(pools_de(p)), 16) +
           alinear(sizeof(InfoSumidero) * size_t(p.sinkCount), 16) +
           alinear(sizeof(InfoMix) * size_t(p.subMixCount), 16) +
           alinear(sizeof(InfoSplitter) * size_t(p.splitterCount), 16) +
           alinear(sizeof(InfoDestino) * size_t(p.splitterSendChannelCount), 16) +
           alinear(sizeof(InfoEfecto) * size_t(p.effectCount), 16);
}

Configuracion* config_de(const AudioRendererConfig* config) {
    return config && config->marca == kMarcaConfig ? config->c : nullptr;
}

InfoMix* mix_por_id(Configuracion& c, int32_t id) {
    if (id == kMixFinal) return &c.mix_final;
    return id >= 1 && id <= c.n_submixes ? &c.submixes[id - 1] : nullptr;
}

// MixManager::Acquire (sdk+0x14a734): volumen 1, sin destino, la matriz a cero (AcquireSubMix, sdk+0x14d28c).
void iniciar_mix(InfoMix& m, int32_t id, int32_t hz, int32_t buffers) {
    std::memset(&m, 0, sizeof m);
    m.en_uso = true;
    m.buffers = buffers;
    m.volumen = 1.0f;
    m.id = id;
    m.hz = hz;
    m.destino = kSinDestino;
    m.destino_splitter = kSinSplitter;
}

// --- El mezclador ------------------------------------------------------------------------------------------------

// Una salida de un canal de una voz a un mix buffer (global) con el volumen del frame anterior y el de ahora: el
// servidor la mezcla con rampa lineal de uno a otro a lo largo del frame (MixRamp).
struct SalidaVoz {
    uint8_t canal;
    uint16_t buffer;
    float antes, ahora;
};
constexpr int kSalidasVoz = 64;

struct VozRenderer {
    VozMezcla mezcla;
    uint32_t generacion = 0;
    uint32_t base = 0;  // los WaveBuffer que la voz del config ya tenía consumidos cuando llegó a este renderer
    bool activa = false;
    // Con grafo:
    int n_salidas = 0;
    SalidaVoz salidas[kSalidasVoz];
    Biquad biquad[2];
    float ultimo[kVozCanalesMax] = {};  // la última muestra de cada canal (para el depop al cortarla)
};

// La foto del grafo que hace cada RequestUpdate (como el servidor con lo que le manda el cliente).
struct MixR {
    bool en_uso = false;
    int buffers = 0, offset = 0;  // sus buffers son [offset, offset + buffers) de los del renderer
    float volumen = 1;
    int destino = kSinDestino, splitter = kSinSplitter;
    int primer_efecto = 0, n_efectos = 0;
    float mezcla[kMixBuffersMax * kMixBuffersMax] = {};  // [origen * 24 + destino]
};
struct SplitterR {
    bool en_uso = false;
    int canales = 1, primero = 0, n = 0;  // sus destination data son destinos[primero, primero + n)
};
struct DestinoR {
    int mix;
    float volumen[kMixBuffersMax];
};
struct EfectoR {
    const InfoEfecto* origen;  // el del config: Remove* lo quita de aquí al momento
    uint8_t tipo;
    bool activo;
    int mix, canales;
    int8_t entrada[kMixBuffersMax], salida[kMixBuffersMax];
    float volumen[kMixBuffersMax];
    uint8_t* envio;  // Aux: null si sus buffers no están en un memory pool enganchado (el servidor no lo procesa)
    uint8_t* retorno;
    uint32_t cuenta_max;
    float seco;
};
struct SumideroR {
    bool en_uso = false;
    int entradas = 0;
    int8_t entrada[kSumideroEntradas] = {};
    float coef[4] = {};
};

struct Renderer {
    uint64_t id = 0;
    bool en_marcha = false;
    os::SystemEventType* evento = nullptr;
    int hz = kSalidaHz;
    std::vector<VozRenderer> voces;
    float depop[2] = {};
    // DEPURACIÓN (registro): lo del informe.
    uint64_t frames = 0, actualizaciones = 0, ondas = 0;
    float pico = 0;

    // El grafo (con grafo = false no se usa nada de esto). Todo reservado al abrir: ni el callback ni RequestUpdate
    // reservan memoria.
    bool grafo = false;
    int muestras = 0, n_buffers = 0;
    std::vector<MixR> mixes;
    std::vector<int> orden;        // los mixes en uso en orden de proceso (cada uno antes que sus destinos)
    std::vector<uint8_t> visto;    // para ordenar
    std::vector<SplitterR> splitters;
    std::vector<DestinoR> destinos;
    std::vector<EfectoR> efectos;  // agrupados por mix y en su orden de proceso
    std::vector<SumideroR> sumideros;
    std::vector<float> buffers;    // n_buffers x muestras
    std::vector<float> depop_buf;  // lo que queda de las voces cortadas, por mix buffer
    float tmp[kVozCanalesMax][kMuestrasMax] = {};
    float listo[kMuestrasMax * 2] = {};  // el último frame del device sink, estéreo intercalado
    int listo_pos = 0, listo_n = 0;
    ConversorSalida conversor;
    uint64_t salidas_perdidas = 0;  // DEPURACIÓN: salidas de voz que no cabían en kSalidasVoz

    void preparar_grafo(const AudioRendererParameter& p) {
        grafo = true;
        hz = p.sampleRate;
        muestras = std::clamp(p.sampleCount, 1, kMuestrasMax);
        n_buffers = std::max(p.mixBufferCount, 0);
        mixes.resize(size_t(1 + p.subMixCount));
        orden.reserve(mixes.size());
        visto.resize(mixes.size());
        splitters.resize(size_t(p.splitterCount));
        destinos.reserve(size_t(p.splitterSendChannelCount));
        efectos.reserve(size_t(p.effectCount));
        sumideros.resize(size_t(p.sinkCount));
        buffers.assign(size_t(n_buffers) * size_t(muestras), 0.0f);
        depop_buf.assign(size_t(n_buffers), 0.0f);
        conversor.configurar(hz, kSalidaHz);
    }

    // Con g_m, en el callback de AAudio: suma `frames` frames a `bloque` (estéreo intercalado).
    void mezclar(float* bloque, size_t n) {
        if (grafo) {
            salida_grafo(bloque, n);
        } else {
            for (VozRenderer& v : voces)
                if (v.activa) v.mezcla.mezclar(bloque, n);
            if (depop[0] != 0 || depop[1] != 0) {
                for (size_t i = 0; i < n; i++)
                    for (int k = 0; k < 2; k++) bloque[2 * i + k] += depop[k] *= nnsdk::audio::kDepopCaida;
                for (float& d : depop)
                    if (std::fabs(d) < 0.5f) d = 0;
            }
        }
        for (size_t i = 0; i < 2 * n; i++) pico = std::max(pico, std::fabs(bloque[i]));
        frames += n;
    }
    void descartar(size_t n) {
        if (grafo) {
            salida_grafo(nullptr, n);  // el DSP sigue: los Aux y las voces avanzan igual
            return;
        }
        for (VozRenderer& v : voces)
            if (v.activa) v.mezcla.descartar(n);
        depop[0] = depop[1] = 0;
    }

    // --- El grafo, frame a frame ---

    bool mix_valido(int id) const { return id >= 0 && id < int(mixes.size()) && mixes[size_t(id)].en_uso; }
    float* buffer(int b) { return buffers.data() + size_t(b) * size_t(muestras); }

    // `n` frames a 48 kHz del device sink (null: se mezclan y se tiran).
    void salida_grafo(float* bloque, size_t n) {
        if (conversor.directo()) {
            for (size_t hecho = 0; hecho < n;) {
                if (listo_pos == listo_n) frame();
                const size_t k = std::min(n - hecho, size_t(listo_n - listo_pos));
                if (bloque)
                    for (size_t i = 0; i < 2 * k; i++) bloque[2 * hecho + i] += listo[2 * listo_pos + i];
                hecho += k;
                listo_pos += int(k);
            }
            return;
        }
        for (size_t i = 0; i < n; i++) {
            while (conversor.fase >= ConversorSalida::kUno) {
                if (listo_pos == listo_n) frame();
                conversor.meter(listo[2 * listo_pos], listo[2 * listo_pos + 1]);
                listo_pos++;
                conversor.fase -= ConversorSalida::kUno;
            }
            if (bloque) {
                const float t = float(conversor.fase) * (1.0f / float(ConversorSalida::kUno));
                bloque[2 * i] += ConversorSalida::interpolar(conversor.h[0], t);
                bloque[2 * i + 1] += ConversorSalida::interpolar(conversor.h[1], t);
            }
            conversor.fase += conversor.paso;
        }
    }

    // Un frame de audio: las voces a sus buffers, el depop, los mixes en orden y el device sink a `listo`.
    void frame() {
        const int N = muestras;
        std::fill(buffers.begin(), buffers.end(), 0.0f);
        for (VozRenderer& v : voces)
            if (v.activa) voz(v);
        for (int b = 0; b < n_buffers; b++) {
            float d = depop_buf[size_t(b)];
            if (d == 0) continue;
            float* x = buffer(b);
            for (int i = 0; i < N; i++) x[i] += d, d *= nnsdk::audio::kDepopCaida;
            depop_buf[size_t(b)] = std::fabs(d) < 0.5f ? 0.0f : d;
        }
        for (int id : orden) procesar_mix(id);
        sumidero();
        listo_pos = 0;
        listo_n = N;
    }

    void voz(VozRenderer& v) {
        const int N = muestras;
        float* canales[kVozCanalesMax];
        for (int c = 0; c < kVozCanalesMax; c++) canales[c] = tmp[c];
        if (!v.mezcla.generar(canales, size_t(N))) return;
        const int nc = v.mezcla.canales();
        for (Biquad& f : v.biquad)
            if (f.activo)
                for (int c = 0; c < nc; c++) f.aplicar(tmp[c], size_t(N), c);
        for (int c = 0; c < nc; c++) v.ultimo[c] = tmp[c][N - 1];
        int k = 0;
        for (int s = 0; s < v.n_salidas; s++) {
            SalidaVoz o = v.salidas[s];
            if (o.buffer >= n_buffers || o.canal >= nc) continue;
            float* d = buffer(o.buffer);
            const float* x = tmp[o.canal];
            if (o.antes == o.ahora) {
                const float g = o.ahora;
                if (g != 0)
                    for (int i = 0; i < N; i++) d[i] += x[i] * g;
            } else {
                const float g = o.antes, paso = (o.ahora - o.antes) / float(N);
                for (int i = 0; i < N; i++) d[i] += x[i] * (g + paso * float(i));
            }
            o.antes = o.ahora;
            if (o.ahora != 0) v.salidas[k++] = o;  // las que han bajado a cero ya no hacen falta
        }
        v.n_salidas = k;
    }

    // Una voz que sonaba deja de sonar de golpe: lo último de cada salida queda en su mix buffer y cae poco a poco
    // (DepopPrepare + DepopForMixBuffers).
    void depop_voz(VozRenderer& v) {
        for (int s = 0; s < v.n_salidas; s++) {
            const SalidaVoz& o = v.salidas[s];
            if (o.buffer < n_buffers && o.canal < kVozCanalesMax) depop_buf[o.buffer] += v.ultimo[o.canal] * o.antes;
        }
        std::fill(std::begin(v.ultimo), std::end(v.ultimo), 0.0f);
    }

    void mezclar_a(int origen, int destino, float g) {
        const float* x = buffer(origen);
        float* d = buffer(destino);
        for (int i = 0; i < muestras; i++) d[i] += x[i] * g;
    }

    void procesar_mix(int id) {
        MixR& m = mixes[size_t(id)];
        for (int e = 0; e < m.n_efectos; e++) aplicar_efecto(efectos[size_t(m.primer_efecto + e)], m);
        if (id == kMixFinal) {  // el volumen del final mix; luego, el device sink
            if (m.volumen != 1.0f)
                for (int b = 0; b < m.buffers; b++) {
                    float* x = buffer(m.offset + b);
                    for (int i = 0; i < muestras; i++) x[i] *= m.volumen;
                }
            return;
        }
        // Un submix va a su mix de destino o, si no tiene, a su splitter (CommandGenerator: el mix tiene prioridad).
        if (m.destino != id && mix_valido(m.destino)) {
            const MixR& d = mixes[size_t(m.destino)];
            for (int i = 0; i < m.buffers; i++)
                for (int j = 0; j < d.buffers; j++) {
                    const float g = m.volumen * m.mezcla[i * kMixBuffersMax + j];
                    if (g != 0) mezclar_a(m.offset + i, d.offset + j, g);
                }
        } else if (m.splitter >= 0 && m.splitter < int(splitters.size()) && splitters[size_t(m.splitter)].en_uso) {
            const SplitterR& s = splitters[size_t(m.splitter)];
            for (int k = 0; k < s.n; k++) {
                const DestinoR& dd = destinos[size_t(s.primero + k)];
                const int canal = k % s.canales;
                if (canal >= m.buffers || dd.mix == id || !mix_valido(dd.mix)) continue;
                const MixR& d = mixes[size_t(dd.mix)];
                for (int j = 0; j < d.buffers; j++) {
                    const float g = m.volumen * dd.volumen[j];
                    if (g != 0) mezclar_a(m.offset + canal, d.offset + j, g);
                }
            }
        }
    }

    // Las entradas y salidas de los efectos son buffers del mix al que van (CommandGenerator les suma su offset y el
    // DSP se salta los negativos o fuera de rango, sdk+0x1746a4).
    void aplicar_efecto(const EfectoR& e, const MixR& m) {
        auto vale = [&](int8_t b) { return b >= 0 && b < m.buffers; };
        const int N = muestras;
        switch (e.tipo) {
        case kEfectoBufferMixer:  // out += in * volumen (MixCommand), solo encendido
            if (!e.activo) break;
            for (int i = 0; i < e.canales; i++)
                if (vale(e.entrada[i]) && vale(e.salida[i]) && e.volumen[i] != 0)
                    mezclar_a(m.offset + e.entrada[i], m.offset + e.salida[i], e.volumen[i]);
            break;
        case kEfectoAux: {
            if (!e.envio || !e.retorno) break;  // sin mapear: el servidor no genera sus comandos
            for (int i = 0; i < e.canales; i++) {
                if (!vale(e.entrada[i]) || !vale(e.salida[i])) continue;
                float* in = buffer(m.offset + e.entrada[i]);
                float* out = buffer(m.offset + e.salida[i]);
                if (!e.activo) {
                    nnsdk::audio::aux_reiniciar_dsp(e.envio);
                    nnsdk::audio::aux_reiniciar_dsp(e.retorno);
                    if (in != out) std::memcpy(out, in, sizeof(float) * size_t(N));
                    continue;
                }
                // El canal i en i * sampleCount; el último avanza las dos cuentas el frame entero.
                const uint32_t desp = uint32_t(i) * uint32_t(N);
                const uint32_t avance = i == e.canales - 1 ? uint32_t(e.canales) * uint32_t(N) : 0;
                nnsdk::audio::aux_escribir_dsp(e.envio, e.cuenta_max, in, uint32_t(N), desp, avance);
                const uint32_t leido =
                    nnsdk::audio::aux_leer_dsp(e.retorno, e.cuenta_max, out, uint32_t(N), desp, avance);
                if (leido < uint32_t(N)) std::memset(out + leido, 0, sizeof(float) * (size_t(N) - leido));
            }
            break;
        }
        case kEfectoI3dl2:
            // Sin reverberación: la salida es la entrada por dryGain (el camino seco de ApplyI3dl2ReverbEffect); la
            // parte húmeda (reflexiones y cola) no está. Apagado, la entrada pasa tal cual (…EffectBypass,
            // sdk+0x17b940).
            for (int i = 0; i < e.canales; i++) {
                if (!vale(e.entrada[i]) || !vale(e.salida[i])) continue;
                float* in = buffer(m.offset + e.entrada[i]);
                float* out = buffer(m.offset + e.salida[i]);
                if (e.activo) {
                    for (int k = 0; k < N; k++) out[k] = in[k] * e.seco;
                } else if (in != out) {
                    std::memcpy(out, in, sizeof(float) * size_t(N));
                }
            }
            break;
        default: break;
        }
    }

    // El final mix por cada device sink a estéreo: 1 entrada a los dos lados, 2 tal cual, 6 (5.1: FL FR C LFE BL BR)
    // con los 4 coeficientes del downmix.
    void sumidero() {
        const int N = muestras;
        std::fill(std::begin(listo), std::begin(listo) + 2 * N, 0.0f);
        if (!mix_valido(kMixFinal)) return;
        const MixR& f = mixes[kMixFinal];
        for (const SumideroR& s : sumideros) {
            if (!s.en_uso || s.entradas < 1) continue;
            const float* x[kSumideroEntradas] = {};
            for (int e = 0; e < s.entradas && e < kSumideroEntradas; e++)
                if (s.entrada[e] >= 0 && s.entrada[e] < f.buffers) x[e] = buffer(f.offset + s.entrada[e]);
            auto en = [&](int e, int i) { return x[e] ? x[e][i] : 0.0f; };
            for (int i = 0; i < N; i++) {
                float l, r;
                if (s.entradas == 1) {
                    l = r = en(0, i);
                } else if (s.entradas == kSumideroEntradas) {
                    const float comun = en(2, i) * s.coef[1] + en(3, i) * s.coef[2];
                    l = en(0, i) * s.coef[0] + comun + en(4, i) * s.coef[3];
                    r = en(1, i) * s.coef[0] + comun + en(5, i) * s.coef[3];
                } else {
                    l = en(0, i), r = en(1, i);
                }
                listo[2 * i] += l;
                listo[2 * i + 1] += r;
            }
        }
    }

    // Cada mix antes que aquellos a los que manda (DFS; un ciclo se corta donde se cierra).
    void visitar(int id) {
        if (visto[size_t(id)]) return;
        visto[size_t(id)] = 1;
        const MixR& m = mixes[size_t(id)];
        if (m.en_uso && id != kMixFinal) {
            if (m.destino != id && mix_valido(m.destino)) {
                visitar(m.destino);
            } else if (m.splitter >= 0 && m.splitter < int(splitters.size()) && splitters[size_t(m.splitter)].en_uso) {
                const SplitterR& s = splitters[size_t(m.splitter)];
                for (int k = 0; k < s.n; k++)
                    if (mix_valido(destinos[size_t(s.primero + k)].mix)) visitar(destinos[size_t(s.primero + k)].mix);
            }
        }
        if (m.en_uso) orden.push_back(id);
    }
    void ordenar() {
        orden.clear();
        std::fill(visto.begin(), visto.end(), 0);
        for (int id = 0; id < int(mixes.size()); id++) visitar(id);
        std::reverse(orden.begin(), orden.end());
    }
};

// Uno para todo: el callback de AAudio lo toma en cada ráfaga (solo si hay algún renderer en marcha) y el juego en
// RequestUpdate, Start/Stop/Close y los Acquire/Release, que son cuentas cortas. Con él tomado no se escribe en el
// log, no se mira ningún interruptor ni se llama a audio.cpp.
// Ni él ni la tabla se destruyen nunca: el hilo del evento y el callback de AAudio siguen hasta que muere el proceso,
// también mientras corren los destructores estáticos de la salida.
std::mutex& g_m = *new std::mutex;
constexpr int kRenderersMax = 2;  // los que deja abrir la consola por proceso (sdk+0x4bf58)
auto& g_renderers = *new std::array<std::unique_ptr<Renderer>, kRenderersMax>;
std::atomic<int> g_en_marcha{0};
uint64_t g_serie = 0;
// SetAudioDeviceOutputVolume del dispositivo activo: multiplica lo que sale de los renderers.
std::atomic<float> g_volumen_salida{1.0f};

Renderer* buscar(uint64_t id) {  // con g_m
    Renderer* r = id ? g_renderers[id % kRenderersMax].get() : nullptr;
    return r && r->id == id ? r : nullptr;
}
Renderer* buscar(const AudioRendererHandle& h) { return h.marca == kMarcaHandle ? buscar(h.id) : nullptr; }

constexpr size_t kBloque = 256;

void fuente_mezclar(int16_t* salida, size_t frames) {
    if (g_en_marcha.load(std::memory_order_relaxed) == 0) return;
    const float volumen = g_volumen_salida.load(std::memory_order_relaxed);
    std::lock_guard lock(g_m);
    float bloque[kBloque * 2];
    for (size_t hecho = 0; hecho < frames;) {
        const size_t n = std::min(frames - hecho, kBloque);
        std::memset(bloque, 0, n * 2 * sizeof(float));
        for (auto& r : g_renderers)
            if (r && r->en_marcha) r->mezclar(bloque, n);
        int16_t* out = salida + hecho * 2;
        for (size_t i = 0; i < 2 * n; i++) {
            if (bloque[i] == 0) continue;
            const float s = volumen == 1.0f ? bloque[i] : bloque[i] * volumen;
            out[i] = static_cast<int16_t>(std::clamp<long>(out[i] + std::lrintf(s), -32768, 32767));
        }
        hecho += n;
    }
}

void fuente_descartar(size_t frames) {
    if (g_en_marcha.load(std::memory_order_relaxed) == 0) return;
    std::lock_guard lock(g_m);
    for (auto& r : g_renderers)
        if (r && r->en_marcha) r->descartar(frames);
}

constexpr nnsdk::audio::FuenteExtra kFuente{fuente_mezclar, fuente_descartar};

// --- El evento del renderer --------------------------------------------------------------------------------------
// El servidor señala el SystemEvent de OpenAudioRenderer una vez por frame de audio (sampleCount muestras: 5 ms a 32 y
// a 48 kHz) y solo con el renderer en marcha (AudioRenderSystem::SendCommandToDsp, sdk+0x5a108..0x5a244); el evento es
// AutoClear (sdk+0x4c3b0). El hilo del reproductor no hace nada hasta que llega (main+0x39733c), así que aquí lo da un
// hilo propio cada 5 ms mientras haya algún renderer en marcha, y duerme sin gastar nada si no lo hay (en Disco Elysium,
// casi siempre). El juego destruye el evento antes de parar el renderer (main+0x397c70): se señala solo si sigue vivo.

constexpr auto kPeriodo = std::chrono::milliseconds(5);
constexpr auto kInforme = std::chrono::seconds(5);
std::condition_variable& g_tic_cv = *new std::condition_variable;
bool g_tic_creado = false;  // con g_m

void hilo_tic() {
#if defined(__ANDROID__) || defined(__linux__)
    pthread_setname_np(pthread_self(), "AudioRenderer");
#endif
    using reloj = std::chrono::steady_clock;
    auto siguiente = reloj::now(), informe = siguiente + kInforme;
    for (;;) {
        struct {
            os::SystemEventType* evento;
            uint64_t id;
        } avisos[kRenderersMax];
        int n = 0;
        char texto[kRenderersMax][320];
        int n_texto = 0;
        const bool registro = NVN_FLAG("registro");  // fuera del cerrojo
        {
            std::unique_lock lock(g_m);
            if (g_en_marcha.load() == 0) {
                g_tic_cv.wait(lock, [] { return g_en_marcha.load() > 0; });
                siguiente = reloj::now();
                informe = siguiente + kInforme;
            }
            const bool toca_informe = siguiente >= informe;
            for (auto& r : g_renderers) {
                if (!r || !r->en_marcha) continue;
                if (r->evento) avisos[n++] = {r->evento, r->id};
                if (!toca_informe) continue;
                if (registro) {
                    int sonando = 0, en_cola = 0;
                    for (const VozRenderer& v : r->voces) {
                        if (!v.activa) continue;
                        sonando += v.mezcla.estado() == VozMezcla::kSonando;
                        en_cola += v.mezcla.en_cola();
                    }
                    char grafo[96] = "";
                    if (r->grafo) {
                        int aux = 0;
                        for (const EfectoR& e : r->efectos) aux += e.tipo == kEfectoAux && e.envio && e.activo;
                        snprintf(grafo, sizeof grafo, "; grafo: %zu mixes, %zu efectos (%d Aux), %llu salidas perdidas",
                                 r->orden.size(), r->efectos.size(), aux,
                                 static_cast<unsigned long long>(r->salidas_perdidas));
                    }
                    snprintf(texto[n_texto++], sizeof texto[0],
                             "[audio] renderer %llu: %.1f s tocados, %llu RequestUpdate, %llu WaveBuffer, %d voces "
                             "sonando con %d buffers en cola, pico %.0f%s%s\n",
                             static_cast<unsigned long long>(r->id >> 8), double(r->frames) / kSalidaHz,
                             static_cast<unsigned long long>(r->actualizaciones),
                             static_cast<unsigned long long>(r->ondas), sonando, en_cola, double(r->pico), grafo,
                             r->evento ? "" : " (el juego ya destruyó su evento)");
                }
                r->frames = r->actualizaciones = r->ondas = 0;
                r->pico = 0;
            }
            if (toca_informe) informe = siguiente + kInforme;
        }
        for (int i = 0; i < n_texto; i++) fputs(texto[i], stdout);
        for (int i = 0; i < n; i++) {
            if (nnsdk::signal_system_event_if_alive(avisos[i].evento)) continue;
            std::lock_guard lock(g_m);  // el juego lo destruyó: esa dirección ya no es nuestra
            if (Renderer* r = buscar(avisos[i].id); r && r->evento == avisos[i].evento) r->evento = nullptr;
        }
        siguiente += kPeriodo;
        if (const auto ahora = reloj::now(); siguiente < ahora) siguiente = ahora + kPeriodo;  // sin ráfagas de atrasos
        std::this_thread::sleep_until(siguiente);
    }
}

// Con g_m: un renderer más (o menos) en marcha.
void contar_en_marcha(int delta) {
    g_en_marcha.fetch_add(delta);
    if (delta > 0) {
        if (!g_tic_creado) {
            g_tic_creado = true;
            std::thread(hilo_tic).detach();
        }
        g_tic_cv.notify_all();
    }
}

// --- RequestUpdate: el config pasa al mezclador ---------------------------------------------------------------------

// Cuánto de cada canal de la voz llega a cada canal del dispositivo: volumen de la voz por el de mezcla hacia cada
// buffer del final mix, por el volumen del mix, y de ahí por las entradas del device sink (la entrada i es el buffer
// del mix que alimenta el canal i del dispositivo: server::CommandGenerator::GenerateDeviceSinkCommand, sdk+0x5f214).
// El reproductor nunca pasa de 2 entradas con el dispositivo en estéreo (main+0x399c9c). Con 6 (5.1) se baja a
// estéreo con frontal 1, central 0.707, LFE 0.251 y trasero 0.707 (kDownmixDefecto) o con los coeficientes del juego
// si ha encendido su downmix.
void ganancias(const Configuracion& c, const InfoVoz& v, float g[kVozCanalesMax][2]) {
    std::memset(g, 0, sizeof(float) * kVozCanalesMax * 2);
    if (v.destino != kMixFinal || !c.mix_final.en_uso) return;
    float ruta[kMixBuffersVoz][2] = {};
    bool hay = false;
    for (int i = 0; i < c.n_sumideros; i++) {
        const InfoSumidero& s = c.sumideros[i];
        if (!s.en_uso) continue;
        const float* k = s.downmix ? s.coef : kDownmixDefecto;
        const float k51[kSumideroEntradas][2] = {{k[0], 0},    {0, k[0]}, {k[1], k[1]},
                                                 {k[2], k[2]}, {k[3], 0}, {0, k[3]}};
        for (int e = 0; e < s.entradas && e < kSumideroEntradas; e++) {
            const int d = s.entrada[e];
            if (d < 0 || d >= kMixBuffersVoz || d >= c.mix_final.buffers) continue;
            hay = true;
            if (s.entradas == 1) {
                ruta[d][0] += 1, ruta[d][1] += 1;
            } else if (s.entradas == kSumideroEntradas) {
                ruta[d][0] += k51[e][0], ruta[d][1] += k51[e][1];
            } else if (e < 2) {
                ruta[d][e] += 1;
            }
        }
    }
    if (!hay) return;
    const float vol = v.volumen.load(std::memory_order_relaxed) * c.mix_final.volumen;
    for (int canal = 0; canal < v.canales; canal++)
        for (int d = 0; d < kMixBuffersVoz && d < c.mix_final.buffers; d++) {
            const float m = v.mezcla[canal][d] * vol;
            g[canal][0] += m * ruta[d][0];
            g[canal][1] += m * ruta[d][1];
        }
}

bool dentro(const void* p, size_t bytes, const InfoPool& pool) {
    const auto a = reinterpret_cast<uintptr_t>(p), lo = reinterpret_cast<uintptr_t>(pool.direccion);
    return p && a >= lo && a + bytes <= lo + pool.bytes;
}

// Lo que el servidor puede leer: memoria de un memory pool enganchado (PoolMapper::TryAttachBuffer). Mientras pide
// soltarse sigue enganchado.
bool mapeado(const Configuracion& c, const void* p, size_t bytes) {
    for (int i = 0; i < c.n_pools; i++) {
        const InfoPool& pool = c.pools[i];
        if (pool.en_uso && (pool.estado == kPoolEnganchado || pool.estado == kPoolPideSoltar) && dentro(p, bytes, pool))
            return true;
    }
    return false;
}

// Con g_m: la foto del grafo, en el orden del servidor (UpdateMixes, UpdateSplitter, UpdateEffects, UpdateSinks;
// las voces, después, con los offsets de los mixes ya puestos).
void actualizar_grafo(Renderer& r, Configuracion& c) {
    // Mixes: los buffers de cada uno, uno tras otro por orden de id (como MixContext).
    const int nm = std::min(1 + c.n_submixes, int(r.mixes.size()));
    int offset = 0;
    for (int id = 0; id < int(r.mixes.size()); id++) {
        MixR& m = r.mixes[size_t(id)];
        const InfoMix* src = id < nm ? mix_por_id(c, id) : nullptr;
        m.en_uso = src && src->en_uso && src->buffers > 0 &&
                   offset + std::min(src->buffers, kMixBuffersMax) <= r.n_buffers;
        m.n_efectos = 0;
        if (!m.en_uso) continue;
        m.buffers = std::min(src->buffers, kMixBuffersMax);
        m.offset = offset;
        offset += m.buffers;
        m.volumen = src->volumen;
        m.destino = id == kMixFinal ? kSinDestino : src->destino;
        m.splitter = id == kMixFinal ? kSinSplitter : src->destino_splitter;
    }
    for (int id = 1; id < nm; id++) {
        MixR& m = r.mixes[size_t(id)];
        if (!m.en_uso || !r.mix_valido(m.destino)) continue;
        const InfoMix& src = c.submixes[id - 1];
        const int db = r.mixes[size_t(m.destino)].buffers;
        for (int i = 0; i < m.buffers; i++)
            std::memcpy(&m.mezcla[i * kMixBuffersMax], src.mezcla[i], sizeof(float) * size_t(db));
    }

    // Splitters: cada uno con sus destination data en orden (los de un destino, canal tras canal).
    r.destinos.clear();
    for (int i = 0; i < int(r.splitters.size()); i++) {
        SplitterR& sr = r.splitters[size_t(i)];
        const InfoSplitter* s = i < c.n_splitters ? &c.splitters[i] : nullptr;
        sr.en_uso = s && s->en_uso && s->canales > 0;
        sr.n = 0;
        if (!sr.en_uso) continue;
        sr.canales = s->canales;
        sr.primero = int(r.destinos.size());
        for (int k = 0, d = s->primero; k < s->canales * s->destinos && d >= 0 && d < c.n_destinos;
             k++, d = c.destinos[d].siguiente) {
            if (r.destinos.size() == r.destinos.capacity()) break;
            DestinoR dr;
            dr.mix = c.destinos[d].mix;
            std::memcpy(dr.volumen, c.destinos[d].volumen, sizeof dr.volumen);
            r.destinos.push_back(dr);
            sr.n++;
        }
    }

    // Efectos, agrupados por mix y en su orden de proceso.
    r.efectos.clear();
    for (int i = 0; i < c.n_efectos; i++) {
        InfoEfecto& e = c.efectos[i];
        if (e.tipo == kEfectoLibre || r.efectos.size() == r.efectos.capacity()) continue;
        e.uso = e.activo ? kUsoEnUso : kUsoQuitado;  // EffectInfoBase::StoreStatus
        EfectoR er{};
        er.origen = &e;
        er.tipo = e.tipo;
        er.activo = e.activo;
        er.mix = e.mix;
        er.canales = std::clamp(e.canales, 0, kMixBuffersMax);
        std::memcpy(er.entrada, e.entrada, sizeof er.entrada);
        std::memcpy(er.salida, e.salida, sizeof er.salida);
        std::memcpy(er.volumen, e.volumen, sizeof er.volumen);
        er.seco = e.dry_gain;
        if (e.tipo == kEfectoAux) {
            const size_t bytes = nnsdk::audio::kAuxCabecera + size_t(e.cuenta_max) * sizeof(int32_t);
            const bool ok = e.cuenta_max > 0 && mapeado(c, e.envio, bytes) && mapeado(c, e.retorno, bytes);
            er.envio = ok ? e.envio : nullptr;
            er.retorno = ok ? e.retorno : nullptr;
            er.cuenta_max = e.cuenta_max;
        } else if (e.tipo == kEfectoI3dl2) {
            er.canales = std::clamp(e.canales, 0, kI3dl2CanalesMax);
        }
        r.efectos.push_back(er);
    }
    for (size_t i = 1; i < r.efectos.size(); i++)  // inserción: son pocos
        for (size_t j = i; j > 0; j--) {
            const EfectoR &a = r.efectos[j - 1], &b = r.efectos[j];
            if (a.mix < b.mix || (a.mix == b.mix && a.origen->orden <= b.origen->orden)) break;
            std::swap(r.efectos[j - 1], r.efectos[j]);
        }
    for (size_t i = 0; i < r.efectos.size(); i++) {
        if (!r.mix_valido(r.efectos[i].mix)) continue;
        MixR& m = r.mixes[size_t(r.efectos[i].mix)];
        if (m.n_efectos++ == 0) m.primer_efecto = int(i);
    }

    r.ordenar();

    for (int i = 0; i < int(r.sumideros.size()); i++) {
        SumideroR& sr = r.sumideros[size_t(i)];
        const InfoSumidero* s = i < c.n_sumideros ? &c.sumideros[i] : nullptr;
        sr.en_uso = s && s->en_uso;
        if (!sr.en_uso) continue;
        sr.entradas = s->entradas;
        std::memcpy(sr.entrada, s->entrada, sizeof sr.entrada);
        std::memcpy(sr.coef, s->downmix ? s->coef : kDownmixDefecto, sizeof sr.coef);
    }
}

// Con g_m: a qué mix buffers va cada canal de la voz y con qué volumen (el de la voz por su mix volume, o por el de
// su splitter hacia cada destino). Lo que había y ya no está baja a cero en el frame siguiente.
void salidas_voz(Renderer& r, const InfoVoz& iv, VozRenderer& vr, bool nueva) {
    SalidaVoz nuevas[kSalidasVoz];
    int n = 0;
    const float vol = iv.volumen.load(std::memory_order_relaxed);
    auto anadir = [&](int canal, int buffer, float g) {
        if (g == 0) return;
        for (int k = 0; k < n; k++)
            if (nuevas[k].canal == canal && nuevas[k].buffer == buffer) {
                nuevas[k].ahora += g;
                return;
            }
        if (n == kSalidasVoz) {
            r.salidas_perdidas++;
            return;
        }
        nuevas[n++] = {uint8_t(canal), uint16_t(buffer), 0.0f, g};
    };
    if (iv.destino != kSinDestino) {
        if (r.mix_valido(iv.destino)) {
            const MixR& m = r.mixes[size_t(iv.destino)];
            for (int canal = 0; canal < iv.canales; canal++)
                for (int d = 0; d < m.buffers && d < kMixBuffersVoz; d++)
                    anadir(canal, m.offset + d, iv.mezcla[canal][d] * vol);
        }
    } else if (iv.destino_splitter >= 0 && iv.destino_splitter < int(r.splitters.size()) &&
               r.splitters[size_t(iv.destino_splitter)].en_uso) {
        const SplitterR& s = r.splitters[size_t(iv.destino_splitter)];
        for (int k = 0; k < s.n; k++) {
            const DestinoR& dd = r.destinos[size_t(s.primero + k)];
            const int canal = k % s.canales;
            if (canal >= iv.canales || !r.mix_valido(dd.mix)) continue;
            const MixR& m = r.mixes[size_t(dd.mix)];
            for (int j = 0; j < m.buffers; j++) anadir(canal, m.offset + j, dd.volumen[j] * vol);
        }
    }
    if (nueva) {  // sin rampa
        for (int k = 0; k < n; k++) nuevas[k].antes = nuevas[k].ahora;
    } else {
        bool sigue[kSalidasVoz] = {};
        for (int k = 0; k < n; k++)
            for (int o = 0; o < vr.n_salidas; o++)
                if (vr.salidas[o].canal == nuevas[k].canal && vr.salidas[o].buffer == nuevas[k].buffer) {
                    nuevas[k].antes = vr.salidas[o].antes;
                    sigue[o] = true;
                    break;
                }
        for (int o = 0; o < vr.n_salidas && n < kSalidasVoz; o++)
            if (!sigue[o] && vr.salidas[o].antes != 0) {
                nuevas[n] = vr.salidas[o];
                nuevas[n++].ahora = 0.0f;
            }
    }
    std::copy(nuevas, nuevas + n, vr.salidas);
    vr.n_salidas = n;
}

// Con g_m: la voz deja de sonar ya (se suelta, cambia de dueño o la paran).
void cortar_voz(Renderer& r, VozRenderer& vr) {
    if (r.grafo) {
        if (vr.mezcla.estado() == VozMezcla::kSonando) r.depop_voz(vr);
        vr.mezcla.cortar(nullptr);
    } else {
        vr.mezcla.cortar(r.depop);
    }
}

// Con g_m. El orden es el del servidor (AudioRenderSystem::Update: UpdateMemoryPools en sdk+0x59af0, UpdateVoices en
// sdk+0x59b1c), así que un pool cuya voz se para en esta misma actualización se suelta en la siguiente, como en la
// consola.
void actualizar(Renderer& r, Configuracion& c) {
    c.renderer = r.id;
    r.actualizaciones++;
    for (int i = 0; i < c.n_pools; i++) {
        InfoPool& p = c.pools[i];
        if (!p.en_uso) continue;
        if (p.estado == kPoolPideEnganchar) {
            p.estado = kPoolEnganchado;
        } else if (p.estado == kPoolPideSoltar) {
            // PoolMapper::Update no lo desmapea mientras lo esté leyendo una voz (MemoryPoolInfo::IsUsed, que marcan
            // los comandos de las voces que suenan): se queda pidiéndolo. Las voces paradas o en pausa no lo retienen,
            // pero aquí dejan de apuntar a esa memoria, que el juego puede liberar en cuanto lo vea suelto. Un Aux con
            // sus buffers dentro también lo retiene (los mapeó al añadirse) hasta que el juego lo quita.
            const bool usado = std::any_of(r.voces.begin(), r.voces.end(), [&](const VozRenderer& v) {
                return v.activa && v.mezcla.estado() == VozMezcla::kSonando && v.mezcla.usa(p.direccion, p.bytes);
            }) || std::any_of(r.efectos.begin(), r.efectos.end(), [&](const EfectoR& e) {
                return e.tipo == kEfectoAux && (dentro(e.envio, 1, p) || dentro(e.retorno, 1, p));
            });
            if (usado) continue;
            for (VozRenderer& v : r.voces)
                if (v.activa && v.mezcla.usa(p.direccion, p.bytes)) v.mezcla.vaciar();
            p.estado = kPoolSuelto;
        }
    }
    if (r.grafo) actualizar_grafo(r, c);
    const int n = std::min<int>(c.n_voces, static_cast<int>(r.voces.size()));
    for (int i = 0; i < n; i++) {
        InfoVoz& iv = c.voces[i];
        VozRenderer& vr = r.voces[i];
        if (!iv.en_uso) {
            if (vr.activa) {
                cortar_voz(r, vr);
                vr.mezcla.reiniciar();
                vr.n_salidas = 0;
                vr.activa = false;
            }
            continue;
        }
        const bool nueva = !vr.activa || vr.generacion != iv.generacion;
        if (nueva) {
            if (vr.activa) cortar_voz(r, vr);
            vr.mezcla.reiniciar();
            vr.mezcla.fijar_formato(iv.formato, iv.coef);
            vr.n_salidas = 0;
            vr.generacion = iv.generacion;
            vr.activa = true;
            // Recién adquirida, las dos cuentas valen 0. Si el config viene de otro renderer (uno que se cerró), la
            // voz sigue aquí con lo que aquel no llegó a tocar.
            vr.base = iv.consumidos;
            iv.enviados = iv.consumidos;
        }
        // Con grafo la voz va a la frecuencia del renderer (y el device sink a la del dispositivo).
        const float tono = iv.tono.load(std::memory_order_relaxed);
        vr.mezcla.configurar(iv.canales, double(iv.hz) * double(tono) / (r.grafo ? r.hz : kSalidaHz));
        // Los WaveBuffer nuevos, antes que el estado: los que lleguen junto con un Stop vuelven también al juego.
        for (; iv.enviados != iv.adjuntados; iv.enviados++) {
            const InfoOnda& o = iv.ondas[iv.enviados % kVozOndasMax];
            OndaVoz onda;
            // Lo que no cabe en su buffer no se lee (server::VoiceInfo::UpdateWaveBuffer rechaza el buffer entero).
            const int64_t caben = nnsdk::audio::muestras_en(iv.formato, o.bytes, iv.canales);
            onda.datos = o.datos;
            onda.inicio = std::max(o.inicio, 0);
            onda.fin = static_cast<int32_t>(std::min<int64_t>(o.fin, caben));
            onda.bucle = o.bucle;
            onda.hay_contexto = o.hay_contexto;
            onda.contexto = o.contexto;
            vr.mezcla.encolar(onda);
            r.ondas++;
        }
        if (r.grafo) {
            salidas_voz(r, iv, vr, nueva);
            for (int b = 0; b < 2; b++)
                vr.biquad[b].fijar(iv.biquad[b].enable, iv.biquad[b].num, iv.biquad[b].den, nueva);
        } else {
            float g[kVozCanalesMax][2];
            ganancias(c, iv, g);
            vr.mezcla.fijar_ganancias(g, !nueva);
        }
        VozMezcla::Estado estado;
        switch (iv.estado.load(std::memory_order_relaxed)) {
        case VoiceType::PlayState_Play: estado = VozMezcla::kSonando; break;
        case VoiceType::PlayState_Pause: estado = VozMezcla::kPausada; break;
        default: estado = VozMezcla::kParada; break;
        }
        if (r.grafo && estado != VozMezcla::kSonando && vr.mezcla.estado() == VozMezcla::kSonando) r.depop_voz(vr);
        vr.mezcla.fijar_estado(estado, r.grafo ? nullptr : r.depop);
        iv.consumidos = vr.base + vr.mezcla.consumidos();
        iv.tocados = static_cast<int64_t>(vr.mezcla.tocados());
    }
}

// Con g_m: lo que el mezclador tuviera de esta voz deja de sonar y de mirar la memoria del juego ya, sin esperar al
// próximo RequestUpdate (el juego puede liberar esa memoria en cuanto vuelve de ReleaseVoiceSlot).
void quitar_voz(Configuracion& c, const InfoVoz& iv) {
    Renderer* r = buscar(c.renderer);
    if (!r || iv.indice < 0 || iv.indice >= static_cast<int>(r->voces.size())) return;
    VozRenderer& vr = r->voces[iv.indice];
    if (!vr.activa || vr.generacion != iv.generacion) return;
    cortar_voz(*r, vr);
    vr.mezcla.reiniciar();
    vr.n_salidas = 0;
    vr.activa = false;
}

// Con g_m: lo mismo con un efecto (un Aux escribe en los buffers del juego, que el juego libera tras RemoveAux).
void quitar_efecto(Configuracion& c, const InfoEfecto* e) {
    Renderer* r = buscar(c.renderer);
    if (!r) return;
    for (EfectoR& er : r->efectos)
        if (er.origen == e) er.tipo = kEfectoLibre, er.envio = er.retorno = nullptr;
}

InfoVoz* voz_de(const VoiceType* v) { return v && v->info && v->info->en_uso ? v->info : nullptr; }
InfoPool* pool_de(const MemoryPoolType* p) { return p && p->info && p->info->en_uso ? p->info : nullptr; }
InfoMix* mix_de(const SubMixType* m) { return m && m->info && m->info->en_uso ? m->info : nullptr; }
InfoMix* mix_de(const FinalMixType* m) { return m && m->info && m->info->en_uso ? m->info : nullptr; }
InfoSplitter* splitter_de(const SplitterType* s) { return s && s->info && s->info->en_uso ? s->info : nullptr; }
InfoEfecto* efecto_de(InfoEfecto* e, uint8_t tipo) { return e && e->tipo == tipo ? e : nullptr; }

// El registro de las voces: las primeras de cada clase (MH Stories 2 adquiere voces sin parar).
std::atomic<int> g_voces_registradas{0}, g_voces_rechazadas{0};
constexpr int kVocesRegistro = 6;

}  // namespace

// --- Parámetro y tamaños ----------------------------------------------------------------------------------------------

// Los valores por defecto del SDK (sdk+0x3af24..0x3af48): 48 kHz, 240 muestras por frame, un mix buffer, una voz y
// un sink; lo demás a cero y la revisión en _magic.
void InitializeAudioRendererParameter(AudioRendererParameter* p) {
    std::memset(p, 0, sizeof *p);
    p->sampleRate = 48000;
    p->sampleCount = 240;
    p->mixBufferCount = 1;
    p->voiceCount = 1;
    p->sinkCount = 1;
    p->_magic = kRevision;
}

// Las mismas comprobaciones que el SDK (sdk+0x3adc0..0x3aebc). La que importa aquí: la frecuencia del renderer solo
// puede ser 32000 o 48000 con su sampleCount de 5 ms; el reproductor pasa la de la pista de audio del vídeo, y con
// cualquier otra (44100) se queda sin audio en la consola igual que aquí.
bool IsValidAudioRendererParameter(const AudioRendererParameter& p) {
    if (NVN_FLAG("sin_audio_renderer")) return false;
    if (p.renderingDevice != p.executionMode || (p.renderingDevice != 0 && p.renderingDevice != 1)) return false;
    if (p._magic != kRevision) return false;
    if (p.sampleRate != 48000 && p.sampleRate != 32000) return false;
    if (p.sampleCount != p.sampleRate / 200) return false;
    return p.mixBufferCount >= 1 && p.mixBufferCount <= 256 && p.subMixCount >= 0 && p.subMixCount <= 256 &&
           p.voiceCount >= 1 && p.voiceCount <= 1024 && p.sinkCount >= 1 && p.sinkCount <= 256 && p.effectCount >= 0 &&
           p.effectCount <= 256;
}

// En la consola es la memoria de transferencia del servicio de audio (comandos del DSP, estado de las voces…). Aquí
// el mezclador vive en nuestro heap y no la toca: una página, para que el juego siga su camino normal (la reserva con
// memalign(4096) y se la pasa a OpenAudioRenderer, main+0x399d04 y main+0x399f48).
size_t GetAudioRendererWorkBufferSize(const AudioRendererParameter&) { return 0x1000; }

// Lo que ocupa el estado del config (el de InitializeAudioRendererConfig), en páginas como el del SDK (sdk+0x3b074).
size_t GetAudioRendererConfigWorkBufferSize(const AudioRendererParameter& p) {
    if (!parametro_cabe(p)) return 0x1000;
    return alinear(bytes_config(p) + 16, 0x1000);
}

// --- Renderer -----------------------------------------------------------------------------------------------------------

Result OpenAudioRenderer(AudioRendererHandle* out, os::SystemEvent* event, const AudioRendererParameter& p, void*,
                         size_t) {
    *out = {};
    if (!IsValidAudioRendererParameter(p) || !parametro_cabe(p)) {
        // El servicio de la consola daría su propio error; el reproductor ni mira este resultado (main+0x399f5c) y ya
        // ha comprobado el parámetro antes.
        printf("[audio] OpenAudioRenderer con un parámetro no válido (%d Hz, %d muestras, %d voces): no se abre\n",
               p.sampleRate, p.sampleCount, p.voiceCount);
        return kSinRecursos;
    }
    // El stream de AAudio ya suele estar en marcha (lo abre el primer uso de nn::audio, al arrancar FMOD); si no, las
    // voces avanzan con el reloj de reserva de audio.cpp hasta que lo esté.
    nnsdk::audio::preparar_salida();
    nnsdk::audio::fijar_fuente_extra(&kFuente);
    auto* e = reinterpret_cast<os::SystemEventType*>(event);
    if (e) nnsdk::create_system_event(e, /*auto_clear=*/true, /*signaled=*/false);
    auto r = std::make_unique<Renderer>();
    r->hz = p.sampleRate;
    r->evento = e;
    r->voces.resize(static_cast<size_t>(p.voiceCount));
    if (p.subMixCount > 0 || p.splitterCount > 0 || p.effectCount > 0) r->preparar_grafo(p);
    const bool grafo = r->grafo;
    uint64_t id = 0;
    {
        std::lock_guard lock(g_m);
        for (int i = 0; i < kRenderersMax && !id; i++) {
            const uint64_t candidato = (++g_serie << 8) | static_cast<uint64_t>(i);
            if (g_renderers[candidato % kRenderersMax]) continue;
            id = r->id = candidato;
            g_renderers[candidato % kRenderersMax] = std::move(r);
        }
    }
    if (!id) {
        printf("[audio] OpenAudioRenderer: ya hay %d abiertos, que es el máximo\n", kRenderersMax);
        return kSinRecursos;
    }
    *out = {id, kMarcaHandle};
    printf("[audio] AudioRenderer %llu abierto: %d Hz, %d muestras por frame, %d voces, %d mix buffers, %d sinks; evento "
           "%p cada 5 ms mientras esté en marcha\n",
           static_cast<unsigned long long>(id >> 8), p.sampleRate, p.sampleCount, p.voiceCount, p.mixBufferCount,
           p.sinkCount, static_cast<void*>(e));
    if (grafo)
        printf("[audio] AudioRenderer %llu con grafo: %d submixes, %d splitters con %d destinos, %d efectos\n",
               static_cast<unsigned long long>(id >> 8), p.subMixCount, p.splitterCount, p.splitterSendChannelCount,
               p.effectCount);
    return ResultSuccess;
}

// AudioRenderSystem::Start (sdk+0x59a0c): activo, y desde el siguiente frame se señala el evento.
Result StartAudioRenderer(AudioRendererHandle handle) {
    bool hecho = false;
    {
        std::lock_guard lock(g_m);
        if (Renderer* r = buscar(handle); r && !r->en_marcha) {
            r->en_marcha = true;
            r->depop[0] = r->depop[1] = 0;
            contar_en_marcha(+1);
            hecho = true;
        }
    }
    if (hecho) printf("[audio] AudioRenderer %llu en marcha\n", static_cast<unsigned long long>(handle.id >> 8));
    return ResultSuccess;
}

// AudioRenderSystem::Stop (sdk+0x599ac): deja de renderizar y de señalar el evento; las voces conservan su estado.
void StopAudioRenderer(AudioRendererHandle handle) {
    bool hecho = false;
    {
        std::lock_guard lock(g_m);
        if (Renderer* r = buscar(handle); r && r->en_marcha) {
            r->en_marcha = false;
            contar_en_marcha(-1);
            hecho = true;
        }
    }
    if (hecho) printf("[audio] AudioRenderer %llu parado\n", static_cast<unsigned long long>(handle.id >> 8));
}

void CloseAudioRenderer(AudioRendererHandle handle) {
    std::unique_ptr<Renderer> r;
    {
        std::lock_guard lock(g_m);
        if (!buscar(handle)) return;
        r = std::move(g_renderers[handle.id % kRenderersMax]);
        if (r->en_marcha) contar_en_marcha(-1);
    }
    printf("[audio] AudioRenderer %llu cerrado\n", static_cast<unsigned long long>(handle.id >> 8));
}

// AudioRendererState: Started 0, Stopped 1 (el reproductor lo para si no es 1, main+0x397cd4).
int GetAudioRendererState(AudioRendererHandle handle) {
    std::lock_guard lock(g_m);
    const Renderer* r = buscar(handle);
    return r && r->en_marcha ? 0 : 1;
}

Result RequestUpdateAudioRenderer(AudioRendererHandle handle, const AudioRendererConfig* config) {
    Configuracion* c = config_de(config);
    if (!c) return ResultSuccess;
    os::SystemEventType* evento = nullptr;
    {
        std::lock_guard lock(g_m);
        if (Renderer* r = buscar(handle)) {
            actualizar(*r, *c);
            evento = r->evento;
        }
    }
    // El servidor limpia el evento al acabar cada actualización (AudioRenderSystem::Update, sdk+0x59c24): quien espera
    // después de actualizar espera al frame de audio siguiente, no a uno que ya pasó.
    if (evento) nnsdk::clear_system_event_if_alive(evento);
    return ResultSuccess;
}

// --- Config ---------------------------------------------------------------------------------------------------------------

void InitializeAudioRendererConfig(AudioRendererConfig* config, const AudioRendererParameter& p, void* buffer,
                                   size_t size) {
    std::memset(config, 0, sizeof *config);
    const auto base = alinear(reinterpret_cast<uintptr_t>(buffer), 16);
    const size_t hueco = base - reinterpret_cast<uintptr_t>(buffer);
    if (!buffer || !parametro_cabe(p) || size < hueco + bytes_config(p)) {
        printf("[audio] InitializeAudioRendererConfig: work buffer %p de %zu bytes no vale para %d voces (hacen falta %zu): "
               "el config se queda vacío\n",
               buffer, size, p.voiceCount, GetAudioRendererConfigWorkBufferSize(p));
        return;
    }
    auto* cursor = reinterpret_cast<uint8_t*>(base);
    auto* c = new (cursor) Configuracion{};
    cursor += alinear(sizeof(Configuracion), 16);
    c->voces = reinterpret_cast<InfoVoz*>(cursor);
    for (int i = 0; i < p.voiceCount; i++) new (&c->voces[i]) InfoVoz{};
    cursor += alinear(sizeof(InfoVoz) * size_t(p.voiceCount), 16);
    c->pools = reinterpret_cast<InfoPool*>(cursor);
    for (int i = 0; i < pools_de(p); i++) new (&c->pools[i]) InfoPool{};
    cursor += alinear(sizeof(InfoPool) * size_t(pools_de(p)), 16);
    c->sumideros = reinterpret_cast<InfoSumidero*>(cursor);
    for (int i = 0; i < p.sinkCount; i++) new (&c->sumideros[i]) InfoSumidero{};
    cursor += alinear(sizeof(InfoSumidero) * size_t(p.sinkCount), 16);
    c->submixes = reinterpret_cast<InfoMix*>(cursor);
    for (int i = 0; i < p.subMixCount; i++) new (&c->submixes[i]) InfoMix{};
    cursor += alinear(sizeof(InfoMix) * size_t(p.subMixCount), 16);
    c->splitters = reinterpret_cast<InfoSplitter*>(cursor);
    for (int i = 0; i < p.splitterCount; i++) new (&c->splitters[i]) InfoSplitter{};
    cursor += alinear(sizeof(InfoSplitter) * size_t(p.splitterCount), 16);
    c->destinos = reinterpret_cast<InfoDestino*>(cursor);
    for (int i = 0; i < p.splitterSendChannelCount; i++) new (&c->destinos[i]) InfoDestino{};
    cursor += alinear(sizeof(InfoDestino) * size_t(p.splitterSendChannelCount), 16);
    c->efectos = reinterpret_cast<InfoEfecto*>(cursor);
    for (int i = 0; i < p.effectCount; i++) new (&c->efectos[i]) InfoEfecto{};
    c->hz = p.sampleRate;
    c->n_voces = p.voiceCount;
    c->n_pools = pools_de(p);
    c->n_sumideros = p.sinkCount;
    c->mix_buffers = p.mixBufferCount;
    c->muestras = p.sampleCount;
    c->n_submixes = p.subMixCount;
    c->n_splitters = p.splitterCount;
    c->n_destinos = p.splitterSendChannelCount;
    c->destinos_libres = p.splitterSendChannelCount;
    c->n_efectos = p.effectCount;
    c->marca = kMarcaConfig;
    config->c = c;
    config->marca = kMarcaConfig;
}

// --- Mixes -----------------------------------------------------------------------------------------------------------

// MixManager::Acquire (sdk+0x4331c; en MH Stories 2 sdk+0x14a6a0): uno solo, y los buffers de todos los mixes juntos no
// pasan de mixBufferCount. Volumen 1 (sdk+0x4268c).
bool AcquireFinalMix(AudioRendererConfig* config, FinalMixType* out, int buffer_count) {
    out->info = nullptr;
    Configuracion* c = config_de(config);
    if (!c) return false;
    std::lock_guard lock(g_m);
    if (c->mix_final.en_uso || buffer_count < 1 || c->buffers_usados + buffer_count > c->mix_buffers) return false;
    iniciar_mix(c->mix_final, kMixFinal, c->hz, buffer_count);
    c->buffers_usados += buffer_count;
    out->info = &c->mix_final;
    return true;
}

void ReleaseFinalMix(AudioRendererConfig* config, FinalMixType* mix) {
    Configuracion* c = config_de(config);
    if (!c || mix->info != &c->mix_final) return;
    std::lock_guard lock(g_m);
    if (c->mix_final.en_uso) c->buffers_usados -= c->mix_final.buffers;
    c->mix_final = {};
    mix->info = nullptr;
}

// AcquireSubMix (sdk+0x14d250): MixManager::Acquire busca uno libre desde el 1 con sitio para sus buffers; frecuencia y
// buffers a +4/+8, volumen 1 y la matriz a cero. Más de 24 buffers no caben en la matriz de un MixInfo.
bool AcquireSubMix(AudioRendererConfig* config, SubMixType* out, int sample_rate, int buffer_count) {
    out->info = nullptr;
    Configuracion* c = config_de(config);
    if (!c || buffer_count < 1 || buffer_count > kMixBuffersMax) return false;
    std::lock_guard lock(g_m);
    if (c->buffers_usados + buffer_count > c->mix_buffers) return false;
    for (int i = 0; i < c->n_submixes; i++) {
        if (c->submixes[i].en_uso) continue;
        iniciar_mix(c->submixes[i], i + 1, sample_rate, buffer_count);
        c->buffers_usados += buffer_count;
        out->info = &c->submixes[i];
        return true;
    }
    return false;
}

// ReleaseSubMix (sdk+0x14d2e0) y MixManager::Release (sdk+0x14a780): libre, y el SubMixType del juego a null.
void ReleaseSubMix(AudioRendererConfig* config, SubMixType* mix) {
    Configuracion* c = config_de(config);
    InfoMix* m = mix_de(mix);
    mix->info = nullptr;
    if (!c || !m || m < c->submixes || m >= c->submixes + c->n_submixes) return;
    std::lock_guard lock(g_m);
    c->buffers_usados -= m->buffers;
    m->en_uso = false;
}

// SetSubMixDestination (sdk+0x14d330/+0x14d390): el id del mix a MixInfo+0x924 (el splitter que hubiera se queda, pero
// el mix va primero); con un splitter (sdk+0x14d3f0), sin mix y el id del splitter a +0x928.
void SetSubMixDestination(AudioRendererConfig*, SubMixType* mix, FinalMixType* destination) {
    InfoMix* m = mix_de(mix);
    InfoMix* d = mix_de(destination);
    if (m && d) m->destino = d->id;
}
void SetSubMixDestination(AudioRendererConfig*, SubMixType* mix, SubMixType* destination) {
    InfoMix* m = mix_de(mix);
    InfoMix* d = mix_de(destination);
    if (m && d) m->destino = d->id;
}
void SetSubMixDestination(AudioRendererConfig* config, SubMixType* mix, SplitterType* destination) {
    InfoMix* m = mix_de(mix);
    InfoSplitter* s = splitter_de(destination);
    Configuracion* c = config_de(config);
    if (!m || !s || !c) return;
    m->destino = kSinDestino;
    m->destino_splitter = static_cast<int32_t>(s - c->splitters);
}

// SetSubMixMixVolume (sdk+0x14d4e0/+0x14d570): mixVolume[origen][destino] del submix; el destino no se mira.
void SetSubMixMixVolume(SubMixType* mix, FinalMixType*, float volume, int source, int destination) {
    InfoMix* m = mix_de(mix);
    if (!m || source < 0 || source >= kMixBuffersMax || destination < 0 || destination >= kMixBuffersMax) return;
    m->mezcla[source][destination] = volume;
}
void SetSubMixMixVolume(SubMixType* mix, SubMixType*, float volume, int source, int destination) {
    InfoMix* m = mix_de(mix);
    if (!m || source < 0 || source >= kMixBuffersMax || destination < 0 || destination >= kMixBuffersMax) return;
    m->mezcla[source][destination] = volume;
}

// --- Splitters -------------------------------------------------------------------------------------------------------

namespace {
// El SplitterDestinationData del destino `d` y el canal `canal` (sdk+0x14d0d0: d * canales + canal % canales).
InfoDestino* destino_de(const InfoSplitter& s, int d, int canal) {
    if (d < 0 || d >= s.destinos || s.canales < 1 || canal < 0 || !s.pool) return nullptr;
    int k = d * s.canales + canal % s.canales;
    int i = s.primero;
    while (k-- > 0 && i >= 0 && i < s.n_pool) i = s.pool[i].siguiente;
    return i >= 0 && i < s.n_pool ? &s.pool[i] : nullptr;
}
}  // namespace

// AcquireSplitter (sdk+0x14c060) y SplitterInfoManager::AcquireSplitterInfo (sdk+0x14c9d0): no más destinos que mixes
// (subMixCount + 1) y canales x destinos SplitterDestinationData libres; cada uno sin mix y con los volúmenes a cero.
bool AcquireSplitter(AudioRendererConfig* config, SplitterType* out, int sample_rate, int channel_count,
                     int destination_count) {
    out->info = nullptr;
    Configuracion* c = config_de(config);
    if (!c || channel_count < 1 || destination_count < 0 || destination_count > c->n_submixes + 1) return false;
    const int hacen_falta = channel_count * destination_count;
    std::lock_guard lock(g_m);
    if (hacen_falta > c->destinos_libres) return false;
    InfoSplitter* s = nullptr;
    for (int i = 0; i < c->n_splitters && !s; i++)
        if (!c->splitters[i].en_uso) s = &c->splitters[i];
    if (!s) return false;
    *s = {true, sample_rate, channel_count, destination_count, -1, c->destinos, c->n_destinos};
    int* enlace = &s->primero;
    for (int i = 0, puestos = 0; i < c->n_destinos && puestos < hacen_falta; i++) {
        InfoDestino& d = c->destinos[i];
        if (d.en_uso) continue;
        d = {};
        d.en_uso = true;
        d.mix = kSinDestino;
        d.siguiente = -1;
        *enlace = i;
        enlace = &d.siguiente;
        puestos++;
    }
    c->destinos_libres -= hacen_falta;
    out->info = s;
    return true;
}

// ReleaseSplitter (sdk+0x14c0c0): sus destination data vuelven a estar libres y el SplitterType del juego a null.
void ReleaseSplitter(AudioRendererConfig* config, SplitterType* splitter) {
    Configuracion* c = config_de(config);
    InfoSplitter* s = splitter_de(splitter);
    splitter->info = nullptr;
    if (!c || !s || s < c->splitters || s >= c->splitters + c->n_splitters) return;
    std::lock_guard lock(g_m);
    for (int i = s->primero; i >= 0 && i < c->n_destinos;) {
        const int siguiente = c->destinos[i].siguiente;
        c->destinos[i] = {};
        c->destinos_libres++;
        i = siguiente;
    }
    *s = {};
}

// SetSplitterDestination (sdk+0x14c140): todos los canales de ese destino van al mix.
void SetSplitterDestination(AudioRendererConfig*, SplitterType* splitter, int destination, FinalMixType* mix) {
    InfoSplitter* s = splitter_de(splitter);
    InfoMix* m = mix_de(mix);
    if (!s || !m) return;
    for (int canal = 0; canal < s->canales; canal++)
        if (InfoDestino* d = destino_de(*s, destination, canal)) d->mix = m->id;
}
void SetSplitterDestination(AudioRendererConfig*, SplitterType* splitter, int destination, SubMixType* mix) {
    InfoSplitter* s = splitter_de(splitter);
    InfoMix* m = mix_de(mix);
    if (!s || !m) return;
    for (int canal = 0; canal < s->canales; canal++)
        if (InfoDestino* d = destino_de(*s, destination, canal)) d->mix = m->id;
}

// SetSplitterMixVolume (sdk+0x14c340/+0x14c400): GetDestinationData(destino, canal de origen)->SetMixVolume(volumen,
// buffer del mix de destino); el mix no se mira. MH Stories 2 pone así los 6 volúmenes 5.1 de cada canal de la voz
// hacia el final mix y los de su envío al submix (main+0x13d4164, main+0x13d4284).
void SetSplitterMixVolume(SplitterType* splitter, int destination, FinalMixType*, float volume, int source,
                          int destination_buffer) {
    InfoSplitter* s = splitter_de(splitter);
    if (!s || destination_buffer < 0 || destination_buffer >= kMixBuffersMax) return;
    if (InfoDestino* d = destino_de(*s, destination, source)) d->volumen[destination_buffer] = volume;
}
void SetSplitterMixVolume(SplitterType* splitter, int destination, SubMixType*, float volume, int source,
                          int destination_buffer) {
    InfoSplitter* s = splitter_de(splitter);
    if (!s || destination_buffer < 0 || destination_buffer >= kMixBuffersMax) return;
    if (InfoDestino* d = destino_de(*s, destination, source)) d->volumen[destination_buffer] = volume;
}

// --- Device sink -----------------------------------------------------------------------------------------------------

// El sink queda unido al final mix sin más (el SDK ni mira ese argumento, sdk+0x44484). `input` son los buffers del
// mix, uno por canal del dispositivo; el reproductor pasa 0, 1… (main+0x399f34) y el nombre "MainAudioOut"; MH
// Stories 2, 6 entradas (main+0x13d8114).
Result AddDeviceSink(AudioRendererConfig* config, DeviceSinkType* out, FinalMixType*, const int8_t* input,
                     int input_count, const char* name) {
    out->info = nullptr;
    Configuracion* c = config_de(config);
    if (!c) return kSinRecursos;
    InfoSumidero* s = nullptr;
    {
        std::lock_guard lock(g_m);
        for (int i = 0; i < c->n_sumideros && !s; i++)
            if (!c->sumideros[i].en_uso) s = &c->sumideros[i];
        if (!s) return kSinRecursos;
        *s = {};
        s->en_uso = true;
        s->entradas = std::clamp(input_count, 0, kSumideroEntradas);
        for (int i = 0; i < s->entradas; i++) s->entrada[i] = input[i];
        std::memcpy(s->coef, kDownmixDefecto, sizeof s->coef);
    }
    out->info = s;
    printf("[audio] device sink \"%s\" con %d entradas%s\n", name ? name : "", input_count,
           input_count == kSumideroEntradas ? " (5.1: se baja a estéreo)" : "");
    return ResultSuccess;
}

// SinkManager::Free (sdk+0x44ac4) lo deja libre y no toca el DeviceSinkType del juego.
void RemoveDeviceSink(AudioRendererConfig* config, DeviceSinkType* sink, FinalMixType*) {
    Configuracion* c = config_de(config);
    if (!c || !sink->info) return;
    std::lock_guard lock(g_m);
    if (sink->info >= c->sumideros && sink->info < c->sumideros + c->n_sumideros) sink->info->en_uso = false;
}

// SetDownMixParameter (sdk+0x14b8f0): los 4 coeficientes a DeviceSinkInfo+0x11c; SetDownMixParameterEnabled
// (sdk+0x14b9b0) el byte de +0x11b. Encendido, la bajada de 5.1 a estéreo usa los del juego en vez de los de serie.
void SetDownMixParameter(DeviceSinkType* sink, const DeviceSinkType::DownMixParameter* parameter) {
    if (!sink || !sink->info || !parameter) return;
    std::memcpy(sink->info->coef, parameter->coeff, sizeof sink->info->coef);
}
void SetDownMixParameterEnabled(DeviceSinkType* sink, bool enabled) {
    if (sink && sink->info) sink->info->downmix = enabled;
}

// SetAudioDeviceOutputVolume (sdk+0x15afe0) se lo manda al servicio para el dispositivo nombrado. El que suena aquí
// es el que audio.cpp da como activo ("AudioStereoJackOutput", GetActiveAudioDeviceName): su volumen multiplica la
// salida de los renderers; los de los demás dispositivos se aceptan sin efecto. MH Stories 2 pone uno por cada
// dispositivo (main+0x13d7904..0x13d795c) y otro al cambiar de opciones (main+0x13d8f3c).
Result SetAudioDeviceOutputVolume(const AudioDeviceName* name, float volume) {
    if (!name || std::strncmp(name->name, "AudioStereoJackOutput", sizeof name->name) != 0) return ResultSuccess;
    const float v = std::isfinite(volume) ? std::clamp(volume, 0.0f, 1.0f) : 1.0f;
    if (g_volumen_salida.exchange(v) != v) printf("[audio] volumen del dispositivo: %.2f\n", double(v));
    return ResultSuccess;
}

// --- Voces ----------------------------------------------------------------------------------------------------------------

// detail::AcquireVoiceSlot (sdk+0x46240; MH Stories 2 sdk+0x14d640) y VoiceInfoManager::AcquireVoiceInfo
// (sdk+0x47208): hace falta una voz libre y tantos canales libres como pida, de los voiceCount que hay para todas. La
// voz nace parada (PlayState_Stop, sdk+0x462e8), con volumen y tono 1 (sdk+0x462d4), sin destino (sdk+0x462e0) y con
// toda su mezcla a 0 (sdk+0x46344). El cliente no mira el formato; el servidor solo decodifica PcmInt16, PcmFloat y
// Adpcm (DecodeFromWaveBuffers, sdk+0x174e84), y el ADPCM es mono con su AdpcmParameter de 16 coeficientes en
// `parameter` (VoiceInfo+0x88/+0x90, sdk+0x14d80c; MH Stories 2 pasa 0x20 bytes, main+0x13d6c54). Aquí se copia al
// adquirir. Sin parámetro o con otro formato, sin voz.
bool AcquireVoiceSlot(AudioRendererConfig* config, VoiceType* out, int sample_rate, int channel_count,
                      SampleFormat format, int, const void* parameter, size_t parameter_size) {
    out->info = nullptr;
    Configuracion* c = config_de(config);
    if (!c) return false;
    const int f = static_cast<int>(format);
    const bool pcm = (f == kPcmInt16 || f == kFormatoPcmFloat) && channel_count >= 1 && channel_count <= kVozCanalesMax;
    const bool adpcm = f == kFormatoAdpcm && channel_count == 1 && parameter && parameter_size >= sizeof(InfoVoz::coef);
    const bool vale = sample_rate > 0 && (pcm || adpcm);
    if (!vale) {
        if (g_voces_rechazadas.fetch_add(1) < kVocesRegistro)
            printf("[audio] AcquireVoiceSlot: %d Hz, %d canales, formato %d: sin soporte (PcmInt16 o PcmFloat de 1 a 6 "
                   "canales, o Adpcm mono con su parámetro)\n",
                   sample_rate, channel_count, f);
        return false;
    }
    InfoVoz* v = nullptr;
    {
        std::lock_guard lock(g_m);
        if (c->voces_usadas >= c->n_voces || c->n_voces - c->canales_usados < channel_count) return false;
        for (int i = 0; i < c->n_voces && !v; i++)
            if (!c->voces[i].en_uso) v = &c->voces[i];
        if (!v) return false;
        const int indice = static_cast<int>(v - c->voces);
        new (v) InfoVoz{};
        v->en_uso = true;
        v->canales = static_cast<uint8_t>(channel_count);
        v->formato = static_cast<uint8_t>(f);
        v->hz = sample_rate;
        v->indice = indice;
        v->generacion = ++c->generacion;
        v->volumen = 1.0f;
        v->tono = 1.0f;
        v->estado = VoiceType::PlayState_Stop;
        v->destino = kSinDestino;
        v->destino_splitter = kSinSplitter;
        if (f == kFormatoAdpcm) std::memcpy(v->coef, parameter, sizeof v->coef);
        c->voces_usadas++;
        c->canales_usados += channel_count;
    }
    out->info = v;
    if (g_voces_registradas.fetch_add(1) < kVocesRegistro)
        printf("[audio] voz del renderer: %s, %d Hz, %d canales\n",
               f == kFormatoAdpcm ? "Adpcm" : f == kFormatoPcmFloat ? "PcmFloat" : "PcmInt16", sample_rate,
               channel_count);
    return true;
}

// sdk+0x46630: la voz vuelve a estar libre y el VoiceType del juego queda a null.
void ReleaseVoiceSlot(AudioRendererConfig* config, VoiceType* voice) {
    Configuracion* c = config_de(config);
    InfoVoz* v = voz_de(voice);
    voice->info = nullptr;
    if (!c || !v || v < c->voces || v >= c->voces + c->n_voces) return;
    std::lock_guard lock(g_m);
    quitar_voz(*c, *v);
    c->voces_usadas--;
    c->canales_usados -= v->canales;
    v->en_uso = false;
}

// IsVoiceValid (sdk+0x14d890): el VoiceType apunta a algo (ReleaseVoiceSlot lo deja a null).
bool IsVoiceValid(const VoiceType* voice) { return voice && voice->info; }

// GetVoiceChannelCount (sdk+0x14da90): VoiceInfo+0x58.
int GetVoiceChannelCount(const VoiceType* voice) {
    const InfoVoz* v = voz_de(voice);
    return v ? v->canales : 0;
}

// sdk+0x46834: un float en el VoiceInfo.
void SetVoiceVolume(VoiceType* voice, float volume) {
    if (InfoVoz* v = voz_de(voice)) v->volumen.store(volume, std::memory_order_relaxed);
}

// SetVoicePitch (sdk+0x14dba0): un float en VoiceInfo+0x5c; la voz se toca a su frecuencia por el tono.
void SetVoicePitch(VoiceType* voice, float pitch) {
    if (InfoVoz* v = voz_de(voice)) v->tono.store(pitch, std::memory_order_relaxed);
}

// sdk+0x4656c (MH Stories 2 sdk+0x14d940/+0x14d990): el id del mix de destino (el del final mix es 0) y sin splitter;
// con un splitter (sdk+0x14d9e0), sin mix y el id del splitter.
void SetVoiceDestination(AudioRendererConfig*, VoiceType* voice, FinalMixType* mix) {
    if (InfoVoz* v = voz_de(voice)) {
        v->destino = mix && mix->info ? kMixFinal : kSinDestino;
        v->destino_splitter = kSinSplitter;
    }
}
void SetVoiceDestination(AudioRendererConfig*, VoiceType* voice, SubMixType* mix) {
    if (InfoVoz* v = voz_de(voice)) {
        const InfoMix* m = mix_de(mix);
        v->destino = m ? m->id : kSinDestino;
        v->destino_splitter = kSinSplitter;
    }
}
void SetVoiceDestination(AudioRendererConfig* config, VoiceType* voice, SplitterType* splitter) {
    InfoVoz* v = voz_de(voice);
    InfoSplitter* s = splitter_de(splitter);
    Configuracion* c = config_de(config);
    if (!v || !s || !c) return;
    v->destino = kSinDestino;
    v->destino_splitter = static_cast<int32_t>(s - c->splitters);
}

// sdk+0x4689c: mixVolume[destino] del canal `origen` de la voz; el mix no se mira. El reproductor recorre los buffers
// del mix con origen = destino (main+0x39a1f0), también con una pista mono (dos buffers): ese origen 1 no existe.
void SetVoiceMixVolume(VoiceType* voice, FinalMixType*, float volume, int source, int destination) {
    InfoVoz* v = voz_de(voice);
    if (!v || source < 0 || source >= v->canales || destination < 0 || destination >= kMixBuffersVoz) return;
    v->mezcla[source][destination] = volume;
}
// La misma tabla con un submix de destino (sdk+0x14dcf0).
void SetVoiceMixVolume(VoiceType* voice, SubMixType*, float volume, int source, int destination) {
    InfoVoz* v = voz_de(voice);
    if (!v || source < 0 || source >= v->canales || destination < 0 || destination >= kMixBuffersVoz) return;
    v->mezcla[source][destination] = volume;
}

// SetVoiceBiquadFilterParameter (sdk+0x14dd70): los 12 bytes del filtro 0 o 1 de la voz.
void SetVoiceBiquadFilterParameter(VoiceType* voice, int index, const BiquadFilterParameter& parameter) {
    InfoVoz* v = voz_de(voice);
    if (!v || index < 0 || index > 1) return;
    FiltroVoz& f = v->biquad[index];
    f.enable = parameter.enable;
    std::memcpy(f.num, parameter.numerator, sizeof f.num);
    std::memcpy(f.den, parameter.denominator, sizeof f.den);
}

// sdk+0x46730: un byte en el VoiceInfo; el servidor lo aplica en la siguiente actualización.
void SetVoicePlayState(VoiceType* voice, VoiceType::PlayState state) {
    if (InfoVoz* v = voz_de(voice)) v->estado.store(static_cast<uint8_t>(state), std::memory_order_relaxed);
}

// El estado que pidió el juego (el VoiceInfo del cliente guarda el byte tal cual) y los frames que la voz llevaba
// tocados en el último RequestUpdate: CRI Atom (Final Fantasy Resonance) lleva con esa cuenta la posición de cada
// sonido y la sincronía de sus vídeos. Una voz recién adquirida empieza de 0.
VoiceType::PlayState GetVoicePlayState(const VoiceType* voice) {
    const InfoVoz* v = voz_de(voice);
    return v ? static_cast<VoiceType::PlayState>(v->estado.load(std::memory_order_relaxed)) : VoiceType::PlayState_Stop;
}
int64_t GetVoicePlayedSampleCount(const VoiceType* voice) {
    const InfoVoz* v = voz_de(voice);
    return v ? v->tocados : 0;
}

// sdk+0x46a50: como mucho 4 sin recoger; el buffer se apunta en el anillo y sale hacia el servidor en el siguiente
// RequestUpdate. loop sin MemberOptions = repetir entero y sin fin (sdk+0x46b14). El AdpcmContext de pContext (6
// bytes) se copia ya: el servidor lo lee en la muestra 0 del buffer (sdk+0x174e00), y así no depende de que el juego
// lo conserve.
bool AppendWaveBuffer(VoiceType* voice, const WaveBuffer* wave) {
    InfoVoz* v = voz_de(voice);
    if (!v || !wave || v->adjuntados - v->devueltos >= kVozOndasMax) return false;
    InfoOnda& o = v->ondas[v->adjuntados % kVozOndasMax];
    o = {wave, wave->buffer, wave->size, wave->startSampleOffset, wave->endSampleOffset, wave->loop, false, {}};
    if (v->formato == kFormatoAdpcm && wave->pContext && wave->contextSize >= sizeof(ContextoAdpcm)) {
        std::memcpy(&o.contexto, wave->pContext, sizeof o.contexto);
        o.hay_contexto = true;
    }
    v->adjuntados++;
    return true;
}

// sdk+0x46ba8: el siguiente del anillo si el servidor ya lo dio por consumido en el último RequestUpdate.
const WaveBuffer* GetReleasedWaveBuffer(VoiceType* voice) {
    InfoVoz* v = voz_de(voice);
    if (!v || v->consumidos == v->devueltos) return nullptr;
    return v->ondas[v->devueltos++ % kVozOndasMax].del_juego;
}

// --- Efectos ---------------------------------------------------------------------------------------------------------

namespace {
// EffectManager::Add (sdk+0x148500): el primero libre, del mix y con el siguiente orden de proceso de ese mix
// (MixInfo+0x14), recién añadido y encendido (AddXxx pone enabled a 1). Sin sitio, 0xa99.
Result anadir_efecto(AudioRendererConfig* config, InfoEfecto** out, uint8_t tipo, InfoMix* mix) {
    *out = nullptr;
    Configuracion* c = config_de(config);
    if (!c || !mix) return kSinRecursos;
    std::lock_guard lock(g_m);
    for (int i = 0; i < c->n_efectos; i++) {
        InfoEfecto& e = c->efectos[i];
        if (e.tipo != kEfectoLibre) continue;
        e = {};
        e.tipo = tipo;
        e.activo = true;
        e.uso = kUsoNuevo;
        e.mix = mix->id;
        e.orden = mix->efectos++;
        *out = &e;
        return ResultSuccess;
    }
    return kSinRecursos;
}

// EffectManager::Remove (sdk+0x1486a0): los de detrás en el mismo mix adelantan un puesto y el mix tiene uno menos.
// El mezclador deja de procesarlo ya (quitar_efecto).
void quitar(AudioRendererConfig* config, InfoEfecto* e, uint8_t tipo) {
    Configuracion* c = config_de(config);
    if (!c || !e || e->tipo != tipo || e < c->efectos || e >= c->efectos + c->n_efectos) return;
    std::lock_guard lock(g_m);
    quitar_efecto(*c, e);
    for (int i = 0; i < c->n_efectos; i++) {
        InfoEfecto& o = c->efectos[i];
        if (o.tipo != kEfectoLibre && &o != e && o.mix == e->mix && o.orden > e->orden) o.orden--;
    }
    if (InfoMix* m = mix_por_id(*c, e->mix)) m->efectos = std::max(m->efectos - 1, 0);
    *e = {};
}

bool quitable(const InfoEfecto* e, uint8_t tipo) {
    return e && e->tipo == tipo && (e->uso == kUsoQuitado || e->uso == kUsoNuevo) && !e->activo;
}

// AddAux (sdk+0x1457f0/+0x145960): InitializeAuxBufferInfo pone a cero los dos buffers enteros; el efecto apunta a sus
// AuxBufferInfo y a sus datos (+0x80), toma la frecuencia y los buffers del mix y el sampleCount del renderer, y deja
// en +0x80/+0x84 cuántos frames de un canal y cuántas muestras caben. Hasta SetAuxInputOutput no tiene canales.
Result anadir_aux(AudioRendererConfig* config, AuxType* aux, InfoMix* mix, void* send, void* ret, size_t size) {
    aux->info = nullptr;
    Configuracion* c = config_de(config);
    if (!c || !mix || !send || !ret || size < nnsdk::audio::kAuxCabecera) return kSinRecursos;
    InfoEfecto* e;
    if (Result r = anadir_efecto(config, &e, kEfectoAux, mix); r.value != 0) return r;
    std::memset(send, 0, size);
    std::memset(ret, 0, size);
    const size_t datos = size - nnsdk::audio::kAuxCabecera;
    e->envio = static_cast<uint8_t*>(send);
    e->retorno = static_cast<uint8_t*>(ret);
    e->hz = mix->hz;
    e->canales_max = mix->buffers;
    e->muestras = std::max(c->muestras, 1);
    e->bloques = static_cast<int32_t>(datos / (size_t(e->muestras) * sizeof(int32_t)));
    e->capacidad = static_cast<int32_t>(datos / sizeof(int32_t));
    aux->info = e;
    return ResultSuccess;
}
}  // namespace

// GetRequiredBufferSizeForAuxSendReturnBuffer (sdk+0x1457d0): sampleCount x frames x canales muestras de 4 bytes más
// los 0x80 del AuxBufferInfo, redondeado a 64. MH Stories 2 pide 16 frames de 6 canales (main+0x13d8054).
size_t GetRequiredBufferSizeForAuxSendReturnBuffer(const AudioRendererParameter* p, int frames, int channels) {
    const int64_t muestras = static_cast<int32_t>(p->sampleCount * frames * channels);
    return static_cast<size_t>((muestras * 4 + 0xbf) & ~int64_t{0x3f});
}

Result AddAux(AudioRendererConfig* config, AuxType* aux, FinalMixType* mix, void* send, void* ret, size_t size) {
    return anadir_aux(config, aux, mix_de(mix), send, ret, size);
}
Result AddAux(AudioRendererConfig* config, AuxType* aux, SubMixType* mix, void* send, void* ret, size_t size) {
    return anadir_aux(config, aux, mix_de(mix), send, ret, size);
}

// RemoveAux (sdk+0x145ad0): fuera del mix y el AuxType del juego a null.
void RemoveAux(AudioRendererConfig* config, AuxType* aux, FinalMixType*) {
    quitar(config, aux->info, kEfectoAux);
    aux->info = nullptr;
}
void RemoveAux(AudioRendererConfig* config, AuxType* aux, SubMixType*) {
    quitar(config, aux->info, kEfectoAux);
    aux->info = nullptr;
}

// IsAuxRemovable (sdk+0x145bc0): apagado y el servidor ya lo ha visto así (o aún no lo ha visto).
bool IsAuxRemovable(const AuxType* aux) { return aux && quitable(aux->info, kEfectoAux); }

// SetAuxEnabled (sdk+0x145ca0): el byte de enabled y las cuentas de la CPU de los dos anillos a cero (ResetAuxBuffer).
void SetAuxEnabled(AuxType* aux, bool enabled) {
    InfoEfecto* e = aux ? efecto_de(aux->info, kEfectoAux) : nullptr;
    if (!e) return;
    e->activo = enabled;
    nnsdk::audio::aux_reiniciar_cpu(e->envio);
    nnsdk::audio::aux_reiniciar_cpu(e->retorno);
}

// SetAuxInputOutput (sdk+0x145d80): como mucho tantos canales como buffers tiene el mix; countMax = los frames enteros
// de todos los canales que caben, en muestras ((+0x80 / canales) * canales * sampleCount).
void SetAuxInputOutput(AuxType* aux, const int8_t* input, const int8_t* output, int count) {
    InfoEfecto* e = aux ? efecto_de(aux->info, kEfectoAux) : nullptr;
    if (!e) return;
    const int n = std::clamp(std::min(e->canales_max, count), 0, kMixBuffersMax);
    for (int i = 0; i < n; i++) e->entrada[i] = input[i], e->salida[i] = output[i];
    e->canales = n;
    e->cuenta_max = n > 0 ? static_cast<uint32_t>((e->bloques / n) * n * e->muestras) : 0;
}

// GetAuxSampleCount (sdk+0x145ed0): EffectInfo+0x84, las muestras que caben en el buffer (no las que hay para leer:
// el juego lee con eso de máximo y ReadAuxSendBuffer le dice cuántas había, main+0x13d571c).
int GetAuxSampleCount(const AuxType* aux) {
    const InfoEfecto* e = aux ? aux->info : nullptr;
    return e && e->tipo == kEfectoAux ? e->capacidad : 0;
}

// ReadAuxSendBuffer (sdk+0x145e80) y WriteAuxReturnBuffer (sdk+0x145ea0): ReadAuxBuffer del envío y WriteAuxBuffer de
// la vuelta con el countMax del efecto (EffectInfo+0x58).
int ReadAuxSendBuffer(AuxType* aux, int32_t* out, int count) {
    InfoEfecto* e = aux ? efecto_de(aux->info, kEfectoAux) : nullptr;
    if (!e || !out || count <= 0) return 0;
    return static_cast<int>(nnsdk::audio::aux_leer_cpu(e->envio, e->cuenta_max, out, static_cast<uint32_t>(count)));
}
int WriteAuxReturnBuffer(AuxType* aux, const int32_t* in, int count) {
    InfoEfecto* e = aux ? efecto_de(aux->info, kEfectoAux) : nullptr;
    if (!e || !in || count <= 0) return 0;
    return static_cast<int>(
        nnsdk::audio::aux_escribir_cpu(e->retorno, e->cuenta_max, in, static_cast<uint32_t>(count)));
}

// AddBufferMixer (sdk+0x1463a0/+0x146470): sin canales y con los volúmenes a cero, encendido.
Result AddBufferMixer(AudioRendererConfig* config, BufferMixerType* mixer, FinalMixType* mix) {
    mixer->info = nullptr;
    return anadir_efecto(config, &mixer->info, kEfectoBufferMixer, mix_de(mix));
}
Result AddBufferMixer(AudioRendererConfig* config, BufferMixerType* mixer, SubMixType* mix) {
    mixer->info = nullptr;
    return anadir_efecto(config, &mixer->info, kEfectoBufferMixer, mix_de(mix));
}
void RemoveBufferMixer(AudioRendererConfig* config, BufferMixerType* mixer, FinalMixType*) {
    quitar(config, mixer->info, kEfectoBufferMixer);
    mixer->info = nullptr;
}
void RemoveBufferMixer(AudioRendererConfig* config, BufferMixerType* mixer, SubMixType*) {
    quitar(config, mixer->info, kEfectoBufferMixer);
    mixer->info = nullptr;
}
bool IsBufferMixerRemovable(const BufferMixerType* mixer) { return mixer && quitable(mixer->info, kEfectoBufferMixer); }
void SetBufferMixerEnabled(BufferMixerType* mixer, bool enabled) {
    if (InfoEfecto* e = mixer ? efecto_de(mixer->info, kEfectoBufferMixer) : nullptr) e->activo = enabled;
}
// SetBufferMixerInputOutput (sdk+0x1466f0): hasta 24 parejas entrada -> salida.
void SetBufferMixerInputOutput(BufferMixerType* mixer, const int8_t* input, const int8_t* output, int count) {
    InfoEfecto* e = mixer ? efecto_de(mixer->info, kEfectoBufferMixer) : nullptr;
    if (!e) return;
    const int n = std::clamp(count, 0, kMixBuffersMax);
    for (int i = 0; i < n; i++) e->entrada[i] = input[i], e->salida[i] = output[i];
    e->canales = n;
}
// SetBufferMixerVolume (sdk+0x146790): el volumen de la pareja `index` (EffectInfo+0x50).
void SetBufferMixerVolume(BufferMixerType* mixer, int index, float volume) {
    InfoEfecto* e = mixer ? efecto_de(mixer->info, kEfectoBufferMixer) : nullptr;
    if (e && index >= 0 && index < kMixBuffersMax) e->volumen[index] = volume;
}

// --- I3dl2Reverb -----------------------------------------------------------------------------------------------------

// GetRequiredBufferSizeForI3dl2Reverb (sdk+0x147590): las líneas de retardo para esa frecuencia, redondeadas a 64.
size_t GetRequiredBufferSizeForI3dl2Reverb(int sample_rate, int) {
    return (nnsdk::audio::i3dl2_bytes_lineas(sample_rate) + 0x3f) & ~size_t{0x3f};
}

namespace {
// AddI3dl2Reverb (sdk+0x1475b0/+0x147730): tantos canales como el máximo pedido, la frecuencia del mix, encendido y
// los parámetros por defecto del SDK (sdk+0x147678..0x1476d8).
Result anadir_i3dl2(AudioRendererConfig* config, I3dl2ReverbType* reverb, void* buffer, size_t size, InfoMix* mix,
                    int channel_count_max) {
    reverb->info = nullptr;
    InfoEfecto* e;
    if (Result r = anadir_efecto(config, &e, kEfectoI3dl2, mix); r.value != 0) return r;
    e->trabajo = buffer;
    e->trabajo_bytes = size;
    e->canales_max = channel_count_max;
    e->canales = std::clamp(channel_count_max, 0, kI3dl2CanalesMax);
    e->hz = mix->hz;
    e->estado = 0;
    e->room_hf_gain = -1000.0f;
    e->hf_reference = 5000.0f;
    e->decay_time = 1.0f;
    e->hf_decay_ratio = 0.2f;
    e->room_gain = -1045.0f;
    e->reflections_gain = -310.0f;
    e->reverb_gain = -602.0f;
    e->diffusion = 100.0f;
    e->reflections_delay = 0.0046f;
    e->reverb_delay = 0.012f;
    e->density = 61.0f;
    e->dry_gain = 0.24f;
    reverb->info = e;
    return ResultSuccess;
}

InfoEfecto* i3dl2_de(I3dl2ReverbType* reverb) { return reverb ? efecto_de(reverb->info, kEfectoI3dl2) : nullptr; }

// Los Set* de parámetros (sdk+0x147c80…): guardan el valor y, si el estado no es 0 (Initialized), lo ponen a 1
// (Updating) para que el servidor lo recalcule.
void fijar_i3dl2(I3dl2ReverbType* reverb, float InfoEfecto::*campo, float valor) {
    if (InfoEfecto* e = i3dl2_de(reverb)) {
        e->*campo = valor;
        if (e->estado != 0) e->estado = 1;
    }
}
// Los tiempos llegan en TimeSpan y se guardan en segundos pasando por milisegundos enteros (sdk+0x147d38).
float segundos(TimeSpan t) { return float(t.ns / 1'000'000) / 1000.0f; }
}  // namespace

Result AddI3dl2Reverb(AudioRendererConfig* config, I3dl2ReverbType* reverb, void* buffer, size_t size,
                      FinalMixType* mix, int channel_count_max) {
    return anadir_i3dl2(config, reverb, buffer, size, mix_de(mix), channel_count_max);
}
Result AddI3dl2Reverb(AudioRendererConfig* config, I3dl2ReverbType* reverb, void* buffer, size_t size, SubMixType* mix,
                      int channel_count_max) {
    return anadir_i3dl2(config, reverb, buffer, size, mix_de(mix), channel_count_max);
}
void RemoveI3dl2Reverb(AudioRendererConfig* config, I3dl2ReverbType* reverb, FinalMixType*) {
    quitar(config, reverb->info, kEfectoI3dl2);
    reverb->info = nullptr;
}
void RemoveI3dl2Reverb(AudioRendererConfig* config, I3dl2ReverbType* reverb, SubMixType*) {
    quitar(config, reverb->info, kEfectoI3dl2);
    reverb->info = nullptr;
}
bool IsI3dl2ReverbRemovable(const I3dl2ReverbType* reverb) { return reverb && quitable(reverb->info, kEfectoI3dl2); }

// SetI3dl2ReverbEnabled (sdk+0x148410): enabled y el estado de los parámetros a !enabled.
void SetI3dl2ReverbEnabled(I3dl2ReverbType* reverb, bool enabled) {
    if (InfoEfecto* e = i3dl2_de(reverb)) {
        e->activo = enabled;
        e->estado = enabled ? 0 : 1;
    }
}

// SetI3dl2ReverbInputOutput (sdk+0x147aa0): como mucho min(canales máximos, 6) parejas; el estado vuelve a 0.
void SetI3dl2ReverbInputOutput(I3dl2ReverbType* reverb, const int8_t* input, const int8_t* output, int count) {
    InfoEfecto* e = i3dl2_de(reverb);
    if (!e) return;
    e->estado = 0;
    const int n = std::clamp(std::min(std::min(e->canales_max, kI3dl2CanalesMax), count), 0, kI3dl2CanalesMax);
    for (int i = 0; i < n; i++) e->entrada[i] = input[i], e->salida[i] = output[i];
    e->canales = n;
}

// EffectInfo+0x48, +0x38, +0x40, +0x44, +0x4c, +0x58, +0x50, +0x5c, +0x54, +0x60, +0x3c y +0x64.
void SetI3dl2ReverbRoomGain(I3dl2ReverbType* r, float v) { fijar_i3dl2(r, &InfoEfecto::room_gain, v); }
void SetI3dl2ReverbRoomHfGain(I3dl2ReverbType* r, float v) { fijar_i3dl2(r, &InfoEfecto::room_hf_gain, v); }
void SetI3dl2ReverbLateReverbDecayTime(I3dl2ReverbType* r, TimeSpan t) {
    fijar_i3dl2(r, &InfoEfecto::decay_time, segundos(t));
}
void SetI3dl2ReverbLateReverbHfDecayRatio(I3dl2ReverbType* r, float v) {
    fijar_i3dl2(r, &InfoEfecto::hf_decay_ratio, v);
}
void SetI3dl2ReverbReflectionsGain(I3dl2ReverbType* r, float v) { fijar_i3dl2(r, &InfoEfecto::reflections_gain, v); }
void SetI3dl2ReverbReflectionDelayTime(I3dl2ReverbType* r, TimeSpan t) {
    fijar_i3dl2(r, &InfoEfecto::reflections_delay, segundos(t));
}
void SetI3dl2ReverbReverbGain(I3dl2ReverbType* r, float v) { fijar_i3dl2(r, &InfoEfecto::reverb_gain, v); }
void SetI3dl2ReverbLateReverbDelayTime(I3dl2ReverbType* r, TimeSpan t) {
    fijar_i3dl2(r, &InfoEfecto::reverb_delay, segundos(t));
}
void SetI3dl2ReverbLateReverbDiffusion(I3dl2ReverbType* r, float v) { fijar_i3dl2(r, &InfoEfecto::diffusion, v); }
void SetI3dl2ReverbLateReverbDensity(I3dl2ReverbType* r, float v) { fijar_i3dl2(r, &InfoEfecto::density, v); }
void SetI3dl2ReverbHfReference(I3dl2ReverbType* r, float v) { fijar_i3dl2(r, &InfoEfecto::hf_reference, v); }
void SetI3dl2ReverbDryGain(I3dl2ReverbType* r, float v) { fijar_i3dl2(r, &InfoEfecto::dry_gain, v); }

// --- Memory pools -----------------------------------------------------------------------------------------------------------
// En la consola son la memoria del juego que el proceso de audio puede leer; aquí toda lo es, y un WaveBuffer suena
// esté o no en un pool. Lo que el juego observa es el estado, y el reproductor espera a verlos sueltos para cerrar.
// Los buffers de los Aux sí tienen que estar en un pool enganchado, como en la consola (mapeado()).

// MemoryPoolManager::Acquire (sdk+0x42f48): sin dirección o sin tamaño, o sin sitio libre, no hay pool.
bool AcquireMemoryPool(AudioRendererConfig* config, MemoryPoolType* out, void* address, size_t size) {
    out->info = nullptr;
    Configuracion* c = config_de(config);
    if (!c || !address || !size) return false;
    std::lock_guard lock(g_m);
    for (int i = 0; i < c->n_pools; i++) {
        if (c->pools[i].en_uso) continue;
        c->pools[i] = {true, kPoolNuevo, address, size};
        out->info = &c->pools[i];
        return true;
    }
    return false;
}

void ReleaseMemoryPool(AudioRendererConfig* config, MemoryPoolType* pool) {
    InfoPool* p = pool_de(pool);
    pool->info = nullptr;
    if (!config_de(config) || !p) return;
    std::lock_guard lock(g_m);
    *p = {false, kPoolLiberado, nullptr, 0};
}

// MemoryPoolInfo::Attach (sdk+0x42b30): nuevo o suelto pasa a pedirlo; si estaba pidiendo soltarse, vuelve a enganchado.
bool RequestAttachMemoryPool(MemoryPoolType* pool) {
    InfoPool* p = pool_de(pool);
    if (!p) return false;
    switch (p->estado) {
    case kPoolNuevo:
    case kPoolSuelto: p->estado = kPoolPideEnganchar; return true;
    case kPoolPideSoltar: p->estado = kPoolEnganchado; return true;
    default: return false;
    }
}

// MemoryPoolInfo::Detach (sdk+0x42c2c): enganchado pasa a pedirlo; si aún estaba pidiendo engancharse, queda suelto.
bool RequestDetachMemoryPool(MemoryPoolType* pool) {
    InfoPool* p = pool_de(pool);
    if (!p) return false;
    switch (p->estado) {
    case kPoolEnganchado: p->estado = kPoolPideSoltar; return true;
    case kPoolPideEnganchar: p->estado = kPoolSuelto; return true;
    default: return false;
    }
}

// MemoryPoolInfo::IsAttached (sdk+0x42c68, máscara 0b1101 sobre estado - 2): también mientras pide engancharse o
// soltarse. Por eso el reproductor, tras RequestDetach, sigue viéndolo enganchado hasta que un RequestUpdate lo suelta.
bool IsMemoryPoolAttached(const MemoryPoolType* pool) {
    const InfoPool* p = pool_de(pool);
    return p && (p->estado == kPoolPideSoltar || p->estado == kPoolPideEnganchar || p->estado == kPoolEnganchado);
}

// GetMemoryPoolState (sdk+0x149b70): el estado interno (1..6) pasa al público con la tabla de sdk+0x9ed858
// {3, 2, 3, 0, 1, 3}: nuevo, suelto y liberado son Detached; pide soltarse, RequestDetach; pide engancharse,
// RequestAttach; enganchado, Attached.
MemoryPoolType::State GetMemoryPoolState(const MemoryPoolType* pool) {
    const InfoPool* p = pool_de(pool);
    if (!p) return MemoryPoolType::State_Detached;
    switch (p->estado) {
    case kPoolPideSoltar: return MemoryPoolType::State_RequestDetach;
    case kPoolPideEnganchar: return MemoryPoolType::State_RequestAttach;
    case kPoolEnganchado: return MemoryPoolType::State_Attached;
    default: return MemoryPoolType::State_Detached;
    }
}

void* GetMemoryPoolAddress(const MemoryPoolType* pool) {
    const InfoPool* p = pool_de(pool);
    return p ? p->direccion : nullptr;
}

// Un memcpy también en el SDK (sdk+0x429f0).
void* CopyMemoryPoolData(const MemoryPoolType*, void* destination, const void* source, size_t size) {
    return std::memcpy(destination, source, size);
}

}  // namespace nn::audio
