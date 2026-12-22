#pragma once
// Contador de FPS arriba a la izquierda: solo el número de frames en pantalla por segundo (con los generados de
// LSFG), pequeño y en color (verde a su ritmo, amarillo corto, rojo mal). With any of the overlay's other lines on
// (all are, unless the files no_hud_frametime, no_hud_cpu, no_hud_gpu, no_hud_ram, no_hud_heat, no_hud_shaders are in the data
// folder; live) it becomes a small box: the
// FPS and, one line each, frame time and 1 % low, the game's CPU use, the GPU's (where the phone lets apps read it),
// memory and pipelines being built. Lo dibuja la CPU en un buffer pequeño que se
// copia tal cual sobre la imagen del swapchain, después del escalado del frame. <datos>/sin_fps lo oculta en vivo. Position, size, layout and opacity: hud_pos, hud_size,
// hud_horizontal, hud_opacity in <datos>/mhs3.ini (Settings → Display).
// (The old in-game side panel is gone: the FPS counter and frame generation switches live in the app's Settings.)

#include <cstdint>

#include "nnsdk/nvn/vk.h"

namespace nvn::hud {

// window.cpp: se presentó un frame real (en el ritmo del juego, steady_clock en ns).
void real_frame(int64_t now_ns);
// lsfg/framegen.cpp: se presentó un frame generado.
void generated_frame();
// executor.cpp: a pipeline went to the background threads to be built, or came back from them (the overlay's
// "shaders building" line).
void shader_queued();
void shader_done();
// The shader pack's warm-up (program.cpp): how many of how many are done; done < 0 when it isn't running
void warmup_progress(int done, int total);
// Copia el HUD sobre la imagen del swapchain, que está en TRANSFER_DST_OPTIMAL (entre el blit y la barrera a
// PRESENT_SRC). format es el del swapchain: solo se dibuja si es RGBA8 o BGRA8.
void record(VkCommandBuffer cmd, VkImage image, VkExtent2D extent, VkFormat format);
// window.cpp: los usos con los que se creó el swapchain (nada que hacer ya: era para la captura del panel lateral).
inline void swapchain_usage(uint32_t) {}

}  // namespace nvn::hud
