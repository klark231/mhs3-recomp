#pragma once
// Lo que el loader le pasa a libnnsdk.so antes de arrancar el juego.

#include <stddef.h>
#include <stdint.h>

#include <atomic>

// Mando de la Flip, ya en términos de la Switch: lo escribe el loader con los eventos de Android y lo
// lee nn::hid (modo portátil).
struct NnsdkInput {
    std::atomic<uint64_t> buttons{0};  // bits de nn::hid::NpadButton (A 0, B 1, X 2, Y 3 …)
    std::atomic<int32_t> sticks[4] = {};  // izquierdo x, y; derecho x, y; -32767..32767, y positivo arriba
    // Pulsaciones recientes: siguen contando hasta latched_until_ns (CLOCK_MONOTONIC) aunque ya se hayan
    // soltado, para que un toque más corto que un frame no se pierda entre dos lecturas del juego.
    std::atomic<uint64_t> latched{0};
    std::atomic<int64_t> latched_until_ns{0};
    // Botones que el juego no ve hasta que se suelten: los que estaban pulsados al abrirse o cerrarse el cuadro de texto
    // (teclado_android.cpp). Si no, la A con que se aceptó el nombre (o la que abrió el cuadro) le llegaba al juego como
    // una pulsación nueva y volvía a abrir el teclado, una y otra vez. nn::hid quita de aquí cada uno al soltarse.
    std::atomic<uint64_t> suppressed{0};
    // En el otro sentido: la vibración que pide el juego (nn::hid::SendVibrationValue), ya reducida al único motor de
    // la consola (0 parado, 1..255 la amplitud del vibrador de Android). La escribe nn::hid y la aplica el loader, que
    // es quien tiene la actividad de Java (el vibrador no tiene API nativa). rumble_serial sube con cada cambio: el
    // hilo del loader duerme en él con futex.
    std::atomic<uint32_t> rumble{0};
    std::atomic<uint32_t> rumble_serial{0};
    // La pantalla táctil, para el panel del HUD (nvn/hud.cpp): el último toque de un dedo. Dónde se posó y por dónde va
    // (o dónde se levantó), en píxeles de la ventana: x en los 32 bits bajos, y en los altos. touch_state: 1 posado,
    // 0 levantado, 2 cancelado. touch_serial sube al posarse cada toque nuevo, después de escribir lo demás.
    std::atomic<uint64_t> touch_start{0}, touch_last{0};
    std::atomic<uint32_t> touch_state{0}, touch_serial{0};
    // El gesto de "atrás" del sistema desde el borde derecho de la pantalla (Android se queda con el toque y a la app le
    // llega la tecla BACK): abre o cierra el panel del HUD. En los 32 bits altos, el touch_serial del toque que lo hizo; en
    // los bajos, una cuenta que sube con cada gesto.
    std::atomic<uint64_t> hud_gesture{0};
    // Turbo (nnsdk/game_speed.cpp): 1 while on, toggled by the touch controls' Turbo button (the loader, from Java) and by
    // the controller hotkey the player set (the loader); turbo_serial goes up with each toggle, so Java can follow.
    std::atomic<uint32_t> turbo{0};
    std::atomic<uint32_t> turbo_serial{0};
};

// La ventana de Android: se destruye al irse la app a segundo plano (o al apagar la pantalla) y llega otra al volver.
// La escribe el loader (APP_CMD_TERM_WINDOW / INIT_WINDOW, serial + 1 en cada cambio); el presentador (window.cpp)
// deja de usar la vieja, crea la superficie y el swapchain en la nueva y apunta en done el serial que ya atendió.
struct NnsdkWindow {
    std::atomic<void*> window{nullptr};
    std::atomic<uint32_t> serial{0}, done{0};
};

struct NnsdkHost {
    // El juego exporta su propio allocator: lo que libnnsdk le devuelva y él libere va por aquí.
    void* (*game_malloc)(size_t);
    void (*game_free)(void*);
    void* (*game_new)(size_t);    // operator new del juego (_Znwm)
    void (*game_delete)(void*);   // operator delete del juego (_ZdlPv)
    void* (*game_aligned_alloc)(size_t, size_t);  // aligned_alloc del juego (puede faltar)
    // Se llama al principio de cada hilo que crea nn::os.
    void (*thread_start)();
    // La plantilla del TLS del juego (thread_local), de __nnmusl_init_dso: ver loader/tls.h.
    void (*tls_template)(const void* image, size_t image_size, size_t total_size, size_t align);
    // Stub con nombre que registra sus llamadas y devuelve ret (funciones NVN sin implementar).
    void* (*make_stub)(const char* name, uint64_t ret);
    // ANativeWindow* de la APK; nullptr si se corre desde la terminal.
    void* native_window;
    // Estado del mando (nullptr en la terminal: no hay mando conectado).
    NnsdkInput* input;
    // La ventana actual (nullptr en la terminal: la de native_window no cambia).
    NnsdkWindow* window_state;
    // DEPURACIÓN: el próximo acceso a la página de addr se registra (pc, lr, backtrace) y se deja pasar.
    void (*watch_writes)(uint64_t addr);
    // Dónde quedó main (base y tamaño): para leer y tocar datos del juego por su offset (ver window.cpp, MaxFps).
    const uint8_t* main_base;
    size_t main_size;
    // nn::ro: carga un NRO desde su imagen (relocado contra main y libnnsdk, con sus constructores corridos) y
    // busca sus exports. nullptr / 0 si falla.
    void* (*load_nro)(const void* image, size_t size);
    uint64_t (*nro_symbol)(const void* module, const char* name);
    // For the cheats (cheats.cpp): main's code segment (what's executable, from main_base) and its build ID, the first
    // 32 bytes of the NSO header's module ID (cheat files are named after the first 8, in hex)
    size_t main_text_size;
    uint8_t main_build_id[32];
    // From main.npdm (loader/run.cpp, read_npdm): the program ID (04… on a Switch 2 game), the system resource the
    // process asks for (VammManager's page tables: os.cpp, os_memory.cpp) and the application pool the console gives
    // the game (4 GB console: 3285 MB; Switch 2: 9 GB; mhs3.ini app_pool_mb overrides it), with what its modules take
    // of it (main, sdk and the subsdks, as mapped).
    uint64_t program_id;
    size_t system_resource_size;
    size_t app_pool_size;
    size_t program_size;
};

extern "C" void nnsdk_attach(const NnsdkHost* host);
