// Entrada de la APK (GameActivity, una NativeActivity): espera la ventana, manda stdout a <datos>/log.txt y
// arranca el juego en su propio hilo. El hilo de android_main sigue atendiendo a Android y traduce
// el mando de la Flip a botones de la Switch; los controles táctiles, el menú de ajustes y la vibración van por
// GameActivity (android/java), con sus métodos native al final de este fichero.

#include <mutex>
#include <vector>
#include <android/configuration.h>
#include <android/input.h>
#include <android/keycodes.h>
#include <android/log.h>
#include <android/window.h>
#include <android_native_app_glue.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

#include "adrenotools/driver.h"
#include "loader/crash.h"
#include "loader/run.h"
#include "nnsdk/host.h"
#include "nnsdk/ini.h"
#include "nnsdk/rutas.h"

namespace {

// <datos>: la carpeta del juego que eligió el usuario en la pantalla de inicio (SetupActivity, files/carpeta.txt).
std::string g_data;
RunConfig g_cfg;

// El log pasa por una tubería de 1 MB que vacía un hilo propio ("LogSD"). Antes cada printf escribía en la SD (FUSE →
// MediaProvider → exFAT) desde el hilo que lo hacía, y con <datos>/registro línea a línea: ~100 escrituras por segundo
// desde el executor, el hilo del juego (las instantáneas del vigilante, 100 líneas) y el del audio. Cuando la SD se
// atascaba (guardando pipelines.bin, 4-7 s) esos hilos esperaban con ella: de 30 a 1-3 fps y el audio a saltos con el
// juego quieto. Ahora solo espera si la tubería se llena (~100 s del log normal). <datos>/log_directo: como antes.
int g_log_file = -1;  // log.txt
int g_log_pipe = -1;  // extremo de lectura de la tubería
std::atomic<uint64_t> g_log_read{0}, g_log_written{0};  // bytes que LogSD sacó de la tubería y que ya escribió

void write_all(int fd, const char* p, ssize_t n) {
    while (n > 0) {
        const ssize_t w = write(fd, p, static_cast<size_t>(n));
        if (w > 0) {
            p += w;
            n -= w;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else {
            return;  // SD llena o quitada: se pierde
        }
    }
}

void* log_writer(void*) {
    pthread_setname_np(pthread_self(), "LogSD");
    static char buffer[1 << 16];
    for (;;) {
        const ssize_t n = read(g_log_pipe, buffer, sizeof buffer);
        if (n > 0) {
            g_log_read += static_cast<uint64_t>(n);
            write_all(g_log_file, buffer, n);
            g_log_written += static_cast<uint64_t>(n);
        } else if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
            if (errno == EAGAIN) usleep(1000);  // drain_log_pipe la dejó sin bloqueo: el proceso está saliendo
        } else {
            return nullptr;
        }
    }
}

// Tras un crash, antes de _exit (async-signal-safe): que lo que quede en la tubería llegue al fichero. Lo normal es que
// LogSD lo vacíe en unos ms (y así queda en orden): se le esperan hasta 300 ms. Si está atascado con la SD, se vacía
// desde aquí (sin bloquear; el trozo que tenga LogSD a medias puede quedar después o perderse).
void drain_log_pipe() {
    const timespec step{0, 5 * 1000 * 1000};
    for (int k = 0, quiet = 0; k < 60; k++) {
        int pending = 0;
        const bool empty = ioctl(g_log_pipe, FIONREAD, &pending) == 0 && pending == 0 && g_log_read == g_log_written;
        if (empty && ++quiet == 2) return;  // dos veces seguidas: LogSD no tiene nada entre manos
        if (!empty) quiet = 0;
        nanosleep(&step, nullptr);
    }
    const int flags = fcntl(g_log_pipe, F_GETFL);
    if (flags >= 0) fcntl(g_log_pipe, F_SETFL, flags | O_NONBLOCK);
    char buffer[4096];
    for (int k = 0; k < 4096; k++) {  // como mucho 16 MB
        const ssize_t n = read(g_log_pipe, buffer, sizeof buffer);
        if (n <= 0) break;
        write_all(g_log_file, buffer, n);
    }
}

// stdout (y luego stderr) pasa a ser la tubería; el fichero lo escribe log_writer. false: sigue escribiendo directo.
bool start_log_pipe() {
    fflush(stdout);
    int p[2];
    if (pipe2(p, O_CLOEXEC) != 0) return false;
    fcntl(p[1], F_SETPIPE_SZ, 1 << 20);  // si no se puede, se queda en 64 KB
    const int file = dup(fileno(stdout));
    pthread_t thread;
    g_log_file = file;
    g_log_pipe = p[0];
    if (file < 0 || pthread_create(&thread, nullptr, log_writer, nullptr) != 0) {
        if (file >= 0) close(file);
        close(p[0]);
        close(p[1]);
        g_log_file = g_log_pipe = -1;
        return false;
    }
    pthread_detach(thread);
    dup2(p[1], fileno(stdout));
    close(p[1]);
    g_crash_log_drain = drain_log_pipe;
    return true;
}
NnsdkInput g_input;
// Lo que suma cada fuente; publish() los junta en g_input. Atómicos: los toques llegan desde el hilo de la interfaz de
// Java (GameActivity), las teclas y los ejes desde el de android_main.
std::atomic<uint64_t> g_key_buttons{0}, g_axis_buttons{0};

// Bits de nn::hid::NpadButton.
enum : uint64_t {
    kA = 1 << 0, kB = 1 << 1, kX = 1 << 2, kY = 1 << 3, kStickL = 1 << 4, kStickR = 1 << 5, kL = 1 << 6, kR = 1 << 7,
    kZL = 1 << 8, kZR = 1 << 9, kPlus = 1 << 10, kMinus = 1 << 11, kLeft = 1 << 12, kUp = 1 << 13, kRight = 1 << 14,
    kDown = 1 << 15, kStickLLeft = 1 << 16, kStickLUp = 1 << 17, kStickLRight = 1 << 18, kStickLDown = 1 << 19,
    kStickRLeft = 1 << 20, kStickRUp = 1 << 21, kStickRRight = 1 << 22, kStickRDown = 1 << 23,
};

// Dos formas de leer los botones. Por nombre: el botón que Android llama A es la A de la consola original. Por posición: en un mando
// de Xbox BUTTON_A es el de abajo, que en la consola original es la B.
// La Flip 2 tiene dos modos de mando (se cambian en los ajustes rápidos) y se usan los dos: en los dos, cada botón va
// donde está en la consola original (el de abajo, la B: saltar). Su mando (USB 2022:3002) se llama "Xbox Wireless Controller" EN LOS
// DOS MODOS y conserva el id; lo que cambia es la tecla que manda cada botón: en modo Xbox el de abajo manda BUTTON_A (por
// posición) y en modo Retro manda BUTTON_B (por nombre). El modo lo apunta su servicio de mapeo (com.rp.mapping, al
// elegir el mando "X-Box", "Retro Gamepad" o "None") en la propiedad persist.sys.gamepad.type: 1, 0 o 2. Antes se elegía
// por el nombre del mando y en modo Retro los botones salían cruzados (el de abajo hacía de A).
// Cualquier otro mando, y las teclas que inyecta adb: por posición, que es como Android entrega los mandos (BUTTON_A es el
// botón de abajo también en los mandos de otras consolas). La consola sin esa propiedad (otro firmware): por nombre solo
// si su mando se presenta como el del modo Retro (2022:3001, "Retroid Pocket Controller").
// <datos>/botones_xbox y <datos>/botones_retro (en vivo) fuerzan una u otra para todos.
int forced_layout() {  // 1: Xbox (por posición), 0: Retro (por nombre), -1: sin forzar
    static int checks = 0, forced = -1;
    if (checks++ % 32 == 0)
        forced = nnsdk::ini::on("botones_xbox") ? 1 : nnsdk::ini::on("botones_retro") ? 0 : -1;
    return forced;
}
struct PadInfo {
    std::string name;
    int vendor = 0, product = 0;
    int layout = -1;  // el último elegido (para avisar en el log cuando cambia)
    // Los ejes que dice tener (InputDevice.getMotionRange), para saber dónde están su stick derecho y sus gatillos:
    // cada mando los pone en un sitio (ver pad_axes).
    bool z = false, rz = false, rx = false, ry = false, ltrigger = false, rtrigger = false, brake = false, gas = false;
    bool z_signed = false;  // Z/RZ de -1 a 1 (en reposo -1) cuando hacen de gatillos
    bool axes_logged = false;
};
// El nombre y los ids USB del mando por JNI (InputDevice.getDevice(id)), una vez por id.
PadInfo device_info(ANativeActivity* activity, int32_t id) {
    PadInfo info;
    JNIEnv* env = nullptr;
    JavaVMAttachArgs attach{JNI_VERSION_1_6, "entrada", nullptr};
    if (!activity || activity->vm->AttachCurrentThread(&env, &attach) != JNI_OK || !env) return info;
    if (jclass cls = env->FindClass("android/view/InputDevice")) {
        jmethodID get = env->GetStaticMethodID(cls, "getDevice", "(I)Landroid/view/InputDevice;");
        jmethodID get_name = env->GetMethodID(cls, "getName", "()Ljava/lang/String;");
        jmethodID get_vendor = env->GetMethodID(cls, "getVendorId", "()I");
        jmethodID get_product = env->GetMethodID(cls, "getProductId", "()I");
        jobject device = get && get_name && get_vendor && get_product ? env->CallStaticObjectMethod(cls, get, id) : nullptr;
        if (device) {
            if (auto* str = static_cast<jstring>(env->CallObjectMethod(device, get_name))) {
                if (const char* chars = env->GetStringUTFChars(str, nullptr)) {
                    info.name = chars;
                    env->ReleaseStringUTFChars(str, chars);
                }
            }
            info.vendor = env->CallIntMethod(device, get_vendor);
            info.product = env->CallIntMethod(device, get_product);
            jmethodID range = env->GetMethodID(cls, "getMotionRange", "(I)Landroid/view/InputDevice$MotionRange;");
            jclass range_cls = env->FindClass("android/view/InputDevice$MotionRange");
            jmethodID get_min = range_cls ? env->GetMethodID(range_cls, "getMin", "()F") : nullptr;
            auto has = [&](int32_t axis, float* min = nullptr) {
                jobject r = range ? env->CallObjectMethod(device, range, axis) : nullptr;
                if (env->ExceptionCheck()) env->ExceptionClear();
                if (r && min && get_min) *min = env->CallFloatMethod(r, get_min);
                if (r) env->DeleteLocalRef(r);
                return r != nullptr;
            };
            float z_min = 0;
            info.z = has(AMOTION_EVENT_AXIS_Z, &z_min), info.rz = has(AMOTION_EVENT_AXIS_RZ);
            info.rx = has(AMOTION_EVENT_AXIS_RX), info.ry = has(AMOTION_EVENT_AXIS_RY);
            info.ltrigger = has(AMOTION_EVENT_AXIS_LTRIGGER), info.rtrigger = has(AMOTION_EVENT_AXIS_RTRIGGER);
            info.brake = has(AMOTION_EVENT_AXIS_BRAKE), info.gas = has(AMOTION_EVENT_AXIS_GAS);
            info.z_signed = z_min < -0.5f;
        }
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    activity->vm->DetachCurrentThread();  // el hilo de la app no se queda enganchado (al salir abortaría)
    return info;
}
// El modo del mando de la Retroid (persist.sys.gamepad.type): 1 Xbox, 0 Retro, 2 ninguno; -1 si no existe la propiedad.
int retroid_pad_mode() {
    char value[PROP_VALUE_MAX] = "";
    return __system_property_get("persist.sys.gamepad.type", value) > 0 ? atoi(value) : -1;
}
constexpr int kRetroidVendor = 0x2022;
// true: los botones de ese mando se leen por posición (Xbox). Se mira en cada tecla: el modo de la Flip cambia con el
// juego abierto y sin que el mando cambie de id.
PadInfo& pad_info(ANativeActivity* activity, int32_t device) {
    static std::map<int32_t, PadInfo> pads;
    auto it = pads.find(device);
    if (it == pads.end()) it = pads.emplace(device, device > 0 ? device_info(activity, device) : PadInfo{}).first;
    return it->second;
}
bool xbox_layout(ANativeActivity* activity, int32_t device) {
    PadInfo& pad = pad_info(activity, device);
    const int forced = forced_layout();
    // El mando de la consola. El sistema de la Retroid vuelve a crear los mandos externos como dispositivos suyos, con
    // el vendor de la consola (un DualSense por Bluetooth llega como 2022:3001 "DualSense Wireless Controller") pero
    // con sus botones por posición, sin el cambio del modo Retro: lo que distingue al de la consola es el nombre,
    // "Retroid Pocket Controller", o "Xbox Wireless Controller" 2022:3002 (modo Xbox, o recién pasado a Retro sin
    // volver a enumerarse).
    const bool console = pad.vendor == kRetroidVendor &&
                         (strcasestr(pad.name.c_str(), "retroid") ||
                          (pad.product == 0x3002 && strcasestr(pad.name.c_str(), "xbox wireless controller")));
    const int mode = console ? retroid_pad_mode() : -1;
    bool xbox;
    const char* why;
    if (forced >= 0) xbox = forced == 1, why = "forzado por <datos>/botones_xbox o botones_retro";
    else if (!console) xbox = true, why = "no es el mando de la consola: los externos llegan por posición";
    else if (mode == 1) xbox = true, why = "modo Xbox de la consola";
    else if (mode == 0) xbox = false, why = "modo Retro de la consola";
    else  // sin la propiedad (otro firmware): en modo Retro el mando se presenta como 2022:3001 "Retroid Pocket Controller"
        xbox = !strcasestr(pad.name.c_str(), "retroid"), why = "por cómo se presenta el mando de la consola";
    if (pad.layout != static_cast<int>(xbox)) {
        printf("[entrada] mando %d \"%s\" (%04x:%04x): botones %s (%s)\n", device, pad.name.c_str(), pad.vendor, pad.product,
               xbox ? "por posición, como un mando de Xbox" : "por nombre, como la consola original", why);
        fflush(stdout);  // que se vea en el log al momento: es lo primero que se mira si los botones salen cruzados
        // Con otra lectura a medio pulsar, el botón se quedaría puesto: los cuatro, fuera.
        if (pad.layout >= 0) g_key_buttons &= ~(kA | kB | kX | kY);
        pad.layout = xbox;
    }
    return xbox;
}
uint64_t button_for(int32_t keycode, bool xbox) {
    switch (keycode) {
        case AKEYCODE_BUTTON_A: return xbox ? kB : kA;
        case AKEYCODE_BUTTON_B: return xbox ? kA : kB;
        case AKEYCODE_BUTTON_X: return xbox ? kY : kX;
        case AKEYCODE_BUTTON_Y: return xbox ? kX : kY;
        case AKEYCODE_BUTTON_L1: return kL;
        case AKEYCODE_BUTTON_R1: return kR;
        case AKEYCODE_BUTTON_L2: return kZL;
        case AKEYCODE_BUTTON_R2: return kZR;
        case AKEYCODE_BUTTON_THUMBL: return kStickL;
        case AKEYCODE_BUTTON_THUMBR: return kStickR;
        case AKEYCODE_BUTTON_START: return kPlus;
        case AKEYCODE_BUTTON_SELECT:
        case AKEYCODE_BACK: return kMinus;
        case AKEYCODE_DPAD_UP: return kUp;
        case AKEYCODE_DPAD_DOWN: return kDown;
        case AKEYCODE_DPAD_LEFT: return kLeft;
        case AKEYCODE_DPAD_RIGHT: return kRight;
        default: return 0;
    }
}

int32_t to_stick(float v) { return static_cast<int32_t>(std::lround(std::fmax(-1.0f, std::fmin(1.0f, v)) * 32767.0f)); }

uint64_t g_auto_buttons = 0;  // DEPURACIÓN: autojuego (NIER_AUTOJUEGO)
// El jugador tocó el mando físico: el autojuego se retira para siempre (las teclas que inyecta adb vienen del
// dispositivo virtual, id < 0, y no cuentan).
std::atomic<bool> g_player_took_over{false};
void take_over(AInputEvent* event) {
    if (AInputEvent_getDeviceId(event) <= 0) return;
    // Solo un botón pulsado o un stick movido de verdad: el mando de la Flip manda eventos de ejes en reposo, y eso
    // paraba el paseo automático nada más empezar.
    const bool key = AInputEvent_getType(event) == AINPUT_EVENT_TYPE_KEY && AKeyEvent_getAction(event) == AKEY_EVENT_ACTION_DOWN;
    // (la pantalla táctil también manda eventos de movimiento, con X e Y en píxeles: solo cuentan los de un joystick)
    const bool stick = AInputEvent_getType(event) == AINPUT_EVENT_TYPE_MOTION &&
                       (AInputEvent_getSource(event) & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK &&
                       (std::fabs(AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_X, 0)) > 0.5f ||
                        std::fabs(AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_Y, 0)) > 0.5f ||
                        std::fabs(AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_Z, 0)) > 0.5f ||
                        std::fabs(AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_RZ, 0)) > 0.5f);
    if ((!key && !stick) || g_player_took_over.exchange(true)) return;
    g_auto_buttons = 0;
    printf("[entrada] el jugador toma el mando: autojuego desactivado\n");
}

// DEPURACIÓN: grabación del mando. Con <datos>/grabar al arrancar, cada cambio (botones y sticks) se apunta con su
// segundo desde el arranque en <datos>/grabacion.txt ("t botones lx ly rx ry"); un hilo lo escribe cada segundo, así
// ningún evento espera a la SD. Con <datos>/reproducir al arrancar, se vuelve a tocar igual desde el arranque (para
// repetir una sesión del jugador en las pruebas). Tocar el mando físico durante la reproducción la para.
const auto g_boot = std::chrono::steady_clock::now();
bool g_recording = false, g_replaying = false;
std::mutex g_rec_mutex;
std::string g_rec_buffer;
uint64_t g_rec_last_buttons = ~0ull;
int32_t g_rec_last_sticks[4] = {};

double since_boot() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_boot).count(); }

void record_input() {
    if (!g_recording || g_replaying) return;
    std::lock_guard lock(g_rec_mutex);
    const uint64_t buttons = g_input.buttons;
    int32_t sticks[4];
    for (int k = 0; k < 4; k++) sticks[k] = g_input.sticks[k];
    if (buttons == g_rec_last_buttons && memcmp(g_rec_last_sticks, sticks, sizeof sticks) == 0) return;
    g_rec_last_buttons = buttons;
    memcpy(g_rec_last_sticks, sticks, sizeof sticks);
    char line[96];
    snprintf(line, sizeof line, "%.3f %llx %d %d %d %d\n", since_boot(), static_cast<unsigned long long>(buttons), sticks[0],
             sticks[1], sticks[2], sticks[3]);
    g_rec_buffer += line;
}

// Los controles táctiles (GameActivity.java): sus botones, y los sticks que lleva un dedo (bit 0 el izquierdo, bit 1 el
// derecho). Un stick tocado manda sobre el del mando; al soltarlo vuelve el del mando (g_pad_sticks).
std::atomic<uint64_t> g_touch_buttons{0};
std::atomic<uint32_t> g_touch_sticks_on{0};
std::atomic<int32_t> g_pad_sticks[4] = {};
// Where the touch sticks are (kept for when a combo lets go of one), and the stick directions that a combo or a mapped
// key holds (bits 16-23 of NpadButton: kStickLLeft...). Those push their stick all the way, over the finger's and the
// controller's; g_forced_sticks says which ones it is now (bit 0 the left, bit 1 the right).
std::atomic<int32_t> g_touch_sticks[4] = {};
std::atomic<uint64_t> g_axis_forced{0};
std::atomic<uint32_t> g_forced_sticks{0};
constexpr uint64_t kStickDirs = 0xFFull << 16;

// Ajustes del mando físico, del menú de controles (GameActivity.nativePad): la zona muerta de los sticks (radial), desde
// dónde un gatillo analógico cuenta como ZL / ZR, dónde está el stick derecho, y los combos: un botón (o dos a la vez)
// del mando que pulsa varios de la consola. Los lee el hilo de android_main; los escribe el de la interfaz.
enum RightAxes { kAxesAuto = 0, kAxesZ = 1, kAxesRx = 2 };
struct PadSettings {
    float deadzone = 0.12f, trigger = 0.35f;
    int right_axes = kAxesAuto;
    std::vector<std::pair<uint64_t, uint64_t>> combos;  // (los botones del mando que lo disparan, los que pulsa)
    // Button mapping (the settings menu): a controller key that presses these buttons instead of its usual one.
    // Analog triggers are read as BUTTON_L2 / BUTTON_R2 here and a hat as the DPAD keys, so they can be mapped too.
    std::vector<std::pair<int32_t, uint64_t>> mapping;
};
std::mutex g_pad_mutex;
PadSettings g_pad;

// The buttons a mapped key presses; false if the key keeps its usual meaning
bool mapped_key(int32_t keycode, uint64_t* out) {
    std::lock_guard lock(g_pad_mutex);
    bool any = false;
    uint64_t bits = 0;
    for (const auto& [key, buttons] : g_pad.mapping)
        if (key == keycode) any = true, bits |= buttons;
    *out = bits;
    return any;
}

// The sticks those directions hold (both ways at once: as if neither), and the ones let go back to the finger's or
// the controller's. Under g_publish_mutex.
void force_sticks(uint64_t dirs) {
    uint32_t now = 0;
    for (int s = 0; s < 2; s++) {
        const uint64_t d = dirs >> (16 + 4 * s);  // (left, up, right, down)
        const float x = static_cast<float>((d >> 2) & 1) - static_cast<float>(d & 1);
        const float y = static_cast<float>((d >> 1) & 1) - static_cast<float>((d >> 3) & 1);
        if (x == 0.0f && y == 0.0f) continue;
        const float k = x != 0.0f && y != 0.0f ? 0.70710678f : 1.0f;  // (a diagonal: as far as a stick goes)
        g_input.sticks[2 * s] = to_stick(x * k);
        g_input.sticks[2 * s + 1] = to_stick(y * k);
        now |= 1u << s;
    }
    const uint32_t gone = g_forced_sticks.exchange(now) & ~now, touched = g_touch_sticks_on;
    for (int s = 0; s < 2; s++)
        if (gone & (1u << s))
            for (int k = 2 * s; k < 2 * s + 2; k++)
                g_input.sticks[k] = (touched & (1u << s)) ? g_touch_sticks[k].load() : g_pad_sticks[k].load();
}

std::mutex g_publish_mutex;
void publish() {
    std::lock_guard lock(g_publish_mutex);
    uint64_t pad = g_key_buttons | g_axis_buttons, out = 0;
    {
        std::lock_guard pad_lock(g_pad_mutex);
        // Un combo cambia los botones que lo disparan por los suyos; con dos combos sobre el mismo botón, el de más
        // botones primero (L+R antes que L solo), que el usuario los pone en ese orden en el menú
        for (const auto& [chord, buttons] : g_pad.combos)
            if (chord && (pad & chord) == chord) pad &= ~chord, out |= buttons;
        pad |= out;
    }
    const uint64_t touch = g_touch_buttons;
    g_input.buttons = pad | g_auto_buttons | touch;
    // (a real stick's directions are in pad too, from g_axis_buttons: those don't count, only what was mapped)
    force_sticks((g_key_buttons | g_axis_forced | out | touch) & kStickDirs);
    record_input();
}

// Un botón tocado que se suelta antes de que el juego lo lea: que cuente unos frames (como las teclas)
void latch(uint64_t bits) {
    if (!bits) return;
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    g_input.latched |= bits;
    g_input.latched_until_ns = int64_t{ts.tv_sec} * 1'000'000'000 + ts.tv_nsec + 60'000'000;  // ~4 frames
}

// La zona muerta radial: dentro, quieto; fuera, de 0 a 1 otra vez, para no perder la finura cerca del centro
void dead_zone(float* x, float* y, float zone) {
    const float m = std::hypot(*x, *y);
    if (m <= zone || m <= 0.0f) {
        *x = *y = 0.0f;
        return;
    }
    const float k = std::fmin(1.0f, (m - zone) / (1.0f - zone)) / m;
    *x *= k, *y *= k;
}

void* recorder(void*) {
    const std::string file = g_data + "/grabacion.txt";
    if (FILE* f = fopen(file.c_str(), "w")) fclose(f);
    for (;;) {
        sleep(1);
        std::string chunk;
        {
            std::lock_guard lock(g_rec_mutex);
            chunk.swap(g_rec_buffer);
        }
        if (chunk.empty()) continue;
        if (FILE* f = fopen(file.c_str(), "a")) {
            fwrite(chunk.data(), 1, chunk.size(), f);
            fclose(f);
        }
    }
    return nullptr;
}

void* replayer(void*) {
    struct Event {
        double t;
        unsigned long long buttons;
        int32_t sticks[4];
    };
    std::vector<Event> events;
    if (FILE* f = fopen((g_data + "/grabacion.txt").c_str(), "r")) {
        Event e{};
        while (fscanf(f, "%lf %llx %d %d %d %d", &e.t, &e.buttons, &e.sticks[0], &e.sticks[1], &e.sticks[2], &e.sticks[3]) == 6)
            events.push_back(e);
        fclose(f);
    }
    printf("[entrada] reproducción: %zu eventos (%.0f s)\n", events.size(), events.empty() ? 0.0 : events.back().t);
    for (const Event& e : events) {
        const double wait = e.t - since_boot();
        if (wait > 0) usleep(static_cast<useconds_t>(wait * 1e6));
        if (g_player_took_over) {
            printf("[entrada] reproducción parada: el jugador tocó el mando\n");
            return nullptr;
        }
        for (int k = 0; k < 4; k++) g_input.sticks[k] = e.sticks[k];
        g_auto_buttons = e.buttons;
        publish();
    }
    printf("[entrada] reproducción terminada\n");
    return nullptr;
}

// DEPURACIÓN: con NIER_AUTOJUEGO=<segundo>, desde ese segundo mantiene R (disparo de la unidad de vuelo) y
// mueve el stick izquierdo en zigzag, para que las pruebas lleguen lejos sin que el jugador muera.
void* autoplay(void*) {
    const double from = atof(getenv("NIER_AUTOJUEGO"));
    timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        usleep(50'000);
        timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        const double t = (now.tv_sec - t0.tv_sec) + (now.tv_nsec - t0.tv_nsec) / 1e9;
        if (t < from) continue;
        if (g_player_took_over) return nullptr;
        g_auto_buttons = 1 << 7;  // R
        g_input.sticks[0] = to_stick(0.7f * static_cast<float>(std::sin(t * 1.6)));
        g_input.sticks[1] = to_stick(0.4f * static_cast<float>(std::sin(t * 0.7)));
        publish();
    }
    return nullptr;
}

// DEPURACIÓN: mientras exista <datos>/paseo, el personaje camina en zigzag y la cámara gira despacio (para medir el
// mundo abierto sin el jugador). Al quitar el fichero se sueltan los sticks; tocar el mando físico lo para del todo.
// DEPURACIÓN: <datos>/mando con "lx ly rx ry botones" (sticks de -1 a 1, botones en hex con los bits de NpadButton:
// 1 = A, 2 = B, 0x400 = +…): el mando lo pone ese fichero mientras exista (pruebas sin tocar la consola; un evento de
// entrada de adb cuenta como el jugador y pararía esto).
bool scripted_pad() {
    static const std::string file = g_data + "/mando";
    static bool active = false;
    FILE* f = fopen(file.c_str(), "r");
    if (!f) {
        if (active) {
            active = false;
            for (auto& s : g_input.sticks) s = 0;
            g_auto_buttons = 0;
            publish();
            printf("[entrada] mando por fichero: no\n");
        }
        return false;
    }
    float v[4] = {};
    unsigned long long buttons = 0;
    const int n = fscanf(f, "%f %f %f %f %llx", &v[0], &v[1], &v[2], &v[3], &buttons);
    fclose(f);
    if (!active) printf("[entrada] mando por fichero: sí\n");
    active = true;
    if (n >= 4) {
        g_input.sticks[0] = to_stick(v[0]), g_input.sticks[1] = to_stick(v[1]);
        g_input.sticks[2] = to_stick(v[2]), g_input.sticks[3] = to_stick(v[3]);
    }
    g_auto_buttons = n == 5 ? buttons : 0;
    publish();
    return true;
}

void* walk(void*) {
    const std::string file = g_data + "/paseo";
    bool active = false;
    double t = 0;
    for (;;) {
        usleep(50'000);
        if (g_player_took_over) return nullptr;
        if (scripted_pad()) continue;
        const bool want = access(file.c_str(), F_OK) == 0;
        if (want != active) {
            active = want;
            printf("[entrada] paseo automático: %s\n", active ? "sí" : "no");
            if (!active) {
                for (auto& s : g_input.sticks) s = 0;
                publish();
            }
        }
        if (!active) continue;
        t += 0.05;
        g_input.sticks[0] = to_stick(0.6f * static_cast<float>(std::sin(t * 0.5)));
        g_input.sticks[1] = to_stick(0.9f);                                          // adelante
        g_input.sticks[2] = to_stick(0.35f * static_cast<float>(std::sin(t * 0.2)));  // la cámara barre
        publish();
    }
    return nullptr;
}

// El último toque que se posó en el borde derecho de la pantalla (su hora de Android, en ns; 0 si no hay): la tecla BACK que
// llega poco después es el gesto de "atrás" del sistema hecho desde ese borde.
int64_t g_edge_touch_ns = 0;
constexpr int32_t kEdgePixels = 160;                // lo que Android cuenta como borde, con margen (hasta 48 dp)
constexpr int64_t kEdgeGestureNs = 3'000'000'000;  // de posar el dedo a soltarlo con el gesto hecho

// Un toque de la pantalla para el panel del HUD, en píxeles de la ventana del juego (action: AMOTION_EVENT_ACTION_*)
void touch_point(int32_t action, float x, float y, int64_t time_ns, int32_t width) {
    const uint64_t point = static_cast<uint64_t>(static_cast<uint32_t>(std::lround(y))) << 32 |
                           static_cast<uint32_t>(std::lround(x));
    if (action == AMOTION_EVENT_ACTION_DOWN) {
        g_input.touch_start = point;
        g_input.touch_last = point;
        g_input.touch_state = 1;
        g_input.touch_serial++;  // lo último: quien lo lea ya tiene el toque entero
        // ¿Se posó en el borde derecho? (el gesto de "atrás" del sistema: ver la tecla BACK más abajo)
        g_edge_touch_ns = x >= static_cast<float>(width - kEdgePixels) ? time_ns : 0;
    } else if (action == AMOTION_EVENT_ACTION_MOVE || action == AMOTION_EVENT_ACTION_UP) {
        g_input.touch_last = point;
        if (action == AMOTION_EVENT_ACTION_UP) {
            g_input.touch_state = 0;
            g_edge_touch_ns = 0;  // se levantó como un toque normal: no era el gesto del sistema (ese acaba en CANCEL)
        }
    } else if (action == AMOTION_EVENT_ACTION_CANCEL) {
        g_input.touch_state = 2;
    }
}

void request_settings();
void forget_held_keys();
bool turbo_hotkey(AInputEvent* event);  // (below, with the activity)

int32_t on_input(android_app* app, AInputEvent* event) {
    take_over(event);
    if (AInputEvent_getType(event) == AINPUT_EVENT_TYPE_KEY) {
        if (turbo_hotkey(event)) return 1;
        // El gesto de "atrás" del sistema desde el borde derecho (aparece una flecha): Android se queda con el toque y manda
        // la tecla BACK. No es el botón del juego (antes hacía de "-"): abre o cierra el panel del HUD (nvn/hud.cpp). Se
        // reconoce porque llega poco después de un toque que se posó en ese borde; el BACK de un botón físico o del borde
        // izquierdo sigue siendo "-".
        if (AKeyEvent_getKeyCode(event) == AKEYCODE_BACK) {
            static bool swallow_up = false;
            const int64_t since = AKeyEvent_getEventTime(event) - g_edge_touch_ns;
            if (AKeyEvent_getAction(event) == AKEY_EVENT_ACTION_DOWN && g_edge_touch_ns && since >= 0 && since < kEdgeGestureNs) {
                g_edge_touch_ns = 0;
                swallow_up = true;
                static uint32_t gestures = 0;
                g_input.hud_gesture = static_cast<uint64_t>(g_input.touch_serial.load()) << 32 | ++gestures;
                printf("[entrada] gesto del borde derecho: panel del HUD\n");
                fflush(stdout);
                return 1;
            }
            if (AKeyEvent_getAction(event) == AKEY_EVENT_ACTION_UP && swallow_up) {
                swallow_up = false;
                return 1;
            }
            // Android's own Back (the navigation bar's button, or the swipe from the left edge) always opens the settings
            // menu, as in other emulators, so there's always a way back to it. A controller's Back key (its source is a
            // gamepad's) stays "-". Acts on the release; the press and its repeats are swallowed.
            if ((AInputEvent_getSource(event) & AINPUT_SOURCE_GAMEPAD) != AINPUT_SOURCE_GAMEPAD) {
                if (AKeyEvent_getAction(event) == AKEY_EVENT_ACTION_UP) request_settings();
                return 1;
            }
        }
        // La lectura (por posición o por nombre) solo cuenta para A/B/X/Y: las demás teclas (volumen, atrás, las de otros
        // dispositivos) no preguntan por ella, y así no sueltan los botones de un mando al cambiar la de otro.
        const int32_t keycode = AKeyEvent_getKeyCode(event);
        const bool face = keycode == AKEYCODE_BUTTON_A || keycode == AKEYCODE_BUTTON_B || keycode == AKEYCODE_BUTTON_X ||
                          keycode == AKEYCODE_BUTTON_Y;
        uint64_t bit = 0;
        if (!mapped_key(keycode, &bit))
            bit = button_for(keycode, face && xbox_layout(app->activity, AInputEvent_getDeviceId(event)));
        static int logged = 0;  // DEPURACIÓN: las primeras teclas que llegan (de qué dispositivo)
        if (logged++ < 12)
            printf("[entrada] tecla %d acción %d dispositivo %d fuente %#x -> %#llx (en %p)\n", AKeyEvent_getKeyCode(event),
                   AKeyEvent_getAction(event), AInputEvent_getDeviceId(event), AInputEvent_getSource(event),
                   static_cast<unsigned long long>(bit), static_cast<void*>(&g_input));
        if (!bit) return 0;
        if (AKeyEvent_getAction(event) == AKEY_EVENT_ACTION_DOWN) {
            g_key_buttons |= bit;
            latch(bit);
        }
        else if (AKeyEvent_getAction(event) == AKEY_EVENT_ACTION_UP)
            g_key_buttons &= ~bit;
        publish();
        return 1;  // si no, Android convierte B en "atrás" y cierra la app
    }
    // La pantalla táctil: el toque de un dedo, para el panel del HUD (deslizar de derecha a izquierda: nvn/hud.cpp).
    // Con los controles táctiles los toques los recibe su ventana (GameActivity) y los que no son de un control llegan
    // por nativeTouchPoint; sin ella (tools/apk.sh abre la NativeActivity sola), llegan aquí.
    if (AInputEvent_getType(event) == AINPUT_EVENT_TYPE_MOTION &&
        (AInputEvent_getSource(event) & AINPUT_SOURCE_TOUCHSCREEN) == AINPUT_SOURCE_TOUCHSCREEN) {
        const int32_t width = app->window ? ANativeWindow_getWidth(app->window) : 1920;
        touch_point(AMotionEvent_getAction(event) & AMOTION_EVENT_ACTION_MASK, AMotionEvent_getX(event, 0),
                    AMotionEvent_getY(event, 0), AMotionEvent_getEventTime(event), width);
        return 1;
    }
    if (AInputEvent_getType(event) == AINPUT_EVENT_TYPE_MOTION &&
        (AInputEvent_getSource(event) & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK) {
        auto axis = [&](int32_t a) { return AMotionEvent_getAxisValue(event, a, 0); };
        PadSettings set;
        {
            std::lock_guard lock(g_pad_mutex);
            set.deadzone = g_pad.deadzone, set.trigger = g_pad.trigger, set.right_axes = g_pad.right_axes;
        }
        // Dónde están el stick derecho y los gatillos de este mando. Lo normal en Android: stick en Z/RZ y gatillos en
        // LTRIGGER/RTRIGGER (o BRAKE/GAS). Los mandos genéricos por USB / Bluetooth (DirectInput) suelen traer el stick
        // en RX/RY y los gatillos en Z/RZ, de -1 a 1; algunos, el stick en RX/RY y sin gatillos analógicos.
        PadInfo& pad = pad_info(app->activity, AInputEvent_getDeviceId(event));
        const bool analog_triggers = pad.ltrigger || pad.rtrigger || pad.brake || pad.gas;
        bool right_on_rx = set.right_axes == kAxesRx;
        if (set.right_axes == kAxesAuto) right_on_rx = pad.rx && pad.ry && (!pad.z || !pad.rz || !analog_triggers);
        const bool triggers_on_z = right_on_rx && pad.z && pad.rz && !analog_triggers;
        if (!pad.axes_logged) {
            pad.axes_logged = true;
            printf("[entrada] mando %d \"%s\": stick derecho en %s, gatillos en %s (Z/RZ %s, RX/RY %s, LTRIGGER/RTRIGGER %s, "
                   "BRAKE/GAS %s)\n", AInputEvent_getDeviceId(event), pad.name.c_str(), right_on_rx ? "RX/RY" : "Z/RZ",
                   triggers_on_z ? "Z/RZ" : analog_triggers ? "LTRIGGER/RTRIGGER" : "botones", pad.z && pad.rz ? "sí" : "no",
                   pad.rx && pad.ry ? "sí" : "no", pad.ltrigger || pad.rtrigger ? "sí" : "no", pad.brake || pad.gas ? "sí" : "no");
            fflush(stdout);
        }
        float lx = axis(AMOTION_EVENT_AXIS_X), ly = axis(AMOTION_EVENT_AXIS_Y);
        float rx = axis(right_on_rx ? AMOTION_EVENT_AXIS_RX : AMOTION_EVENT_AXIS_Z);
        float ry = axis(right_on_rx ? AMOTION_EVENT_AXIS_RY : AMOTION_EVENT_AXIS_RZ);
        dead_zone(&lx, &ly, set.deadzone);
        dead_zone(&rx, &ry, set.deadzone);
        g_pad_sticks[0] = to_stick(lx);
        g_pad_sticks[1] = to_stick(-ly);  // en Android abajo es positivo
        g_pad_sticks[2] = to_stick(rx);
        g_pad_sticks[3] = to_stick(-ry);
        const uint32_t touched = g_touch_sticks_on | g_forced_sticks;  // (un stick que lleva un dedo o un combo no se toca desde aquí)
        for (int k = 0; k < 4; k++)
            if (!(touched & (1u << (k / 2)))) g_input.sticks[k] = g_pad_sticks[k].load();
        float hx = axis(AMOTION_EVENT_AXIS_HAT_X), hy = axis(AMOTION_EVENT_AXIS_HAT_Y);
        float lt = std::fmax(axis(AMOTION_EVENT_AXIS_LTRIGGER), axis(AMOTION_EVENT_AXIS_BRAKE));
        float rt = std::fmax(axis(AMOTION_EVENT_AXIS_RTRIGGER), axis(AMOTION_EVENT_AXIS_GAS));
        if (triggers_on_z) {
            const float z = axis(AMOTION_EVENT_AXIS_Z), rz = axis(AMOTION_EVENT_AXIS_RZ);
            lt = std::fmax(lt, pad.z_signed ? (z + 1.0f) * 0.5f : z);
            rt = std::fmax(rt, pad.z_signed ? (rz + 1.0f) * 0.5f : rz);
        }
        uint64_t b = 0;
        // (each one through the button mapping, as the key it stands for)
        auto press = [&](bool on, int32_t key, uint64_t usual) {
            if (!on) return;
            uint64_t bits = 0;
            b |= mapped_key(key, &bits) ? bits : usual;
        };
        press(hx < -0.5f, AKEYCODE_DPAD_LEFT, kLeft);
        press(hx > 0.5f, AKEYCODE_DPAD_RIGHT, kRight);
        press(hy < -0.5f, AKEYCODE_DPAD_UP, kUp);
        press(hy > 0.5f, AKEYCODE_DPAD_DOWN, kDown);
        press(lt > set.trigger, AKEYCODE_BUTTON_L2, kZL);
        press(rt > set.trigger, AKEYCODE_BUTTON_R2, kZR);
        g_axis_forced = b & kStickDirs;  // (stick directions here are a hat or trigger mapped to one)
        if (lx < -0.5f) b |= kStickLLeft;
        if (lx > 0.5f) b |= kStickLRight;
        if (ly < -0.5f) b |= kStickLUp;
        if (ly > 0.5f) b |= kStickLDown;
        if (rx < -0.5f) b |= kStickRLeft;
        if (rx > 0.5f) b |= kStickRRight;
        if (ry < -0.5f) b |= kStickRUp;
        if (ry > 0.5f) b |= kStickRDown;
        g_axis_buttons = b;
        publish();
        return 1;
    }
    return 0;
}

void* game_main(void*) {
    int code = nier_run(g_cfg);
    __android_log_print(ANDROID_LOG_INFO, "NieR", "nier_run terminó: %d", code);
    return nullptr;
}

NnsdkWindow g_window_state;

void on_cmd(android_app* app, int32_t cmd) {
    if (cmd == APP_CMD_INIT_WINDOW && app->window) {
        g_window_state.window = app->window;
        if (!g_cfg.native_window) {  // la primera: arranca el juego
            g_cfg.native_window = app->window;
            g_window_state.serial = g_window_state.done = 1;
            pthread_t thread;
            pthread_create(&thread, nullptr, game_main, nullptr);
            pthread_detach(thread);
        } else {
            g_window_state.serial++;  // al volver de segundo plano: el presentador crea el swapchain en la nueva
        }
    } else if (cmd == APP_CMD_LOST_FOCUS) {
        forget_held_keys();  // (their releases go to the window that took the focus: the settings menu)
    } else if (cmd == APP_CMD_TERM_WINDOW && g_cfg.native_window) {
        // Android destruye la ventana en cuanto volvemos de aquí: el presentador tiene que soltarla antes (como mucho
        // 1,5 s, para no bloquear la app; presenta cada 33 ms).
        g_window_state.window = nullptr;
        const uint32_t serial = ++g_window_state.serial;
        for (int k = 0; k < 150 && g_window_state.done.load() != serial; k++) usleep(10'000);
    }
}

// Atiende a Android hasta que cierra la actividad.
[[noreturn]] void pump(android_app* app) {
    while (!app->destroyRequested) {
        android_poll_source* source = nullptr;
        if (ALooper_pollOnce(-1, nullptr, nullptr, reinterpret_cast<void**>(&source)) >= 0 && source)
            source->process(app, source);
    }
    // Android closed the activity (left in the background, or recreated it). Not exit(): that runs the static
    // destructors under the game's threads, which then abort on destroyed mutexes and the log shows a crash.
    fprintf(stdout, "[android] activity closed by Android: the game ends here\n");
    fflush(stdout);
    if (g_crash_log_drain) g_crash_log_drain();
    _exit(0);
}

}  // namespace

// ---- los controles táctiles, el menú de ajustes y la vibración (android/java: GameActivity, TouchPad, SettingsMenu) ----
// (Las barras del sistema las esconde GameActivity.hideSystemBars, con el mismo interruptor <datos>/con_barras_sistema.)

namespace {

ANativeActivity* g_activity = nullptr;

// Android's Back with the settings as its action: the menu opens on the activity's thread (GameActivity.backToSettings);
// this calls it from a thread of its own, since the input thread of the loader isn't attached to Java.
void* settings_opener(void*) {
    pthread_setname_np(pthread_self(), "Back");
    JNIEnv* env = nullptr;
    JavaVMAttachArgs attach{JNI_VERSION_1_6, "Back", nullptr};
    if (g_activity && g_activity->vm->AttachCurrentThread(&env, &attach) == JNI_OK && env) {
        jclass cls = env->GetObjectClass(g_activity->clazz);
        jmethodID open = cls ? env->GetMethodID(cls, "backToSettings", "()V") : nullptr;
        if (env->ExceptionCheck()) env->ExceptionClear(), open = nullptr;
        if (open) {
            env->CallVoidMethod(g_activity->clazz, open);
            if (env->ExceptionCheck()) env->ExceptionClear();
        }
        g_activity->vm->DetachCurrentThread();
    }
    return nullptr;
}

void request_settings() {
    pthread_t thread;
    if (pthread_create(&thread, nullptr, settings_opener, nullptr) == 0) pthread_detach(thread);
}

// The turbo hotkey's (below): the keys it's set to, the controller keys held now, and the ones it swallowed
std::vector<int32_t> g_hotkey, g_held_keys, g_hotkey_swallowed;
long long g_hotkey_stamp = -1;

// The window lost the focus (the settings menu, another app): the keys held now let go there, so the game would keep
// them pressed. They're let go here instead.
void forget_held_keys() {
    g_key_buttons = 0;
    publish();
    g_held_keys.clear();
}

// Turbo (nnsdk/game_speed.cpp does the rest): on or off, from the touch controls' Turbo button or the hotkey
uint32_t toggle_turbo() {
    const uint32_t on = g_input.turbo.load() ? 0 : 1;
    g_input.turbo.store(on);
    g_input.turbo_serial.fetch_add(1);
    printf("[turbo] %s\n", on ? "on" : "off");
    return on;
}

// The turbo's controller hotkey: turbo_hotkey in mhs3.ini, Android key codes joined by "+", set by the player in
// Settings → Performance (none until then). The press that completes it toggles the turbo instead of reaching the game,
// and the buttons the game sees are let go (as the MH Rise port's MOD UI hotkey).

void read_hotkey() {
    const long long stamp = nnsdk::ini::stamp();
    if (stamp == g_hotkey_stamp) return;
    g_hotkey_stamp = stamp;
    g_hotkey.clear();
    const auto values = nnsdk::ini::read();
    const auto it = values.find("turbo_hotkey");
    if (it == values.end()) return;
    for (const char* p = it->second.c_str(); *p;) {
        char* end = nullptr;
        const long key = strtol(p, &end, 10);
        if (end == p) break;
        if (key > 0) g_hotkey.push_back(static_cast<int32_t>(key));
        p = *end == '+' ? end + 1 : end;
    }
}

bool turbo_hotkey(AInputEvent* event) {
    if (AInputEvent_getDeviceId(event) <= 0) return false;  // (not adb's virtual keys)
    const int32_t key = AKeyEvent_getKeyCode(event), action = AKeyEvent_getAction(event);
    auto erase = [](std::vector<int32_t>& v, int32_t k) {
        const auto it = std::find(v.begin(), v.end(), k);
        if (it == v.end()) return false;
        v.erase(it);
        return true;
    };
    if (action == AKEY_EVENT_ACTION_UP) {
        erase(g_held_keys, key);
        return erase(g_hotkey_swallowed, key);
    }
    if (action != AKEY_EVENT_ACTION_DOWN) return false;
    if (AKeyEvent_getRepeatCount(event) > 0)
        return std::find(g_hotkey_swallowed.begin(), g_hotkey_swallowed.end(), key) != g_hotkey_swallowed.end();
    erase(g_hotkey_swallowed, key);
    if (std::find(g_held_keys.begin(), g_held_keys.end(), key) == g_held_keys.end()) g_held_keys.push_back(key);
    read_hotkey();
    if (g_hotkey.empty() || std::find(g_hotkey.begin(), g_hotkey.end(), key) == g_hotkey.end()) return false;
    for (int32_t k : g_hotkey)
        if (std::find(g_held_keys.begin(), g_held_keys.end(), k) == g_held_keys.end()) return false;
    g_held_keys.clear();
    g_hotkey_swallowed.push_back(key);
    g_key_buttons = 0;
    publish();
    toggle_turbo();
    return true;
}

// --- Vibración ---
// nn::hid deja en g_input.rumble la amplitud que el juego quiere en el motor (0 parado, 1..255) y despierta a este hilo
// por g_input.rumble_serial. Este hilo (enganchado a Java; los del juego no lo están) se la pasa a la actividad
// (GameActivity.rumble, que la reparte entre los motores del mando o el del teléfono con la fuerza que eligió el jugador,
// Rumble.java) al cambiar, y otra vez cada 40 ms mientras sigue puesta: la vibración que arranca la actividad es corta,
// así que si el juego o este hilo se paran, el motor calla solo. En la Switch el valor se queda hasta que el juego manda
// otro; <datos>/sin_vibracion hace que nn::hid deje de pedirla (hid.cpp).
void* rumble_pusher(void*) {
    pthread_setname_np(pthread_self(), "Vibrador");
    JNIEnv* env = nullptr;
    JavaVMAttachArgs attach{JNI_VERSION_1_6, "Vibrador", nullptr};
    if (!g_activity || g_activity->vm->AttachCurrentThread(&env, &attach) != JNI_OK || !env) {
        printf("[vibra] no puedo entrar en la máquina de Java: sin vibración\n");
        return nullptr;
    }
    jclass cls = env->GetObjectClass(g_activity->clazz);
    jmethodID rumble = cls ? env->GetMethodID(cls, "rumble", "(FF)V") : nullptr;
    if (env->ExceptionCheck()) env->ExceptionClear(), rumble = nullptr;
    if (!rumble) {  // (la actividad sin vibración: tools/apk.sh con otra)
        printf("[vibra] la actividad no tiene rumble(float, float): sin vibración\n");
        g_activity->vm->DetachCurrentThread();
        return nullptr;
    }
    printf("[vibra] lista (GameActivity.rumble)\n");
    constexpr int64_t kRenewNs = 40'000'000;
    auto now_ns = [] {
        timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return int64_t{ts.tv_sec} * 1'000'000'000 + ts.tv_nsec;
    };
    uint32_t sent = 0;
    int64_t sent_ns = 0;
    int logged = 0;
    for (;;) {
        // Primero el serial y luego el valor: si nn::hid lo cambia después, el futex ya no encuentra el serial leído y
        // vuelve enseguida.
        const uint32_t serial = g_input.rumble_serial.load();
        const uint32_t want = std::min<uint32_t>(g_input.rumble.load(), 255);
        const int64_t now = now_ns();
        if (want != sent || (want != 0 && now - sent_ns >= kRenewNs)) {
            const float amplitude = static_cast<float>(want) / 255.0f;
            env->CallVoidMethod(g_activity->clazz, rumble, amplitude, amplitude);
            if (env->ExceptionCheck()) env->ExceptionClear();
            if (logged < 16 && want != sent) {
                logged++;
                printf("[vibra] motor a %u/255\n", want);
            }
            sent = want;
            sent_ns = now;
        }
        timespec renew{0, static_cast<long>(kRenewNs)};
        syscall(SYS_futex, reinterpret_cast<uint32_t*>(&g_input.rumble_serial), FUTEX_WAIT_PRIVATE, serial,
                want != 0 ? &renew : nullptr, nullptr, 0);
    }
}

}  // namespace

// Lo que tocan los dedos: los botones de la consola (bits de NpadButton), qué sticks lleva un dedo (bit 0 el izquierdo,
// bit 1 el derecho) y dónde (de -1 a 1, y hacia arriba positivo).
// GPU boost (Settings → Performance → GPU boost, Adreno only; from MH Rise's port): libadrenotools' turbo, a KGSL
// property any app may set, which keeps the GPU at its top clock (thermal limits still apply). GameActivity turns it on
// while the game is in front and off when it goes to the background, so it doesn't drain the battery after.
extern "C" JNIEXPORT void JNICALL Java_io_github_klark231_mhs3port_GameActivity_nativeTurbo(JNIEnv*, jclass, jboolean on) {
    static int state = -1;
    if (state == (on ? 1 : 0)) return;
    state = on ? 1 : 0;
    adrenotools_set_turbo(on);
    printf("[gpu] boost %s\n", on ? "on (top GPU clock)" : "off");
}

// Turbo (the touch controls' Turbo button: on while held, or latched with tap to hold). The state packs on (low 32
// bits) with the serial each change bumps (high 32), for the button to follow the hotkey too.
extern "C" JNIEXPORT void JNICALL Java_io_github_klark231_mhs3port_GameActivity_nativeTurboSet(JNIEnv*, jclass, jboolean on) {
    if ((g_input.turbo.load() != 0) == (on == JNI_TRUE)) return;
    toggle_turbo();
}

extern "C" JNIEXPORT jlong JNICALL Java_io_github_klark231_mhs3port_GameActivity_nativeTurboState(JNIEnv*, jclass) {
    return static_cast<jlong>((static_cast<uint64_t>(g_input.turbo_serial.load()) << 32) | g_input.turbo.load());
}

extern "C" JNIEXPORT void JNICALL Java_io_github_klark231_mhs3port_GameActivity_nativeTouch(JNIEnv*, jclass, jlong buttons,
                                                                                              jint sticks_on, jfloat lx,
                                                                                              jfloat ly, jfloat rx, jfloat ry) {
    const uint64_t now = static_cast<uint64_t>(buttons);
    latch(now & ~g_touch_buttons.exchange(now));
    const uint32_t on = static_cast<uint32_t>(sticks_on) & 3u;
    const uint32_t was = g_touch_sticks_on.exchange(on);
    const float v[4] = {lx, ly, rx, ry};
    const uint32_t forced = g_forced_sticks;  // (one a combo holds stays the combo's until it lets go)
    for (int k = 0; k < 4; k++) {
        g_touch_sticks[k] = to_stick(v[k]);
        if (forced & (1u << (k / 2))) continue;
        if (on & (1u << (k / 2))) g_input.sticks[k] = g_touch_sticks[k].load();
        else if (was & (1u << (k / 2))) g_input.sticks[k] = g_pad_sticks[k].load();  // (soltado: vuelve el del mando)
    }
    publish();
}

// Un toque que no es de ningún control, para el panel del HUD: en píxeles de la vista, que mide view_w x view_h
extern "C" JNIEXPORT void JNICALL Java_io_github_klark231_mhs3port_GameActivity_nativeTouchPoint(
    JNIEnv*, jclass, jint action, jfloat x, jfloat y, jlong time_ns, jint view_w, jint view_h) {
    ANativeWindow* window = static_cast<ANativeWindow*>(g_window_state.window.load());
    const int32_t w = window ? ANativeWindow_getWidth(window) : view_w, h = window ? ANativeWindow_getHeight(window) : view_h;
    const float sx = view_w > 0 ? static_cast<float>(w) / static_cast<float>(view_w) : 1.0f;
    const float sy = view_h > 0 ? static_cast<float>(h) / static_cast<float>(view_h) : 1.0f;
    touch_point(action, x * sx, y * sy, time_ns, w);
}

// Los ajustes del mando físico. combos: pares (botones del mando que lo disparan, botones que pulsa)
extern "C" JNIEXPORT void JNICALL Java_io_github_klark231_mhs3port_GameActivity_nativePad(JNIEnv* env, jclass, jfloat deadzone,
                                                                                            jfloat trigger, jint right_axes,
                                                                                            jlongArray combos,
                                                                                            jlongArray mapping) {
    PadSettings set;
    set.deadzone = std::fmin(0.6f, std::fmax(0.0f, deadzone));
    set.trigger = std::fmin(0.95f, std::fmax(0.05f, trigger));
    set.right_axes = right_axes >= kAxesAuto && right_axes <= kAxesRx ? right_axes : kAxesAuto;
    if (combos) {
        const jsize n = env->GetArrayLength(combos);
        if (jlong* p = env->GetLongArrayElements(combos, nullptr)) {
            for (jsize k = 0; k + 1 < n; k += 2)
                if (p[k] && p[k + 1]) set.combos.emplace_back(static_cast<uint64_t>(p[k]), static_cast<uint64_t>(p[k + 1]));
            env->ReleaseLongArrayElements(combos, p, JNI_ABORT);
        }
    }
    if (mapping) {
        const jsize n = env->GetArrayLength(mapping);
        if (jlong* p = env->GetLongArrayElements(mapping, nullptr)) {
            for (jsize k = 0; k + 1 < n; k += 2)
                if (p[k] && p[k + 1]) set.mapping.emplace_back(static_cast<int32_t>(p[k]), static_cast<uint64_t>(p[k + 1]));
            env->ReleaseLongArrayElements(mapping, p, JNI_ABORT);
        }
    }
    {
        std::lock_guard lock(g_pad_mutex);
        g_pad = std::move(set);
        printf("[entrada] mando: zona muerta %.0f %%, gatillos desde %.0f %%, stick derecho %s, %zu combo(s)\n",
               g_pad.deadzone * 100.0f, g_pad.trigger * 100.0f,
               g_pad.right_axes == kAxesZ ? "en Z/RZ" : g_pad.right_axes == kAxesRx ? "en RX/RY" : "según el mando",
               g_pad.combos.size());
        for (const auto& [key, buttons] : g_pad.mapping)
            printf("[input] controller key %d mapped to %#llx\n", key, static_cast<unsigned long long>(buttons));
    }
    g_key_buttons = 0;  // (a key held while its mapping changed would stay pressed)
    publish();
}

void android_main(android_app* app) {
    g_activity = app->activity;
    if (FILE* f = fopen((std::string(app->activity->internalDataPath) + "/carpeta.txt").c_str(), "r")) {
        char line[4096] = {};
        if (fgets(line, sizeof line, f)) g_data.assign(line, strcspn(line, "\r\n"));
        fclose(f);
    }
    if (g_data.empty()) {
        __android_log_print(ANDROID_LOG_ERROR, "NieR", "sin carpeta del juego: abre la app desde su icono");
        ANativeActivity_finish(app->activity);
        pump(app);
    }
    setenv("NIER_DATA", g_data.c_str(), 1);
    setenv("NIER_INTERNO", app->activity->internalDataPath, 1);
    // The phone's shape, for Display → Aspect ratio → Stretch to screen (loader/game_window.cpp): the screen in dp
    // from the configuration (the window may not be there yet)
    if (app->config) {
        char pantalla[32];
        snprintf(pantalla, sizeof pantalla, "%d %d", AConfiguration_getScreenWidthDp(app->config),
                 AConfiguration_getScreenHeightDp(app->config));
        setenv("NIER_PANTALLA", pantalla, 1);
    }  // files/ de la app: los drivers de GPU (nvn/driver.h)
    // Para el teclado de nnsdk (teclado_android.cpp): la VM y la actividad, que es una referencia global mientras vive.
    char puntero[32];
    snprintf(puntero, sizeof puntero, "%p", static_cast<void*>(app->activity->vm));
    setenv("NIER_JAVA_VM", puntero, 1);
    snprintf(puntero, sizeof puntero, "%p", static_cast<void*>(app->activity->clazz));
    setenv("NIER_ACTIVIDAD", puntero, 1);
    setenv("NIER_SETUP", "1", 1);  // la carpeta sale de la pantalla de inicio: el panel del HUD ofrece cambiarla
    setenv("NIER_TV_MODE", "1", 1);  // este port tiene modo TV (nnsdk::tv_mode): el panel del HUD lo ofrece
    setenv("NIER_TRAZA_DESDE", "94", 1);  // DEPURACIÓN: también vuelca los shaders de los draws trazados desde aquí
    setenv("NIER_VOLCAR_TRAS", "", 1);  // DEPURACIÓN: RT tras esos draws
    setenv("NIER_VOLCAR_TAM", "", 1);  // DEPURACIÓN: RT tras los draws a ese tamaño
    setenv("NIER_AUTOJUEGO", "", 1);  // DEPURACIÓN: "150": disparo y zigzag automáticos desde el segundo 150
    setenv("NIER_TEX_SUST", "", 1);  // DEPURACIÓN
    setenv("NIER_VOLCAR_TEX", "", 1);  // DEPURACIÓN
    setenv("NIER_TRAZA_LIGERA", "1", 1);
    setenv("NIER_SONDA_MEMORIA", "", 1);  // DEPURACIÓN: "1": mide los límites del driver al arrancar  // DEPURACIÓN: trazas sin volcar render targets ni shaders
    std::string log = g_data + "/log.txt";
    // Los logs de las sesiones anteriores se guardan (log_1.txt la última, hasta log_5.txt): quien juega por su cuenta
    // vuelve a abrir el juego y el log de la partida que tuvo un problema no se pierde. Si rename falla, como antes.
    for (int k = 5; k > 1; k--)
        rename((g_data + "/log_" + std::to_string(k - 1) + ".txt").c_str(),
               (g_data + "/log_" + std::to_string(k) + ".txt").c_str());
    rename(log.c_str(), (g_data + "/log_1.txt").c_str());
    if (freopen(log.c_str(), "w", stdout)) {
        // Por bloques: línea a línea, cada printf era una escritura en la SD. <datos>/registro o <datos>/log_lineas: línea
        // a línea (para leerlo en vivo, y lo último no se pierde si el proceso se cae).
        static char buffer[1 << 16];
        const bool verbose = nnsdk::ini::on("registro") ||
                             nnsdk::ini::on("log_lineas");
        setvbuf(stdout, verbose ? nullptr : buffer, verbose ? _IOLBF : _IOFBF, verbose ? 0 : sizeof buffer);
        const bool direct = nnsdk::ini::on("log_directo");
        const bool piped = !direct && start_log_pipe();
        dup2(fileno(stdout), STDERR_FILENO);
        __android_log_print(ANDROID_LOG_INFO, "NieR", "log en %s (%s)", log.c_str(), piped ? "por tubería" : "directo");
    } else {
        __android_log_print(ANDROID_LOG_ERROR, "NieR", "no puedo escribir %s: ¿falta el permiso de archivos?",
                            log.c_str());
    }
    // Why the last run ended, as Android recorded it (GameActivity writes it before the game starts)
    if (FILE* f = fopen((g_data + "/last_exit.txt").c_str(), "r")) {
        char line[512];
        while (fgets(line, sizeof line, f)) printf("[android] %s", line);
        fclose(f);
        unlink((g_data + "/last_exit.txt").c_str());
    }
    g_cfg.exefs = rutas::get().exefs;
    g_cfg.nnsdk = "libnnsdk.so";
    // DEPURACIÓN: el vigilante interrumpe el hilo del juego cada 15 s para volcar su pila (un tirón y más de 100 líneas en
    // la SD cada vez): solo con <datos>/registro.
    g_cfg.watchdog_seconds = nnsdk::ini::on("registro") ? 15 : 0;
    g_cfg.input = &g_input;
    g_cfg.window_state = &g_window_state;
    if (const char* a = getenv("NIER_AUTOJUEGO"); a && *a) {
        pthread_t thread;
        pthread_create(&thread, nullptr, autoplay, nullptr);
        pthread_detach(thread);
    }
    g_recording = nnsdk::ini::on("grabar");
    g_replaying = nnsdk::ini::on("reproducir");
    if (g_recording && !g_replaying) {
        pthread_t thread;
        pthread_create(&thread, nullptr, recorder, nullptr);
        pthread_detach(thread);
        printf("[entrada] grabando el mando en <datos>/grabacion.txt\n");
    }
    if (g_replaying) {
        pthread_t thread;
        pthread_create(&thread, nullptr, replayer, nullptr);
        pthread_detach(thread);
    }
    {
        pthread_t thread;
        pthread_create(&thread, nullptr, walk, nullptr);
        pthread_detach(thread);
    }
    // <datos>/sin_vibracion al abrir el juego: el hilo de la vibración ni se crea (nn::hid mira el mismo fichero en vivo
    // para dejar de pedir vibración).
    if (nnsdk::ini::on("sin_vibracion")) {
        printf("[vibra] <datos>/sin_vibracion: sin vibración\n");
    } else {
        pthread_t thread;
        if (pthread_create(&thread, nullptr, rumble_pusher, nullptr) == 0) pthread_detach(thread);
    }

    // Como cualquier juego: la pantalla no se apaga mientras corre.
    ANativeActivity_setWindowFlags(app->activity, AWINDOW_FLAG_KEEP_SCREEN_ON, 0);
    app->onAppCmd = on_cmd;
    app->onInputEvent = on_input;
    pump(app);
}
