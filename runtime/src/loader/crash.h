#pragma once
#include <stdint.h>
// Si el juego se cae: registros, dirección traducida a main+offset, últimos stubs y backtrace.

void install_crash_handler();

// sigaltstack es por hilo: cada hilo del juego lo llama al arrancar.
void install_thread_altstack();

// DEPURACIÓN: protege la página de addr; el primer acceso (lectura o escritura) se registra y se deja pasar.
void watch_writes(uint64_t addr);

// PROBE: for `seconds`, every instruction that reads or writes [lo, hi) (up to 4 ranges, by protecting their pages and
// re-protecting them every millisecond) is logged once, with its caller, as "[read probe]". `what` names the range.
void watch_reads(uint64_t lo, uint64_t hi, const char* what, int seconds);

// Lo llama el manejador antes de salir tras un crash, si no es nulo (async-signal-safe): android_main lo usa para
// pasar al fichero lo que quede en la tubería del log.
extern void (*g_crash_log_drain)();
