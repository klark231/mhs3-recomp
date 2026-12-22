#pragma once
// Piezas sueltas del grafo de mezcla del AudioRenderer por software (audio_renderer.cpp): los anillos de los efectos
// Aux, el filtro biquad de las voces, el tamaño del work buffer del I3dl2Reverb y el paso de la frecuencia del
// renderer a la del dispositivo. Sin dependencias de AAudio ni de nn::os, para probarlas fuera del dispositivo.
//
// "sdk+0x…" aquí es el sdk de MH Stories 2 (SDK 9.6, work/scope/sdk.elf), que trae también el servidor de audio
// (nn::audio::server) y el código del DSP (nn::audio::dsp).

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace nnsdk::audio {

// --- Aux: los anillos de envío y de vuelta ---------------------------------------------------------------------------
// AddAux recibe dos buffers del juego (envío y vuelta) del mismo tamaño. Cada uno empieza con un AuxBufferInfo de 0x80
// bytes y sigue con las muestras (int32): InitializeAuxBufferInfo (sdk+0x143d40) lo pone todo a cero y devuelve
// buffer + 0x80. En el AuxBufferInfo, +0x00/+0x04 son la lectura y la escritura del lado de la CPU (el juego) y
// +0x40/+0x44/+0x48 las del DSP (el AuxInfoDsp que recibe el servidor: AuxInfo::Update, sdk+0x16c84c, buffer + 0x40).
// Las cuentas son en muestras y van módulo countMax (un número entero de frames de audio de todos los canales).
//  - Cada frame, el comando Aux del DSP (sdk+0x1746a4) escribe en el envío los canales de entrada del efecto, uno tras
//    otro (el canal i en writeOffset = i * sampleCount, GenerateAuxCommand sdk+0x165300), y lee de la vuelta, en la
//    misma posición, lo que sale por los canales de salida; el último canal avanza las dos cuentas del DSP un frame
//    entero. El DSP no mira lo que ha escrito el juego: lee la vuelta en su posición tal cual (WriteAuxBufferDsp
//    sdk+0x173140, ReadAuxBufferDsp sdk+0x172f80). Con el efecto apagado, pone a cero sus cuentas
//    (ResetAuxBufferDsp sdk+0x173310) y copia la entrada a la salida si son distintas.
//  - El juego lee del envío lo que el DSP ha escrito desde la última vez (ReadAuxBuffer, sdk+0x1439a0) y escribe en la
//    vuelta como mucho hasta la posición de lectura del DSP (WriteAuxBuffer, sdk+0x143b70). Así lo que devuelve sale
//    por los altavoces una vuelta entera del anillo después: el retraso del efecto es countMax muestras, en la
//    consola igual. Si el juego no llega a tiempo, el DSP vuelve a leer lo que hubiera en esa posición del anillo
//    (al principio, los ceros de InitializeAuxBufferInfo), como la consola: ni silencio forzado ni paso directo.
// Las cuentas del DSP las escribe el hilo del mezclador y las lee el del juego: van con atómicos (acquire/release).

constexpr size_t kAuxCabecera = 0x80;
constexpr size_t kAuxCpuLectura = 0x00, kAuxCpuEscritura = 0x04;
constexpr size_t kAuxDspLectura = 0x40, kAuxDspEscritura = 0x44, kAuxDspTotal = 0x48;

inline uint32_t aux_cargar(const uint8_t* info, size_t campo) {
    return __atomic_load_n(reinterpret_cast<const uint32_t*>(info + campo), __ATOMIC_ACQUIRE);
}
inline void aux_guardar(uint8_t* info, size_t campo, uint32_t v) {
    __atomic_store_n(reinterpret_cast<uint32_t*>(info + campo), v, __ATOMIC_RELEASE);
}

// ReadAuxBuffer (sdk+0x1439a0): lo que el DSP ha escrito y el juego aún no ha leído, hasta `cuenta` muestras.
inline uint32_t aux_leer_cpu(uint8_t* info, uint32_t cuenta_max, int32_t* destino, uint32_t cuenta) {
    if (!info || cuenta_max == 0) return 0;
    const uint32_t escrito = aux_cargar(info, kAuxDspEscritura);
    uint32_t r = aux_cargar(info, kAuxCpuLectura);
    if (r >= cuenta_max || escrito >= cuenta_max) return 0;
    const uint32_t hay = (escrito < r ? cuenta_max : 0) - r + escrito;
    aux_guardar(info, kAuxCpuEscritura, escrito);
    const uint32_t n = cuenta < hay ? cuenta : hay;
    const int32_t* datos = reinterpret_cast<const int32_t*>(info + kAuxCabecera);
    for (uint32_t hecho = 0; hecho < n;) {
        const uint32_t trozo = (n - hecho) < (cuenta_max - r) ? (n - hecho) : (cuenta_max - r);
        std::memcpy(destino + hecho, datos + r, trozo * sizeof(int32_t));
        hecho += trozo;
        r = (r + trozo) % cuenta_max;
    }
    aux_guardar(info, kAuxCpuLectura, r);
    return n;
}

// WriteAuxBuffer (sdk+0x143b70): hasta `cuenta` muestras en la vuelta, sin pasar de la lectura del DSP (con las dos
// cuentas iguales, el anillo entero está libre).
inline uint32_t aux_escribir_cpu(uint8_t* info, uint32_t cuenta_max, const int32_t* origen, uint32_t cuenta) {
    if (!info || cuenta_max == 0) return 0;
    uint32_t w = aux_cargar(info, kAuxCpuEscritura);
    const uint32_t leido = aux_cargar(info, kAuxDspLectura);
    if (w >= cuenta_max || leido >= cuenta_max) return 0;
    aux_guardar(info, kAuxCpuLectura, leido);
    const uint32_t libre = (leido > w ? 0 : cuenta_max) + leido - w;
    const uint32_t n = cuenta < libre ? cuenta : libre;
    int32_t* datos = reinterpret_cast<int32_t*>(info + kAuxCabecera);
    for (uint32_t hecho = 0; hecho < n;) {
        const uint32_t trozo = (n - hecho) < (cuenta_max - w) ? (n - hecho) : (cuenta_max - w);
        std::memcpy(datos + w, origen + hecho, trozo * sizeof(int32_t));
        hecho += trozo;
        w = (w + trozo) % cuenta_max;
    }
    aux_guardar(info, kAuxCpuEscritura, w);
    return n;
}

// WriteAuxBufferDsp (sdk+0x173140): un canal de un frame en el envío, en la escritura del DSP + `desplazamiento`;
// `avance` (en el último canal, el frame entero) mueve la escritura. Las muestras pasan de float a int32 como el mix
// buffer de la consola.
inline uint32_t aux_escribir_dsp(uint8_t* info, uint32_t cuenta_max, const float* origen, uint32_t cuenta,
                                 uint32_t desplazamiento, uint32_t avance) {
    if (!info || cuenta_max == 0) return 0;
    const uint32_t base = aux_cargar(info, kAuxDspEscritura);
    uint32_t w = base + desplazamiento;
    if (w > cuenta_max) return 0;
    w %= cuenta_max;
    int32_t* datos = reinterpret_cast<int32_t*>(info + kAuxCabecera);
    for (uint32_t i = 0; i < cuenta; i++) {
        const float s = origen[i];
        datos[w] = s >= 2147483520.0f    ? INT32_MAX
                   : s <= -2147483648.0f ? INT32_MIN
                                         : static_cast<int32_t>(std::lrintf(s));
        if (++w == cuenta_max) w = 0;
    }
    if (avance) aux_guardar(info, kAuxDspEscritura, (base + avance) % cuenta_max);
    return cuenta;
}

// ReadAuxBufferDsp (sdk+0x172f80): un canal de un frame de la vuelta, en la lectura del DSP + `desplazamiento`.
inline uint32_t aux_leer_dsp(uint8_t* info, uint32_t cuenta_max, float* destino, uint32_t cuenta,
                             uint32_t desplazamiento, uint32_t avance) {
    if (!info || cuenta_max == 0) return 0;
    const uint32_t base = aux_cargar(info, kAuxDspLectura);
    uint32_t r = base + desplazamiento;
    if (r > cuenta_max) return 0;
    r %= cuenta_max;
    const int32_t* datos = reinterpret_cast<const int32_t*>(info + kAuxCabecera);
    for (uint32_t i = 0; i < cuenta; i++) {
        destino[i] = float(datos[r]);
        if (++r == cuenta_max) r = 0;
    }
    if (avance) aux_guardar(info, kAuxDspLectura, (base + avance) % cuenta_max);
    return cuenta;
}

// ResetAuxBufferDsp (sdk+0x173310) y ResetAuxBuffer (sdk+0x143db0): las cuentas de un lado a cero.
inline void aux_reiniciar_dsp(uint8_t* info) {
    if (!info) return;
    aux_guardar(info, kAuxDspLectura, 0);
    aux_guardar(info, kAuxDspEscritura, 0);
    aux_guardar(info, kAuxDspTotal, 0);
}
inline void aux_reiniciar_cpu(uint8_t* info) {
    if (!info) return;
    aux_guardar(info, kAuxCpuLectura, 0);
    aux_guardar(info, kAuxCpuEscritura, 0);
    aux_guardar(info, kAuxDspTotal, 0);
}

// --- Biquad de las voces ---------------------------------------------------------------------------------------------
// BiquadFilterParameter: coeficientes en Q14, y = b0·x + b1·x1 + b2·x2 + a1·y1 + a2·y2 (los del denominador ya vienen
// con el signo que suma: ApplyBiquadFilter, sdk+0x1734b0, los multiplica por 1/16384 y los suma). Dos por voz,
// aplicados a cada canal tras la conversión de frecuencia y antes del volumen y la mezcla.
struct Biquad {
    bool activo = false;
    float b[3] = {}, a[2] = {};
    float x1[6] = {}, x2[6] = {}, y1[6] = {}, y2[6] = {};

    // `nuevo`: venía apagado o la voz es nueva; el estado vuelve a cero como en el servidor.
    void fijar(bool enable, const int16_t num[3], const int16_t den[2], bool nuevo) {
        if (enable && (!activo || nuevo)) {
            std::memset(x1, 0, sizeof x1), std::memset(x2, 0, sizeof x2);
            std::memset(y1, 0, sizeof y1), std::memset(y2, 0, sizeof y2);
        }
        activo = enable;
        for (int i = 0; i < 3; i++) b[i] = float(num[i]) * (1.0f / 16384.0f);
        for (int i = 0; i < 2; i++) a[i] = float(den[i]) * (1.0f / 16384.0f);
    }

    void aplicar(float* s, size_t n, int canal) {
        float xa = x1[canal], xb = x2[canal], ya = y1[canal], yb = y2[canal];
        for (size_t i = 0; i < n; i++) {
            const float x = s[i];
            // Lo que no depende de la salida anterior primero: la cadena de cada muestra es un solo fmadd.
            const float t = b[0] * x + b[1] * xa + b[2] * xb + a[1] * yb;
            const float y = t + a[0] * ya;
            xb = xa, xa = x, yb = ya, ya = y;
            s[i] = y;
        }
        // Un filtro inestable no llena la salida de NaN para siempre.
        if (!std::isfinite(ya) || !std::isfinite(yb)) ya = yb = xa = xb = 0;
        x1[canal] = xa, x2[canal] = xb, y1[canal] = ya, y2[canal] = yb;
    }
};

// --- I3dl2Reverb -----------------------------------------------------------------------------------------------------
// I3DL2ReverbGetRequiredDelayLineBufferSize (sdk+0x17ef20) transcrito tal cual: las líneas de retardo (en Q14 de
// muestras por ms) para la frecuencia dada; el número de canales no cuenta. GetRequiredBufferSizeForI3dl2Reverb
// (sdk+0x147590) lo redondea a 64.
inline size_t i3dl2_bytes_lineas(int hz) {
    const int32_t k = hz / 1000;
    const int32_t F = k * (1 << 14);
    auto redondeo = [&](int64_t c) {  // round(F * c / 2^28)
        const int64_t t = int64_t(F) * c;
        const int32_t v = static_cast<int32_t>(static_cast<uint64_t>(t) >> 14);
        return (v >> 14) + static_cast<int32_t>((static_cast<uint32_t>(t) >> 27) & 1);
    };
    auto trunca = [&](int64_t c) {  // floor(F * c / 2^28)
        const int64_t t = int64_t(F) * c;
        return static_cast<int32_t>(static_cast<uint64_t>(t) >> 14) >> 14;
    };
    int32_t w = redondeo(0xb6d11) + trunca(0x44000) + trunca(0x4c000) + redondeo(0x14b207) + trunca(0x34000);
    int64_t total = int64_t(w + 5);
    total += trunca(0x2c000) + 1;
    total += redondeo(0x257c0d) + 1;
    total += trunca(0x24000) + 1;
    total += trunca(0x28000) | 1;
    total += redondeo(0x43e4da) + 1;
    total += trunca(0x1c000) + 1;
    total += (6 * k) | 1;
    total += (trunca(0x640000) | 1) + ((F + k * (1 << 16)) >> 14) + 1;
    return static_cast<size_t>(total) * 4;
}

// --- Salida del renderer al dispositivo ------------------------------------------------------------------------------
// Con el renderer a 32 kHz, el estéreo de su device sink sube a 48 kHz con el mismo Hermite de 4 puntos que las voces.
struct ConversorSalida {
    static constexpr uint64_t kUno = uint64_t{1} << 32;
    uint64_t paso = kUno, fase = kUno;
    float h[2][4] = {};

    void configurar(int hz_entrada, int hz_salida) {
        paso = static_cast<uint64_t>(double(hz_entrada) / double(hz_salida) * double(kUno) + 0.5);
        if (!paso) paso = 1;
        fase = kUno;
        std::memset(h, 0, sizeof h);
    }
    bool directo() const { return paso == kUno; }
    void meter(float izq, float der) {
        for (int k = 0; k < 2; k++) h[k][0] = h[k][1], h[k][1] = h[k][2], h[k][2] = h[k][3];
        h[0][3] = izq, h[1][3] = der;
    }
    static float interpolar(const float* y, float t) {
        const float c1 = 0.5f * (y[2] - y[0]);
        const float c2 = y[0] - 2.5f * y[1] + 2.0f * y[2] - 0.5f * y[3];
        const float c3 = 0.5f * (y[3] - y[0]) + 1.5f * (y[1] - y[2]);
        return ((c3 * t + c2) * t + c1) * t + y[1];
    }
};

}  // namespace nnsdk::audio
