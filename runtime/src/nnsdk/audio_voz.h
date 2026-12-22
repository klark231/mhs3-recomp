#pragma once
// Una voz del AudioRenderer por software (audio_renderer.cpp): su cola de WaveBuffer, el conversor de frecuencia y la
// mezcla a la salida del dispositivo. Sin dependencias de AAudio ni de nn::os, para probarla fuera del dispositivo
// (tools/tests/audio_renderer_prueba.cpp).
//
// Modela lo que hace con una voz PcmInt16 el servidor de audio de la consola, que en este SDK viene dentro del propio
// módulo sdk (direcciones "sdk+0x…" = work/scope/sdk.elf):
//  - Estados Started/Stopped/Paused (server::VoiceInfo::UpdatePlayState, sdk+0x687e8). Al parar, lo que hubiera en cola
//    se da por consumido y posición, historia y fracción vuelven a cero (UpdateParametersForCommandGeneration,
//    sdk+0x68f88); en pausa se conserva todo.
//  - Un buffer se consume cuando la lectura pasa de su final; el acumulado (VoiceState::waveBuffersConsumed) es lo que
//    el cliente compara en GetReleasedWaveBuffer con los que ya ha devuelto (VoiceInfo+0x1b8 frente a +0x30,
//    sdk+0x46b80).
//  - PCM16 intercalado con los offsets en frames: muestra = buffer[(inicio + frame) * canales + canal] (DecodePcm16,
//    sdk+0x6d570).
//  - El volumen de la voz por el de mezcla, con rampa lineal de un frame de audio (5 ms) cuando cambia, y sin rampa en
//    una voz recién adquirida. Al cortar una voz que sonaba, su último valor se deja caer exponencialmente en vez de
//    saltar a cero (depop: ApplyDepop, sdk+0x6ddf0).
// La conversión va directa de la frecuencia de la voz a la del dispositivo con interpolación cúbica de 4 puntos (la
// consola convierte primero a la frecuencia del renderer, 32 o 48 kHz, con un polifásico de 4 taps, y su sink sube
// luego a 48 kHz). Con la misma frecuencia a los dos lados la interpolación devuelve la muestra tal cual.
//
// Formatos: los tres que decodifica la consola (DecodeFromWaveBuffers de MH Stories 2, sdk+0x174c30; en este párrafo
// "sdk+" es el sdk de MH Stories 2, SDK 9.6): PcmInt16 (2), PcmFloat (5) y Adpcm (6). El ADPCM es el DSP-ADPCM de
// la consola, solo mono (DecodeAdpcm, sdk+0x1754b0): tramas de 8 bytes, cabecera (índice del predictor en el nibble
// alto, escala en el bajo) y 14 muestras de 4 bits; muestra = (n << escala << 11 + c0*h1 + c1*h2 + 0x400) >> 11,
// saturada. Con el WaveBuffer en su muestra 0 (al empezar y en cada vuelta del bucle) se carga su AdpcmContext si lo
// trae (sdk+0x174de4..0x174e0c); si no, la historia sigue la del buffer anterior. Los offsets van en muestras.
// Dos modos de salida: mezclar() suma estéreo con ganancias (el renderer sin grafo) y generar() deja cada canal ya
// convertido de frecuencia para que el renderer lo reparta por sus mix buffers.

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace nnsdk::audio {

constexpr int kVozCanalesMax = 6;    // canales de una voz (los VoiceChannelResource de un VoiceInfo, sdk+0x47304)
constexpr int kVozOndasMax = 4;      // VoiceType::WaveBufferCountMax (sdk+0xa36d0c)
constexpr int kRampaFrames = 240;    // un frame de audio de la consola a 48 kHz
// Caída del depop por muestra a 48 kHz: 0x7B29 en Q15, la constante del comando DepopForMixBuffers.
constexpr float kDepopCaida = 0.962189f;

// SampleFormat de nn::audio que sabe tocar la voz.
enum FormatoVoz : uint8_t { kFormatoPcm16 = 2, kFormatoPcmFloat = 5, kFormatoAdpcm = 6 };
constexpr int kAdpcmMuestrasTrama = 14, kAdpcmBytesTrama = 8;

// nn::audio::AdpcmContext: la cabecera de la trama y las dos últimas muestras (h1 la más reciente).
struct ContextoAdpcm {
    uint16_t cabecera = 0;
    int16_t h1 = 0, h2 = 0;
};

// Muestras (por canal) que caben en `bytes` de un buffer de ese formato.
inline int64_t muestras_en(uint8_t formato, size_t bytes, int canales) {
    if (canales < 1) canales = 1;
    switch (formato) {
    case kFormatoAdpcm: {
        const int64_t tramas = static_cast<int64_t>(bytes / kAdpcmBytesTrama);
        const int64_t resto = static_cast<int64_t>(bytes % kAdpcmBytesTrama);
        return tramas * kAdpcmMuestrasTrama + (resto > 1 ? (resto - 1) * 2 : 0);
    }
    case kFormatoPcmFloat: return static_cast<int64_t>(bytes / (sizeof(float) * size_t(canales)));
    default: return static_cast<int64_t>(bytes / (sizeof(int16_t) * size_t(canales)));
    }
}

// Un WaveBuffer ya en el mezclador. Los datos siguen en la memoria del juego (su memory pool), como en la consola: se
// leen al tocar y dejan de mirarse en cuanto el buffer se da por consumido.
struct OndaVoz {
    const void* datos = nullptr;  // int16_t (PcmInt16), float (PcmFloat) o tramas ADPCM, según el formato de la voz
    int32_t inicio = 0, fin = 0;  // frames [inicio, fin)
    bool bucle = false;           // WaveBuffer::loop: se repite hasta que paran la voz
    bool hay_contexto = false;    // ADPCM: el WaveBuffer traía pContext (copiado al encolarlo)
    ContextoAdpcm contexto;
};

class VozMezcla {
public:
    enum Estado : uint8_t { kSonando, kParada, kPausada };

    void reiniciar() { *this = VozMezcla{}; }

    // `ratio`: frames de la voz por frame de salida (frecuencia de la voz por su tono, entre la del dispositivo).
    void configurar(int canales, double ratio) {
        canales_ = canales < 1 ? 1 : canales > kVozCanalesMax ? kVozCanalesMax : canales;
        if (!(ratio > 0)) ratio = 1;
        if (ratio > 16) ratio = 16;
        paso_ = static_cast<uint64_t>(ratio * double(kUno) + 0.5);
        if (!paso_) paso_ = 1;
    }

    // El formato de sus WaveBuffer y, en ADPCM, los 16 coeficientes del AdpcmParameter (8 pares). Por defecto,
    // PcmInt16. reiniciar() lo devuelve a PcmInt16.
    void fijar_formato(uint8_t formato, const int16_t* coeficientes) {
        formato_ = formato == kFormatoAdpcm || formato == kFormatoPcmFloat ? formato : uint8_t{kFormatoPcm16};
        if (coeficientes) std::memcpy(coef_, coeficientes, sizeof coef_);
    }

    // false si la cola está llena (el cliente no deja pasar de 4: AppendWaveBuffer, sdk+0x46a58).
    bool encolar(const OndaVoz& o) {
        if (n_ == kVozOndasMax) return false;
        cola_[(cabeza_ + n_) % kVozOndasMax] = o;
        if (n_++ == 0) empezar_onda();
        saltar_vacios();
        return true;
    }

    // `depop` (2 valores, se le suma): lo que sonaba en el momento de cortar la voz.
    void fijar_estado(Estado nuevo, float* depop) {
        if (nuevo == estado_) return;
        if (nuevo == kParada) vaciar();
        cortar(depop);
        estado_ = nuevo;
    }

    // Toda la cola se da por consumida y la lectura vuelve al principio, sin cambiar de estado: lo que hace el servidor
    // al parar la voz, y lo que toca cuando la memoria de alguno de sus buffers deja de valer (su memory pool se
    // suelta con la voz parada o en pausa). Entera y no solo ese buffer: el juego los recoge por orden.
    void vaciar() {
        consumidos_ += static_cast<uint32_t>(n_);
        n_ = 0, cabeza_ = 0, pos_ = 0, vivos_ = 0;
        fase_ = kUno;
        std::memset(h_, 0, sizeof h_);
        adpcm_ = {};
        en_inicio_ = false;
    }

    // Cuánto de cada canal de la voz va a cada canal de la salida. Con `rampa`, se llega en kRampaFrames.
    void fijar_ganancias(const float g[kVozCanalesMax][2], bool rampa) {
        bool cambia = false;
        for (int c = 0; c < kVozCanalesMax; c++)
            for (int k = 0; k < 2; k++) cambia |= g[c][k] != objetivo_[c][k];
        if (!cambia && rampa) return;
        std::memcpy(objetivo_, g, sizeof objetivo_);
        if (!rampa) {
            std::memcpy(g_, g, sizeof g_);
            rampa_ = 0;
            return;
        }
        for (int c = 0; c < kVozCanalesMax; c++)
            for (int k = 0; k < 2; k++) paso_g_[c][k] = (objetivo_[c][k] - g_[c][k]) / kRampaFrames;
        rampa_ = kRampaFrames;
    }

    // Suma a `salida` (estéreo intercalado, en unidades de PCM16) `frames` frames de la voz.
    void mezclar(float* salida, size_t frames) {
        if (estado_ != kSonando || (n_ == 0 && vivos_ == 0)) return;
        for (size_t i = 0; i < frames; i++) {
            while (fase_ >= kUno) {
                avanzar();
                fase_ -= kUno;
            }
            const float t = static_cast<float>(fase_) * (1.0f / float(kUno));
            float izq = 0, der = 0;
            for (int c = 0; c < canales_; c++) {
                const float s = interpolar(h_[c], t);
                izq += s * g_[c][0];
                der += s * g_[c][1];
            }
            salida[2 * i] += izq;
            salida[2 * i + 1] += der;
            ultimo_[0] = izq, ultimo_[1] = der;
            if (rampa_) {
                const bool fin = --rampa_ == 0;
                for (int c = 0; c < canales_; c++)
                    for (int k = 0; k < 2; k++) g_[c][k] = fin ? objetivo_[c][k] : g_[c][k] + paso_g_[c][k];
            }
            fase_ += paso_;
        }
        if (n_ == 0 && vivos_ == 0) ultimo_[0] = ultimo_[1] = 0;  // se acabó sola: nada que cortar
    }

    // Lo mismo sin ganancias: `frames` frames de la voz ya convertidos de frecuencia en salida[canal][0..frames), un
    // buffer por canal de la voz. false (y `salida` sin tocar) si no suena: parada, en pausa o sin nada que tocar.
    bool generar(float* const* salida, size_t frames) {
        if (estado_ != kSonando || (n_ == 0 && vivos_ == 0)) return false;
        for (size_t i = 0; i < frames; i++) {
            while (fase_ >= kUno) {
                avanzar();
                fase_ -= kUno;
            }
            if (fase_ == 0) {  // misma frecuencia (o justo en una muestra): la muestra tal cual
                for (int c = 0; c < canales_; c++) salida[c][i] = h_[c][1];
            } else {
                const float t = static_cast<float>(fase_) * (1.0f / float(kUno));
                for (int c = 0; c < canales_; c++) salida[c][i] = interpolar(h_[c], t);
            }
            fase_ += paso_;
        }
        return true;
    }

    // El reloj de reserva: pasan `frames` frames de salida sin sonar.
    void descartar(size_t frames) {
        if (estado_ != kSonando || (n_ == 0 && vivos_ == 0)) return;
        fase_ += paso_ * frames;
        while (fase_ >= kUno) {
            fase_ -= kUno;
            if (n_ == 0 && vivos_ == 0) {  // ya no queda nada: el resto del tiempo no cuenta
                fase_ &= kUno - 1;
                break;
            }
            avanzar();
        }
        if (rampa_) {
            std::memcpy(g_, objetivo_, sizeof g_);
            rampa_ = 0;
        }
        ultimo_[0] = ultimo_[1] = 0;
    }

    // La voz deja de existir (ReleaseVoiceSlot, o el renderer se para o se cierra con ella sonando).
    void cortar(float* depop) {
        if (estado_ == kSonando && depop) depop[0] += ultimo_[0], depop[1] += ultimo_[1];
        ultimo_[0] = ultimo_[1] = 0;
    }

    Estado estado() const { return estado_; }
    int canales() const { return canales_; }
    uint32_t consumidos() const { return consumidos_; }  // acumulado desde reiniciar()
    // Frames de sus WaveBuffer que la voz ha tocado desde reiniciar(), a su propia frecuencia (lo que el servidor de
    // audio devuelve como playedSampleCount): el reloj con el que CRI Atom sabe por dónde va cada sonido.
    uint64_t tocados() const { return tocados_; }
    int en_cola() const { return n_; }
    // ¿Algún buffer en cola dentro de [base, base + bytes)? Mientras lo haya, su memory pool no se puede soltar.
    bool usa(const void* base, size_t bytes) const {
        const auto lo = reinterpret_cast<uintptr_t>(base), hi = lo + bytes;
        for (int i = 0; i < n_; i++) {
            const auto p = reinterpret_cast<uintptr_t>(cola_[(cabeza_ + i) % kVozOndasMax].datos);
            if (p >= lo && p < hi) return true;
        }
        return false;
    }

private:
    static constexpr uint64_t kUno = uint64_t{1} << 32;  // un frame de la voz en la fase (32.32)

    // Hermite de 4 puntos entre y[1] y y[2]; en t = 0 da y[1] exacto.
    static float interpolar(const float* y, float t) {
        const float c1 = 0.5f * (y[2] - y[0]);
        const float c2 = y[0] - 2.5f * y[1] + 2.0f * y[2] - 0.5f * y[3];
        const float c3 = 0.5f * (y[3] - y[0]) + 1.5f * (y[1] - y[2]);
        return ((c3 * t + c2) * t + c1) * t + y[1];
    }

    // Los buffers sin datos se dan por tocados en cuanto llegan a la cabeza.
    void saltar_vacios() {
        while (n_ > 0) {
            const OndaVoz& o = cola_[cabeza_];
            if (o.datos && o.fin > o.inicio) break;
            sacar();
        }
    }
    void sacar() {
        cabeza_ = (cabeza_ + 1) % kVozOndasMax;
        consumidos_++;
        if (--n_ > 0) empezar_onda();
    }
    // La lectura vuelve a la primera muestra del buffer de la cabeza (al llegar a él o en cada vuelta del bucle).
    void empezar_onda() {
        pos_ = cola_[cabeza_].inicio;
        en_inicio_ = true;
    }

    // La muestra `pos` de una voz ADPCM (mono), con la historia y la cabecera de adpcm_.
    float muestra_adpcm(const OndaVoz& o, int32_t pos) {
        if (en_inicio_) {  // la muestra 0 del WaveBuffer: su contexto, si lo trae (sdk+0x174de4)
            if (o.hay_contexto) adpcm_ = o.contexto;
            en_inicio_ = false;
        }
        const uint8_t* trama = static_cast<const uint8_t*>(o.datos) +
                               static_cast<ptrdiff_t>(pos / kAdpcmMuestrasTrama) * kAdpcmBytesTrama;
        const int i = pos % kAdpcmMuestrasTrama;
        if (i == 0) adpcm_.cabecera = trama[0];  // a mitad de trama sigue la cabecera que había (la del contexto)
        const uint8_t b = trama[1 + i / 2];
        const int nibble = (((i & 1 ? b : b >> 4) & 0xf) ^ 8) - 8;
        const int escala = adpcm_.cabecera & 0xf, p = (adpcm_.cabecera >> 4) & 7;
        int32_t s = (nibble * (1 << escala)) * 2048 + coef_[2 * p] * adpcm_.h1 + coef_[2 * p + 1] * adpcm_.h2;
        s = (s + 0x400) >> 11;
        s = s < -32768 ? -32768 : s > 32767 ? 32767 : s;
        adpcm_.h2 = adpcm_.h1;
        adpcm_.h1 = static_cast<int16_t>(s);
        return float(s);
    }

    // Un frame más de la voz a la historia: el siguiente de la cola o, si no hay, silencio.
    void avanzar() {
        for (int c = 0; c < canales_; c++) h_[c][0] = h_[c][1], h_[c][1] = h_[c][2], h_[c][2] = h_[c][3];
        if (n_ == 0) {
            for (int c = 0; c < canales_; c++) h_[c][3] = 0;
            if (vivos_ > 0) vivos_--;
            return;
        }
        const OndaVoz& o = cola_[cabeza_];
        switch (formato_) {
        case kFormatoAdpcm: h_[0][3] = muestra_adpcm(o, pos_); break;
        case kFormatoPcmFloat: {  // DecodePcmFloat (sdk+0x175360): por 32767, truncado y saturado
            const float* frame = static_cast<const float*>(o.datos) + static_cast<ptrdiff_t>(pos_) * canales_;
            for (int c = 0; c < canales_; c++) {
                const float s = std::trunc(frame[c] * 32767.0f);
                h_[c][3] = s < -32768.0f ? -32768.0f : s > 32767.0f ? 32767.0f : s;
            }
            break;
        }
        default: {
            const int16_t* frame = static_cast<const int16_t*>(o.datos) + static_cast<ptrdiff_t>(pos_) * canales_;
            for (int c = 0; c < canales_; c++) h_[c][3] = frame[c];
            break;
        }
        }
        en_inicio_ = false;
        vivos_ = 3;
        tocados_++;
        if (++pos_ >= o.fin) {
            if (o.bucle) {
                empezar_onda();
            } else {
                sacar();
                saltar_vacios();
            }
        }
    }

    OndaVoz cola_[kVozOndasMax];
    int cabeza_ = 0, n_ = 0;
    int32_t pos_ = 0;            // frame del buffer de la cabeza que toca leer
    uint32_t consumidos_ = 0;
    uint64_t tocados_ = 0;
    int canales_ = 1;
    uint64_t paso_ = kUno, fase_ = kUno;  // con fase_ >= kUno toca traer otro frame antes de interpolar
    float h_[kVozCanalesMax][4] = {};     // los 4 últimos frames de la voz, por canal
    int vivos_ = 0;                       // frames de la historia que aún no son silencio de relleno
    float g_[kVozCanalesMax][2] = {}, objetivo_[kVozCanalesMax][2] = {}, paso_g_[kVozCanalesMax][2] = {};
    int rampa_ = 0;
    float ultimo_[2] = {};  // lo último que sumó a la salida
    Estado estado_ = kParada;
    uint8_t formato_ = kFormatoPcm16;
    bool en_inicio_ = false;  // la próxima muestra es la primera del WaveBuffer (ADPCM: toca cargar su contexto)
    int16_t coef_[16] = {};   // AdpcmParameter
    ContextoAdpcm adpcm_;     // la historia del decodificador ADPCM
};

}  // namespace nnsdk::audio
