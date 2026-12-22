// nvnWindow*: la ventana NVN es un swapchain de Vulkan sobre la ventana de la APK. Las texturas
// de la ventana del juego (1280x720) son nuestras; al presentar se copian a la imagen del swapchain.
// Primer paso: se presenta el último ClearColor que el juego hizo sobre la textura.

#include <android/native_window.h>
#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "nnsdk/nvn/census.h"
#include "nnsdk/nvn/commands.h"
#include "nnsdk/nvn/driver.h"
#include "nnsdk/nvn/flags.h"
#include "nnsdk/nvn/hud.h"
#include "nnsdk/nvn/lsfg/framegen.h"
#include "nnsdk/nvn/nvn.h"
#include "nnsdk/nvn/objects.h"
#include "nnsdk/runtime.h"

namespace {

// NVNwindowBuilder: 64 bytes opacos; guardamos aquí lo que se pone, para los getters.
struct WindowBuilder {
    void* device;
    void* native_window;
    int present_interval;
    int texture_count;
    void* const* textures;
    int num_active;  // SetNumActiveTextures (0: todas)
};
static_assert(sizeof(WindowBuilder) <= 64);

// Varios juegos de command buffer, fence y semáforos: con uno, presentar el frame N esperaba a que la GPU
// acabara el N-1 (CPU y GPU por turnos: la GPU al 66 % y 22 fps en la fábrica).
constexpr int kPresentSlots = 3;
struct PresentSlot {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE, rendered = VK_NULL_HANDLE;
    VkFence done = VK_NULL_HANDLE;
};
struct Presenter {
    VkCommandPool pool = VK_NULL_HANDLE;
    PresentSlot slots[kPresentSlots];
    int next = 0;
};

Presenter g_presenter;
// Un present cada vez (g_presenter, su pool y el ritmo). No es el del ejecutor: esperar al fence de hace
// kPresentSlots frames o a una imagen del swapchain no para a los hilos del juego ni a una reproducción.
std::mutex g_present_mutex;

// vkQueuePresentKHR fuera del hilo de la cola (NvnSubmit). En el Adreno la llamada no vuelve hasta que la GPU ha terminado
// lo que tiene delante (Castlevania: 6 ms de cada frame, con 11 de reproducción: 17,5 ms por frame, 57 fps). Este hilo
// espera al fence del blit (sin el cerrojo de la VkQueue) y presenta, mientras NvnSubmit reproduce el frame siguiente.
// Nunca hay más de una pendiente y nunca se adquiere otra imagen con una pendiente: present() espera a la anterior (drain)
// antes de tocar el swapchain, así que el swapchain y los juegos de present (PresentSlot) se usan igual que en línea.
// <datos>/presentar_en_cola (en vivo): como antes, en el hilo de la cola.
class PresentThread {
public:
    void push(VkSwapchainKHR swapchain, uint32_t image, VkSemaphore rendered, VkFence done) {
        std::unique_lock lock(m_);
        if (!started_) {
            started_ = true;
            std::thread([this] { loop(); }).detach();
        }
        done_cv_.wait(lock, [&] { return !pending_; });
        job_ = {swapchain, image, rendered, done};
        pending_ = true;
        cv_.notify_one();
    }
    // Espera a que la presentación pendiente (si la hay) haya salido. Devuelve lo esperado en ns.
    int64_t drain() {
        std::unique_lock lock(m_);
        if (!pending_) return 0;
        const auto t0 = std::chrono::steady_clock::now();
        done_cv_.wait(lock, [&] { return !pending_; });
        return (std::chrono::steady_clock::now() - t0).count();
    }
    // DEPURACIÓN (diag_syncs): lo que pasó esperando al fence y dentro de vkQueuePresentKHR desde la última consulta, en ns.
    void take_stats(int64_t* fence_ns, int64_t* present_ns) {
        std::lock_guard lock(m_);
        *fence_ns = fence_ns_, *present_ns = present_ns_;
        fence_ns_ = present_ns_ = 0;
    }

private:
    struct Job {
        VkSwapchainKHR swapchain;
        uint32_t image;
        VkSemaphore rendered;
        VkFence done;
    };
    void loop() {
        pthread_setname_np(pthread_self(), "NvnPresent");
        std::unique_lock lock(m_);
        for (;;) {
            cv_.wait(lock, [&] { return pending_; });
            const Job job = job_;
            lock.unlock();
            nvn::VkContext* c = nvn::vk();
            const auto t0 = std::chrono::steady_clock::now();
            vkWaitForFences(c->device, 1, &job.done, VK_TRUE, UINT64_MAX);
            const auto t1 = std::chrono::steady_clock::now();
            VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
            pi.waitSemaphoreCount = 1;
            pi.pWaitSemaphores = &job.rendered;
            pi.swapchainCount = 1;
            pi.pSwapchains = &job.swapchain;
            pi.pImageIndices = &job.image;
            {
                std::lock_guard queue_lock(nvn::vk_queue_mutex());
                vkQueuePresentKHR(c->queue, &pi);
            }
            nnsdk::frame_presented();
            const auto t2 = std::chrono::steady_clock::now();
            lock.lock();
            fence_ns_ += (t1 - t0).count();
            present_ns_ += (t2 - t1).count();
            pending_ = false;
            done_cv_.notify_all();
        }
    }
    std::mutex m_;
    std::condition_variable cv_, done_cv_;
    Job job_{};
    bool pending_ = false, started_ = false;
    int64_t fence_ns_ = 0, present_ns_ = 0;
};
PresentThread g_present_thread;

bool create_swapchain(nvn::Window& w) {
    nvn::VkContext* c = nvn::vk();
    if (!c) return false;
    VkAndroidSurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
    sci.window = static_cast<ANativeWindow*>(w.native_window);
    if (VkResult r = vkCreateAndroidSurfaceKHR(c->instance, &sci, nullptr, &w.surface); r != VK_SUCCESS) {
        NVN_LOG("vkCreateAndroidSurfaceKHR: %s\n", nvn::vk_result_name(r));
        return false;
    }
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(c->gpu, w.surface, &caps);
    uint32_t count = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(c->gpu, w.surface, &count, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(count);
    vkGetPhysicalDeviceSurfaceFormatsKHR(c->gpu, w.surface, &count, formats.data());
    VkSurfaceFormatKHR format = formats[0];
    for (const VkSurfaceFormatKHR& f : formats)
        if (f.format == VK_FORMAT_R8G8B8A8_UNORM) format = f;

    // La pantalla de la Flip es vertical de fábrica (1080x1920) y Android la usa girada: el surface
    // da el tamaño ya en horizontal (1920x1080) con una rotación de 90°. Pretransformar obligaría a
    // dibujar girado (el blit no puede), así que se pide sin transformar y la gira el compositor.
    w.extent = caps.currentExtent;
    VkSurfaceTransformFlagBitsKHR transform = caps.currentTransform;
    if (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    NVN_LOG("swapchain %ux%u (transformación actual 0x%x, usada 0x%x)\n", w.extent.width, w.extent.height,
            caps.currentTransform, transform);
    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = w.surface;
    info.minImageCount = std::max(nvn::lsfg::swapchain_images(caps), caps.minImageCount);  // 4 con LSFG posible
    info.imageFormat = format.format;
    w.format = format.format;
    info.imageColorSpace = format.colorSpace;
    info.imageExtent = w.extent;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    // También origen de copias si el surface lo deja: el reporte del panel copia el frame (hud.cpp).
    info.imageUsage |= caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    nvn::hud::swapchain_usage(info.imageUsage);
    info.preTransform = transform;
    info.compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & info.compositeAlpha)) info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    info.clipped = VK_TRUE;
    if (VkResult r = vkCreateSwapchainKHR(c->device, &info, nullptr, &w.swapchain); r != VK_SUCCESS) {
        NVN_LOG("vkCreateSwapchainKHR: %s\n", nvn::vk_result_name(r));
        return false;
    }
    vkGetSwapchainImagesKHR(c->device, w.swapchain, &count, nullptr);
    w.images.resize(count);
    vkGetSwapchainImagesKHR(c->device, w.swapchain, &count, w.images.data());

    if (!g_presenter.pool) {
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = c->queue_family;
        vkCreateCommandPool(c->device, &pci, nullptr, &g_presenter.pool);
        for (PresentSlot& slot : g_presenter.slots) {
            VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            ai.commandPool = g_presenter.pool;
            ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            ai.commandBufferCount = 1;
            vkAllocateCommandBuffers(c->device, &ai, &slot.cmd);
            VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            vkCreateSemaphore(c->device, &si, nullptr, &slot.acquired);
            vkCreateSemaphore(c->device, &si, nullptr, &slot.rendered);
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            vkCreateFence(c->device, &fi, nullptr, &slot.done);
        }
    }
    NVN_LOG("swapchain %ux%u, %u imágenes, formato %d\n", w.extent.width, w.extent.height, count, format.format);
    return true;
}

// --- Detector de destellos (DEPURACIÓN) ---
// <datos>/captura_destello (en vivo): el fuego del Aknosom salía como un disco amarillo plano que tapaba media pantalla
// durante ~0,5 s (5-11), demasiado poco para pedir la traza a mano. Cada frame se copian 16x9 texels de la textura de la
// ventana (dentro de su recorte) a un buffer de la CPU; al volver a ese juego de present (kPresentSlots frames después, con
// su fence ya esperado) se miran: con un sexto o más de amarillo saturado se pide la traza completa del frame siguiente
// (request_trace). Como mucho una cada 20 s y 4 por partida.
// Detector de barras (<datos>/captura_barras, en vivo; Xenoblade 3): en los primeros frames tras algunos cortes de la intro
// media pantalla sale en franjas verticales negras o más oscuras, 4 de cada 8 teselas de las 48 de su desenfoque (unos 8
// frames: imposible pedir la traza a mano). Las muestras van una por tesela (48 columnas); si en bastantes filas los 12
// bloques de 4 columnas alternan claro/oscuro con la misma fase, se pide la traza completa del frame siguiente.
constexpr int kProbeW = 48, kProbeH = 18;
struct FlashProbe {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    const uint8_t* mapped = nullptr;
    bool pending = false;
    VkFormat format = VK_FORMAT_UNDEFINED;
};
FlashProbe g_probes[kPresentSlots];

uint32_t texel_bytes(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return 4;
        case VK_FORMAT_R16G16B16A16_SFLOAT: return 8;
        default: return 0;
    }
}

float half_to_float(uint16_t h) {
    const uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 0x1f, man = h & 0x3ff;
    if (exp == 0) return (sign ? -1.0f : 1.0f) * man / 16777216.0f;
    if (exp == 31) return 65504.0f;
    return (sign ? -1.0f : 1.0f) * std::ldexp(1.0f + man / 1024.0f, static_cast<int>(exp) - 15);
}

bool make_probe(FlashProbe& p) {
    nvn::VkContext* c = nvn::vk();
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = kProbeW * kProbeH * 8;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(c->device, &bi, nullptr, &p.buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(c->device, p.buffer, &req);
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = UINT32_MAX;
    for (uint32_t k = 0; k < c->memory.memoryTypeCount && type == UINT32_MAX; k++)
        if ((req.memoryTypeBits >> k & 1) && (c->memory.memoryTypes[k].propertyFlags & want) == want) type = k;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    void* mapped = nullptr;
    if (type == UINT32_MAX || vkAllocateMemory(c->device, &ai, nullptr, &p.memory) != VK_SUCCESS ||
        vkBindBufferMemory(c->device, p.buffer, p.memory, 0) != VK_SUCCESS ||
        vkMapMemory(c->device, p.memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) {
        if (p.memory) vkFreeMemory(c->device, p.memory, nullptr);
        vkDestroyBuffer(c->device, p.buffer, nullptr);
        p = {};
        return false;
    }
    p.mapped = static_cast<const uint8_t*>(mapped);
    return true;
}

// Tras esperar el fence del juego de present: lo que copió hace kPresentSlots frames.
void check_probe(FlashProbe& p) {
    if (!p.pending) return;
    p.pending = false;
    const uint32_t bytes = texel_bytes(p.format);
    // Umbrales (en vivo, <datos>/destello_umbral: "R G Bmáx R-B sextos"): un destello cálido y muy claro. Los primeros
    // (230 190 200 40 y un sexto) no saltaron con uno casi blanco del 5-11; por defecto ahora 220 180 235 20.
    struct Thresholds {
        float r = 220, g = 180, b = 235, rb = 20;
        int sixths = 1;
    };
    static Thresholds t;
    static auto read_at = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    if (std::chrono::steady_clock::now() - read_at > std::chrono::seconds(5)) {
        read_at = std::chrono::steady_clock::now();
        const char* data = getenv("NIER_DATA");
        if (FILE* f = fopen((std::string(data ? data : ".") + "/destello_umbral").c_str(), "r")) {
            Thresholds n;
            if (fscanf(f, "%f %f %f %f %d", &n.r, &n.g, &n.b, &n.rb, &n.sixths) == 5) t = n;
            fclose(f);
        }
    }
    int yellow = 0;
    static float lum[kProbeW * kProbeH];
    for (int k = 0; k < kProbeW * kProbeH; k++) {
        const uint8_t* q = p.mapped + k * bytes;
        float r = 0, g = 0, b = 0;
        switch (p.format) {
            case VK_FORMAT_B8G8R8A8_UNORM:
            case VK_FORMAT_B8G8R8A8_SRGB: r = q[2], g = q[1], b = q[0]; break;
            case VK_FORMAT_A2B10G10R10_UNORM_PACK32: {
                uint32_t v;
                memcpy(&v, q, 4);
                r = (v & 0x3ff) / 4.0f, g = (v >> 10 & 0x3ff) / 4.0f, b = (v >> 20 & 0x3ff) / 4.0f;
                break;
            }
            case VK_FORMAT_R16G16B16A16_SFLOAT: {
                uint16_t h[3];
                memcpy(h, q, 6);
                r = std::min(half_to_float(h[0]), 1.0f) * 255, g = std::min(half_to_float(h[1]), 1.0f) * 255,
                b = std::min(half_to_float(h[2]), 1.0f) * 255;
                break;
            }
            default: r = q[0], g = q[1], b = q[2]; break;
        }
        yellow += r >= t.r && g >= t.g && b <= t.b && r - b >= t.rb;
        lum[k] = r + g + b;
    }
    if (NVN_FLAG("captura_barras")) {
        int rows[2] = {};  // filas que alternan, por fase
        for (int y = 0; y < kProbeH; y++) {
            float block[kProbeW / 4];
            for (int k = 0; k < kProbeW / 4; k++)
                block[k] = lum[y * kProbeW + 4 * k] + lum[y * kProbeW + 4 * k + 1] + lum[y * kProbeW + 4 * k + 2] +
                           lum[y * kProbeW + 4 * k + 3];
            int agree[2] = {};
            for (int k = 1; k + 1 < kProbeW / 4; k++) {
                const float around = (block[k - 1] + block[k + 1]) / 2;
                if (std::fabs(block[k] - around) < 0.04f * (block[k] + around) + 6) continue;  // sin diferencia clara
                agree[((block[k] > around) ^ (k & 1)) ? 1 : 0]++;
            }
            if (agree[0] >= 9) rows[0]++;
            if (agree[1] >= 9) rows[1]++;
        }
        static auto last_bars = std::chrono::steady_clock::now() - std::chrono::seconds(60);
        static int taken_bars = 0;
        const auto now_bars = std::chrono::steady_clock::now();
        if (std::max(rows[0], rows[1]) >= 7 && taken_bars < 6 && now_bars - last_bars >= std::chrono::seconds(4)) {
            last_bars = now_bars;
            taken_bars++;
            NVN_LOG("detector de barras: %d de %d filas alternan claro/oscuro cada 4 teselas (fase %d): traza completa del "
                    "frame siguiente\n", std::max(rows[0], rows[1]), kProbeH, rows[1] > rows[0]);
            nvn::request_trace(true);
        }
    }
    static auto last = std::chrono::steady_clock::now() - std::chrono::seconds(60);
    static int taken = 0;
    const auto now = std::chrono::steady_clock::now();
    if (NVN_FLAG("captura_destello") && yellow * 6 >= kProbeW * kProbeH * t.sixths && taken < 4 &&
        now - last >= std::chrono::seconds(20)) {  // las muestras también se copian con captura_barras
        last = now;
        taken++;
        NVN_LOG("detector de destellos: %d de %d muestras en amarillo saturado: traza completa del frame siguiente\n", yellow,
                kProbeW * kProbeH);
        nvn::request_trace(true);
    }
}

// Graba la copia de las muestras de la textura de la ventana (en GENERAL, como la lee el blit).
void record_probe(FlashProbe& p, VkCommandBuffer cmd, const nvn::Texture& t, const VkRect2D& crop) {
    const uint32_t bytes = texel_bytes(t.vk_format);
    if (!bytes || !t.image || (!p.buffer && !make_probe(p))) return;
    const uint32_t w = crop.extent.width ? crop.extent.width : t.desc.width;
    const uint32_t h = crop.extent.height ? crop.extent.height : t.desc.height;
    static VkBufferImageCopy regions[kProbeW * kProbeH];  // solo el hilo que presenta
    memset(regions, 0, sizeof regions);
    for (int y = 0; y < kProbeH; y++)
        for (int x = 0; x < kProbeW; x++) {
            VkBufferImageCopy& r = regions[y * kProbeW + x];
            r.bufferOffset = static_cast<VkDeviceSize>(y * kProbeW + x) * bytes;
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.imageOffset = {crop.offset.x + static_cast<int32_t>((2 * x + 1) * w / (2 * kProbeW)),
                             crop.offset.y + static_cast<int32_t>((2 * y + 1) * h / (2 * kProbeH)), 0};
            r.imageExtent = {1, 1, 1};
        }
    vkCmdCopyImageToBuffer(cmd, t.image, VK_IMAGE_LAYOUT_GENERAL, p.buffer, kProbeW * kProbeH, regions);
    p.pending = true;
    p.format = t.vk_format;
}

void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &b);
}

}  // namespace

nvn::Objects<nvn::Window> nvn::g_windows;

namespace {
// DEPURACIÓN: <datos>/lsfg_margen con unos milisegundos (p. ej. "4"): margen fijo entre el generado y el real, en vez
// del que se ajusta solo. Se lee como mucho una vez por segundo; -1 si no hay fichero.
int64_t live_margin_ns() {
    static int64_t value = -1;
    static std::chrono::steady_clock::time_point next{};
    const auto now = std::chrono::steady_clock::now();
    if (now >= next) {
        next = now + std::chrono::seconds(1);
        const char* data = getenv("NIER_DATA");
        double ms = -1;
        if (FILE* f = fopen((std::string(data ? data : ".") + "/lsfg_margen").c_str(), "r")) {
            if (fscanf(f, "%lf", &ms) != 1) ms = -1;
            fclose(f);
        }
        const int64_t v = ms < 0 ? -1 : static_cast<int64_t>(ms * 1e6);
        if (v != value) {
            if (v < 0) NVN_LOG("lsfg: margen del real tras el generado: automático\n");
            else NVN_LOG("lsfg: margen del real tras el generado fijo en %.1f ms\n", ms);
        }
        value = v;
    }
    return value;
}
// El real tiene que salir un refresco después de que salga el generado, y el generado sale cuando la GPU lo acaba
// (detrás del frame del juego): desde que se manda hasta que se ve pasan L ms, que dependen de la carga. Se mide L con
// los tiempos de presentación pasados (VK_GOOGLE_display_timing) y el real se pide para "mandado + 16,7 + L - 1"; si
// un generado no llega a verse (el compositor lo tiró), se sube L.
class LsfgPacer {
public:
    int64_t margin_ns(VkDevice device, VkSwapchainKHR swapchain) {
        if (const int64_t fixed = live_margin_ns(); fixed >= 0) return fixed;
        if (!get_past_) get_past_ = reinterpret_cast<PFN_vkGetPastPresentationTimingGOOGLE>(
                            vkGetDeviceProcAddr(device, "vkGetPastPresentationTimingGOOGLE"));
        if (get_past_) {
            uint32_t n = 0;
            get_past_(device, swapchain, &n, nullptr);
            n = std::min<uint32_t>(n, 16);
            VkPastPresentationTimingGOOGLE past[16];
            if (n && get_past_(device, swapchain, &n, past) >= 0)
                for (uint32_t k = 0; k < n; k++) note(past[k]);
        }
        return std::max<int64_t>(latency_ns_ - 1000000, 2000000);
    }
    void queued_generated(uint32_t id, int64_t ns) { sent_[id % kRing] = {id, ns}; }

private:
    static constexpr uint32_t kRing = 64;
    struct Sent {
        uint32_t id = 0;
        int64_t ns = 0;
    };
    void note(const VkPastPresentationTimingGOOGLE& t) {
        if (!(t.presentID & 1)) {  // un real: ¿se vio el generado de delante?
            const uint32_t g = t.presentID - 1;
            if (g > last_seen_g_ && g > 1) {
                latency_ns_ = std::min<int64_t>(latency_ns_ + 4000000, 45000000);  // no salió: más margen
                if (dropped_++ < 5) NVN_LOG("lsfg: el generado %u no se vio; margen %.1f ms\n", g, latency_ns_ / 1e6);
            }
            return;
        }
        const Sent& s = sent_[t.presentID % kRing];
        if (s.id != t.presentID || !t.actualPresentTime) return;
        last_seen_g_ = t.presentID;
        const int64_t l = static_cast<int64_t>(t.actualPresentTime) - s.ns;
        if (l > 0 && l < 100000000) latency_ns_ += (l - latency_ns_) / 8;  // media móvil
    }
    PFN_vkGetPastPresentationTimingGOOGLE get_past_ = nullptr;
    Sent sent_[kRing];
    uint32_t last_seen_g_ = 0, dropped_ = 0;
    int64_t latency_ns_ = 12000000;
};
LsfgPacer g_lsfg_pacer;


// Registro de ritmo (siempre, sin <datos>/registro): cada 10 s, si hubo algún frame de más de 40 ms (por debajo de 30 fps,
// con el intervalo 2 del juego), una línea con por qué pudo ser: la GPU del frame del juego (media y peor), el ejecutor
// por frame (y lo que esperó a la GPU), las pipelines que se crearon en NvnSubmit con el frame parado, las que fueron al
// hilo de segundo plano (y los draws que no se dibujaron esperándolas) y las traducciones en NvnSubmit y en la precarga.
// Sin frames lentos, una cada 60 s. Con fflush: si el juego se cierra, no se pierde lo último (va por la tubería, no a la
// SD desde aquí).
void log_pace(const nvn::Window& w) {
    using clock = std::chrono::steady_clock;
    static clock::time_point window_start = clock::now(), last_present = window_start, last_line = window_start;
    static uint64_t frames = 0, slow = 0, worst_ns = 0;
    const clock::time_point now = clock::now();
    const uint64_t gap = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - last_present).count());
    last_present = now;
    frames++;
    if (gap > 40'000'000) slow++;
    worst_ns = std::max(worst_ns, gap);
    const double secs = std::chrono::duration<double>(now - window_start).count();
    if (secs < 10.0) return;
    nvn::DropStats& d = nvn::g_drop_stats;
    auto take = [](std::atomic<uint64_t>& a) { return a.exchange(0, std::memory_order_relaxed); };
    const uint64_t gpu_sum = take(d.gpu_sum_ns), gpu_max = take(d.gpu_max_ns), gpu_frames = take(d.gpu_frames);
    const uint64_t gap_sum = take(d.gap_sum_ns), gap_frames = take(d.gap_frames);
    // GPU ocupada entre los dos sellos del frame del juego (lo que de "GPU del juego" es trabajo y no espera al ejecutor)
    // y, con sello_ocupado, lo que se le dijo al juego.
    const uint64_t busy_sum = take(d.busy_sum_ns), busy_max = take(d.busy_max_ns), busy_frames = take(d.busy_frames);
    const uint64_t told_sum = take(d.told_sum_ns), told_frames = take(d.told_frames);
    char busy_text[112] = "";
    if (busy_frames) {
        const int n = snprintf(busy_text, sizeof busy_text, ", ocupada %.1f (peor %.1f)", busy_sum / 1e6 / busy_frames,
                               busy_max / 1e6);
        if (told_frames)
            snprintf(busy_text + n, sizeof busy_text - n, ", al juego %.1f en %llu frames", told_sum / 1e6 / told_frames,
                     static_cast<unsigned long long>(told_frames));
    }
    const uint64_t run = take(d.run_ns), run_max = take(d.run_max_ns), wait = take(d.wait_ns);
    const uint64_t live = take(d.pipelines_live), live_ns = take(d.pipelines_live_ns);
    const uint64_t async = take(d.pipelines_async), skipped = take(d.draws_skipped);
    const uint64_t known = take(d.pipelines_known), known_ns = take(d.pipelines_known_ns);
    const uint64_t translated = take(d.translated_live), translated_ns = take(d.translated_live_ns);
    const uint64_t prefetched = take(d.prefetched), prefetch_ns = take(d.prefetch_ns);
    std::string slowest;
    uint64_t slowest_ns = 0;
    {
        std::lock_guard lock(d.slow_mutex);
        slowest_ns = std::exchange(d.slow_ns, 0);
        slowest = std::move(d.slow_summary);
        d.slow_summary.clear();
    }
    if (slow || now - last_line >= std::chrono::seconds(60)) {
        last_line = now;
        NVN_LOG("ritmo: %.1f fps, %llu frames de más de 40 ms (el peor %.0f ms), intervalo %d; "
                "GPU del juego %.1f ms (peor "
                "%.1f, hueco hasta el siguiente %.1f)%s; ejecutor %.1f ms/frame (peor %.1f, %.1f esperando a la GPU); "
                "pipelines en NvnSubmit %llu (%.0f ms), "
                "en segundo plano %llu (%llu draws esperándolas), ya apuntadas sin esperar %llu (%.0f ms); "
                "traducciones en NvnSubmit %llu (%.0f ms), precargadas %llu (%.0f ms)\n",
                frames / secs, static_cast<unsigned long long>(slow), worst_ns / 1e6, w.present_interval,
                gpu_frames ? gpu_sum / 1e6 / gpu_frames : 0.0, gpu_max / 1e6, gap_frames ? gap_sum / 1e6 / gap_frames : 0.0,
                busy_text,
                run / 1e6 / std::max<uint64_t>(frames, 1),
                run_max / 1e6, wait / 1e6 / std::max<uint64_t>(frames, 1), static_cast<unsigned long long>(live), live_ns / 1e6,
                static_cast<unsigned long long>(async), static_cast<unsigned long long>(skipped),
                static_cast<unsigned long long>(known), known_ns / 1e6, static_cast<unsigned long long>(translated), translated_ns / 1e6, static_cast<unsigned long long>(prefetched),
                prefetch_ns / 1e6);
        if (slowest_ns) NVN_LOG("ritmo: el envío más lento, %.0f ms: %s\n", slowest_ns / 1e6, slowest.c_str());
        fflush(stdout);
    }
    {  // Reproducción en diferido (commands.h): solo si en estos 10 s el juego soltó algo con la cola por detrás
        uint64_t calls, waits, wait_ns, max_ns, total, pending, unsent, limbo, copied, after[5];
        nvn::take_barrier_stats(calls, waits, wait_ns, max_ns);
        nvn::take_teardown_stats(total, pending, unsent, limbo, copied, after);
        if (waits || limbo) {
            NVN_LOG("diferido: texturas finalizadas %llu, %llu al limbo (%llu con su envío sin reproducir, %llu con comandos sin "
                    "enviar; %llu KB de texels copiados; %zu siguen); frames tras su último comando 0/1/2/3/4+: "
                    "%llu/%llu/%llu/%llu/%llu; barreras %llu, %llu esperaron (%.1f ms en total, la peor %.1f)\n",
                    static_cast<unsigned long long>(total), static_cast<unsigned long long>(limbo),
                    static_cast<unsigned long long>(pending), static_cast<unsigned long long>(unsent),
                    static_cast<unsigned long long>(copied >> 10), nvn::limbo_textures(),
                    static_cast<unsigned long long>(after[0]), static_cast<unsigned long long>(after[1]),
                    static_cast<unsigned long long>(after[2]), static_cast<unsigned long long>(after[3]),
                    static_cast<unsigned long long>(after[4]), static_cast<unsigned long long>(calls),
                    static_cast<unsigned long long>(waits), wait_ns / 1e6, max_ns / 1e6);
            fflush(stdout);
        }
        // Lo que no debería pasar o conviene vigilar: cuánto llegó a guardar el limbo (sus válvulas saltan a los 256 MB o
        // a los 16 frames), lo que las válvulas soltaron, texturas finalizadas recién creadas sin pasar por el limbo
        // (<datos>/limbo_recientes las conserva), subidas cuyo buffer cambió antes de reproducirse y lo que se llegó a
        // acumular en la cola. Y los objetos de las texturas ya finalizadas, que no se borran nunca (unos 0,7 KB cada uno:
        // AmplifyTexture crea y suelta una por página): cada vez que pasan otros 32768 (unos 23 MB). Solo si hay algo que contar.
        uint64_t limbo_max, limbo_bytes, forced_age, forced_budget, young, kept, queue_max, stale;
        nvn::take_limbo_stats(limbo_max, limbo_bytes, forced_age, forced_budget, young, kept);
        nvn::take_queue_stats(queue_max, stale);
        static uint64_t kept_logged = 0;
        const bool kept_step = kept >> 15 != kept_logged >> 15;
        if (forced_age || forced_budget || young || stale || limbo_bytes > (64ull << 20) || queue_max > 64 || kept_step) {
            kept_logged = kept;
            NVN_LOG("diferido (vigilar): limbo hasta %llu texturas y %.1f MB; soltadas por edad %llu y por tope %llu; "
                    "finalizadas recién creadas sin imagen %llu; subidas con el buffer cambiado %llu; cola hasta %llu envíos; "
                    "objetos de texturas finalizadas conservados %llu (~%.1f MB)\n",
                    static_cast<unsigned long long>(limbo_max), limbo_bytes / 1048576.0,
                    static_cast<unsigned long long>(forced_age), static_cast<unsigned long long>(forced_budget),
                    static_cast<unsigned long long>(young), static_cast<unsigned long long>(stale),
                    static_cast<unsigned long long>(queue_max), static_cast<unsigned long long>(kept), kept * 0.7 / 1024.0);
            fflush(stdout);
        }
    }
    window_start = now;
    frames = slow = worst_ns = 0;
}

}  // namespace

// La ventana de Android cambió (la app se fue a segundo plano o volvió; ver NnsdkWindow): se suelta el swapchain y la
// superficie de la vieja y, si hay una nueva, se crean en ella. Antes, al volver del escritorio la pantalla se quedaba
// en negro (se seguía presentando en la ventana destruida).
void follow_native_window(nvn::Window& w) {
    NnsdkWindow* state = nnsdk::host().window_state;
    if (!state) return;
    const uint32_t serial = state->serial.load(std::memory_order_acquire);
    if (serial == state->done.load(std::memory_order_relaxed)) return;
    void* now = state->window.load(std::memory_order_acquire);
    nvn::VkContext* c = nvn::vk();
    if (now != w.native_window || !w.swapchain) {
        g_present_thread.drain();  // la que quedara pendiente en el swapchain viejo
        {
            std::lock_guard queue_lock(nvn::vk_queue_mutex());
            vkQueueWaitIdle(c->queue);  // lo presentado en la vieja, terminado antes de soltarla
        }
        if (w.swapchain) vkDestroySwapchainKHR(c->device, w.swapchain, nullptr);
        if (w.surface) vkDestroySurfaceKHR(c->instance, w.surface, nullptr);
        w.swapchain = VK_NULL_HANDLE;
        w.surface = VK_NULL_HANDLE;
        w.images.clear();
        w.native_window = now;
        if (now) {
            const bool ok = create_swapchain(w);
            NVN_LOG("ventana nueva: swapchain %s\n", ok ? "creado" : "sin crear");
        } else {
            NVN_LOG("sin ventana (segundo plano): no se presenta\n");
        }
    }
    state->done.store(serial, std::memory_order_release);
}

namespace {
// DEPURACIÓN (<datos>/diag_syncs): en qué se va el tiempo de presentar (ritmo, fence del hueco, adquirir, grabar y enviar,
// vkQueuePresentKHR, resto), media de 120 frames. (Con la presentación asíncrona, las partes de show en su hilo.)
int64_t g_diag_ns[6], g_diag_drain_ns = 0;

// The picture on screen: frame generation's picture, then the real one (blit to a swapchain image and present). From
// nvn::present after the pacing, or with asynchronous presentation on the Presenter thread (AsyncPresenter).
void show(nvn::Window& w, nvn::Texture* t, int index) {
    using namespace nvn;
    VkContext* c = vk();
    std::lock_guard present_lock(g_present_mutex);
    if (!w.swapchain) return;
    auto diag_last = std::chrono::steady_clock::now();
    auto diag_mark = [&](int k) {
        const auto now = std::chrono::steady_clock::now();
        g_diag_ns[k] += (now - diag_last).count();
        diag_last = now;
    };
    int64_t& diag_drain_ns = g_diag_drain_ns;
    hud::real_frame(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    // La presentación anterior, si sigue en su hilo (PresentThread): fuera antes de tocar el swapchain.
    diag_drain_ns += g_present_thread.drain();
    // LSFG 2x encendido: antes del real, el frame intermedio (lsfg/framegen.cpp).
    uint32_t generated_id = 0;
    const int64_t generated_ns = lsfg::present_generated(w, t, &generated_id);
    if (generated_ns) g_lsfg_pacer.queued_generated(generated_id, generated_ns);
    PresentSlot& slot = g_presenter.slots[g_presenter.next];
    g_presenter.next = (g_presenter.next + 1) % kPresentSlots;

    vkWaitForFences(c->device, 1, &slot.done, VK_TRUE, UINT64_MAX);  // el de hace kPresentSlots frames
    diag_mark(1);
    FlashProbe& probe = g_probes[&slot - g_presenter.slots];
    // Las muestras de cualquier juego de present ya terminado, no solo las de este (el de hace kPresentSlots frames): el
    // del frame anterior suele estarlo ya, y así la traza cae 2 frames después del destello y no 4 (el 5-11 llegó tarde:
    // en el frame trazado el cazador ya estaba en el suelo).
    for (int k = 0; k < kPresentSlots; k++)
        if (&g_probes[k] == &probe || vkGetFenceStatus(c->device, g_presenter.slots[k].done) == VK_SUCCESS)
            check_probe(g_probes[k]);
    uint32_t image = 0;
    VkResult r = vkAcquireNextImageKHR(c->device, w.swapchain, UINT64_MAX, slot.acquired, VK_NULL_HANDLE, &image);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        NVN_LOG("vkAcquireNextImageKHR: %s\n", vk_result_name(r));
        return;  // el fence sigue señalado (se reinicia después): este contexto no se queda esperando para siempre
    }
    vkResetFences(c->device, 1, &slot.done);
    diag_mark(2);

    // El blit lee la imagen de la textura: desde grabarlo hasta enviarlo, con el lock del ejecutor. Así, si el
    // juego la retira, se libera tras un envío del ejecutor posterior a este (va detrás en la cola).
    std::unique_lock executor_lock(executor_mutex());
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkResetCommandBuffer(slot.cmd, 0);
    vkBeginCommandBuffer(slot.cmd, &bi);
    {  // lo que pintaron los envíos anteriores (en vuelo, misma cola), visible para el blit
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(slot.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1,
                             &mb, 0, nullptr, 0, nullptr);
    }
    barrier(slot.cmd, w.images[image], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue color{};
    if (t && t->cleared) memcpy(color.float32, t->clear_color, sizeof color.float32);
    // Lo que el juego dibujó en la textura de la ventana, escalado a la pantalla; si aún no hay
    // imagen (no se ha dibujado nada), su último color de borrado.
    // Unity (Disco Elysium) dibuja la composición final en otro NVNtexture sobre la misma memoria que la textura de la
    // ventana (en la Switch es la misma imagen): si la de la ventana no tiene imagen propia, la que comparte su memoria
    // y su tamaño.
    if (t && !t->image && t->storage) {
        const uint8_t* storage = t->storage;
        const uint32_t width = t->desc.width, height = t->desc.height;
        if (Texture* alias = g_textures.find_if([&](const void*, const Texture& o) {
                return &o != t && o.image && o.storage == storage && o.desc.width == width && o.desc.height == height;
            })) {
            static bool logged = false;
            if (!logged) {
                logged = true;
                NVN_LOG("present: la textura de la ventana no tiene imagen; se usa la que comparte su memoria (%p)\n",
                        static_cast<const void*>(storage));
            }
            t = alias;
        } else {
            static int logged = 0;
            if (logged++ < 2) {  // DEPURACIÓN: con qué texturas se podría confundir
                NVN_LOG("present: ventana %p storage %p cpu %p %ux%u sin imagen; candidatas con imagen:\n",
                        static_cast<const void*>(t), static_cast<const void*>(storage),
                        static_cast<const void*>(t->cpu_storage), width, height);
                g_textures.find_if([&](const void* key, const Texture& o) {
                    if (o.image && o.desc.width >= 1280 && o.desc.height >= 720)
                        NVN_LOG("  %p storage %p %ux%u formato %#x serial %llu\n", key,
                                static_cast<const void*>(o.storage), o.desc.width, o.desc.height, o.desc.format,
                                static_cast<unsigned long long>(o.serial));
                    return false;
                });
            }
        }
    } else if (t && !t->image) {
        static int logged = 0;
        if (logged++ < 2)
            NVN_LOG("present: ventana %p sin imagen ni storage (cpu %p)\n", static_cast<const void*>(t),
                    static_cast<const void*>(t->cpu_storage));
    }
    const bool blitted = t && blit_to_swapchain(*t, w.crop, w.images[image], w.format, w.extent, slot.cmd);
    {  // DEPURACIÓN (Disco Elysium, pantalla negra): qué textura se presenta y si llega a la pantalla, cada 300 frames
        static int presents = 0;
        if (presents++ % 300 == 0)
            NVN_LOG("present %d: textura %d %s %ux%u formato %#x imagen %s, %s\n", presents, index, t ? "sí" : "no",
                    t ? t->desc.width : 0, t ? t->desc.height : 0, t ? t->desc.format : 0,
                    t && t->image ? "sí" : "no", blitted ? "copiada" : "borrado con su color");
    }
    if (!blitted) {
        VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(slot.cmd, w.images[image], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
    }
    if (t && (NVN_FLAG("captura_destello") || NVN_FLAG("captura_barras"))) record_probe(probe, slot.cmd, *t, w.crop);
    hud::record(slot.cmd, w.images[image], w.extent, w.format);  // FPS y gráfica, encima del frame
    barrier(slot.cmd, w.images[image], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    vkEndCommandBuffer(slot.cmd);

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &slot.acquired;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &slot.cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &slot.rendered;
    {
        std::lock_guard queue_lock(vk_queue_mutex());
        vkQueueSubmit(c->queue, 1, &si, slot.done);
    }
    executor_lock.unlock();
    diag_mark(3);

    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &slot.rendered;
    pi.swapchainCount = 1;
    pi.pSwapchains = &w.swapchain;
    pi.pImageIndices = &image;
    // Con un generado delante, el real no antes de un refresco después: con los dos listos en el mismo refresco,
    // el compositor de Android se queda con el más nuevo y tira el otro (en pantalla seguían saliendo 30).
    // <datos>/lsfg_margen (ms) añade margen en vivo por si el generado aún no está en pantalla a esa hora.
    VkPresentTimeGOOGLE when{};
    VkPresentTimesInfoGOOGLE times{VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE};
    if (generated_ns && c->display_timing) {
        when.presentID = generated_id + 1;  // par: el real detrás del generado generated_id
        when.desiredPresentTime =
            static_cast<uint64_t>(generated_ns + lsfg::spacing_ns() + g_lsfg_pacer.margin_ns(c->device, w.swapchain));
        times.swapchainCount = 1;
        times.pTimes = &when;
        pi.pNext = &times;
    }
    if (!generated_ns && !NVN_FLAG("presentar_en_cola")) {
        g_present_thread.push(w.swapchain, image, slot.rendered, slot.done);  // sin generado delante: en su hilo
    } else {
        std::lock_guard queue_lock(vk_queue_mutex());
        vkQueuePresentKHR(c->queue, &pi);
        nnsdk::frame_presented();
    }
    diag_mark(4);
}

// Asynchronous presentation (Settings → Performance, async_present; from MH Rise, Eden's option of the same name):
// nvn::present hands the frame to this thread after its pacing and goes on with the next frame while this one waits for
// the swapchain slot and image, blits and presents. One frame at most: present waits for the last one before it paces the
// next (and before the window can be remade), so the game's window texture is never drawn over before its blit is queued.
struct AsyncPresenter {
    std::mutex m;
    std::condition_variable cv;
    nvn::Window* window = nullptr;
    nvn::Texture* texture = nullptr;
    int index = 0;
    bool busy = false, started = false;

    void wait_idle() {
        std::unique_lock lock(m);
        cv.wait(lock, [&] { return !busy; });
    }
    void post(nvn::Window& w, nvn::Texture* t, int i) {
        std::lock_guard lock(m);
        if (!started) {
            started = true;
            std::thread([this] { loop(); }).detach();  // (lives as long as the process)
        }
        window = &w;
        texture = t;
        index = i;
        busy = true;
        cv.notify_all();
    }
    void loop() {
        pthread_setname_np(pthread_self(), "Presenter");
        nvn::pin_critical_thread();
        std::unique_lock lock(m);
        for (;;) {
            cv.wait(lock, [&] { return window != nullptr; });
            nvn::Window* w = std::exchange(window, nullptr);
            nvn::Texture* t = texture;
            const int i = index;
            lock.unlock();
            show(*w, t, i);
            lock.lock();
            busy = false;
            cv.notify_all();
        }
    }
};
AsyncPresenter g_presenter_thread;
}  // namespace

namespace {
std::atomic<int64_t> g_frame_period_ns{33'333'333};
}  // namespace

int64_t nvn::frame_period_ns() { return g_frame_period_ns.load(std::memory_order_relaxed); }

void nvn::present(Window& w, int index) {
    VkContext* c = vk();
    if (!c || index < 0 || index >= static_cast<int>(w.textures.size())) return;
    g_presenter_thread.wait_idle();  // (the last frame's present, with asynchronous presentation: done first)
    static int diag_frames = 0;
    auto diag_last = std::chrono::steady_clock::now();
    auto diag_mark = [&](int k) {
        const auto now = std::chrono::steady_clock::now();
        g_diag_ns[k] += (now - diag_last).count();
        diag_last = now;
    };
    Texture* t = nullptr;
    {
        std::lock_guard present_lock(g_present_mutex);
        follow_native_window(w);
        t = g_textures.get(w.textures[index]);
    }
    // Intervalo de presentación de NVN (NieR pide 2: 30 fps, como en la Switch). FIFO solo garantiza
    // uno por vsync, así que el resto lo pone este ritmo. El reloj del juego mide tiempo real (pasos de 1/60 s,
    // entre 1 y 2 por frame): a 60 va a su velocidad, y por debajo de 30 a cámara lenta (eso es NieR; MH Rise mide su
    // paso). Con <datos>/60fps se fuerza el intervalo 1. Sin el lock del
    // ejecutor: dormido con él, los hilos del juego que esperaban un sync se quedaban parados hasta 33 ms.
    {
        using clock = std::chrono::steady_clock;
        static clock::time_point next = clock::now();
        static int64_t logged_period = 0;
        // FPS limit (Settings → Graphics, live): <datos>/fps_20, fps_25, fps_40, fps_45 or 60fps; none: 30.
        int cap = NVN_FLAG("60fps") ? 60 : NVN_FLAG("fps_45") ? 45 : NVN_FLAG("fps_40") ? 40
                  : NVN_FLAG("fps_25") ? 25 : NVN_FLAG("fps_20") ? 20 : 0;
        // Turbo by the game's clock (game_speed.cpp): as many more frames as the clock runs faster, up to 120
        // (each one a longer step in the game's time).
        if (const double speed = nnsdk::game_speed(); speed > 1.0) {
            const int base = cap ? cap : 30;
            cap = std::min(120, static_cast<int>(base * speed + 0.5));
        }
        const bool fps60 = cap == 60;
        // MH Stories 2 pide intervalo 1 en todas partes, pero en el pueblo la GPU no baja de ~20 ms (44-48 fps, a
        // tirones): fijo a 30 (intervalo 2), como en la consola (con LSFG, 30 reales + 30 generados, no convenció). MT mide
        // su paso (mDeltaTime), así que a 30 va a su velocidad, y a cualquier otro límite también: con uno del menú el
        // frame dura 1/límite (presentando a intervalo 1; FIFO pone uno por vsync y este ritmo el resto). Las cargas (3)
        // siguen como las pide salvo con 60fps, como antes.
        const bool capped = cap != 0 && (fps60 || w.present_interval < 3);
        const int interval = capped ? 1 : std::max(w.present_interval, 2);
        set_present_interval(interval);
        const int64_t period_ns = capped ? 1'000'000'000LL / cap : 16'666'667LL * interval;
        g_frame_period_ns.store(period_ns, std::memory_order_relaxed);
        nvn::census::tick();  // (the pass census: census.h)
        if (period_ns != logged_period) {
            NVN_LOG("ritmo de presentación: %.1f ms por frame (%.0f fps)%s\n", period_ns / 1e6, 1e9 / period_ns,
                    capped ? " (límite del menú)" : w.present_interval <= 1 ? " (fijo a 30; el juego pide 1)" : "");
            logged_period = period_ns;
        }
        const auto period = std::chrono::nanoseconds(period_ns);
        // Con frames de más de 20 ms se despierta 2 ms antes (FIFO pone el resto). A 60, en `next`: un frame de menos de
        // 16,7 ms le cuenta al juego como uno entero y lo aceleraría un poco.
        const auto early = std::chrono::milliseconds(period_ns > 20'000'000 ? 2 : 0);
        auto now = clock::now();
        if (now < next - early) std::this_thread::sleep_until(next - early);
        next = std::max(next + period, clock::now() + period / 2);
    }
    diag_mark(0);
    if (!w.swapchain) {  // sin ventana (en segundo plano): el juego sigue a su ritmo, sin presentar
        std::lock_guard executor_lock(executor_mutex());
        next_frame();
        return;
    }
    if (NVN_FLAG("async_present")) {
        g_presenter_thread.post(w, t, index);
    } else {
        show(w, t, index);
    }
    {
        std::lock_guard executor_lock(executor_mutex());  // el frame del ejecutor y sus volcados
        debug_dump_frame(t);
        next_frame();
    }
    diag_mark(5);
    if (++diag_frames == 120) {
        int64_t thread_fence = 0, thread_present = 0;
        g_present_thread.take_stats(&thread_fence, &thread_present);
        if (NVN_FLAG("diag_syncs"))
            NVN_LOG("[sync] presentar, por frame: ritmo %.2f ms, esperar a la presentación anterior %.2f, eso más el fence del "
                    "hueco %.2f, adquirir %.2f, grabar y enviar %.2f, vkQueuePresentKHR o pasarla a su hilo %.2f, volcados y "
                    "perfil %.2f; en su hilo: fence del blit %.2f, vkQueuePresentKHR %.2f\n",
                    g_diag_ns[0] / 120e6, g_diag_drain_ns / 120e6, g_diag_ns[1] / 120e6, g_diag_ns[2] / 120e6, g_diag_ns[3] / 120e6,
                    g_diag_ns[4] / 120e6, g_diag_ns[5] / 120e6, thread_fence / 120e6, thread_present / 120e6);
        g_diag_drain_ns = 0;
        memset(g_diag_ns, 0, sizeof g_diag_ns);
        diag_frames = 0;
    }

    w.presented++;
    if (w.presented == 60) driver::works();  // (un driver del usuario que ya ha dibujado: se queda elegido)
    log_pace(w);
    // Rendimiento: frames por segundo cada ~5 s.
    static auto window_start = std::chrono::steady_clock::now();
    static uint64_t window_frames = 0;
    window_frames++;
    auto now = std::chrono::steady_clock::now();
    double secs = std::chrono::duration<double>(now - window_start).count();
    if (secs >= 5.0) {
        if (NVN_FLAG("registro")) {
            NVN_LOG("%.1f fps (frame %llu)\n", window_frames / secs, static_cast<unsigned long long>(w.presented));
        }
        window_start = now;
        window_frames = 0;
    }
}

extern "C" {

void nvnWindowBuilderSetDefaults(WindowBuilder* b) {
    memset(b, 0, sizeof *b);
    b->present_interval = 1;
}
void nvnWindowBuilderSetDevice(WindowBuilder* b, void* device) { b->device = device; }
void nvnWindowBuilderSetNativeWindow(WindowBuilder* b, void* native_window) { b->native_window = native_window; }
void nvnWindowBuilderSetPresentInterval(WindowBuilder* b, int interval) { b->present_interval = interval; }
void nvnWindowBuilderSetTextures(WindowBuilder* b, int count, void* const* textures) {
    b->texture_count = count;
    b->textures = textures;
}
void nvnWindowBuilderSetNumActiveTextures(WindowBuilder* b, int count) { b->num_active = count; }
void* nvnWindowBuilderGetDevice(const WindowBuilder* b) { return b->device; }
void* nvnWindowBuilderGetNativeWindow(const WindowBuilder* b) { return b->native_window; }
int nvnWindowBuilderGetPresentInterval(const WindowBuilder* b) { return b->present_interval; }
int nvnWindowBuilderGetNumTextures(const WindowBuilder* b) { return b->texture_count; }
// Sin fijar, las activas son todas.
int nvnWindowBuilderGetNumActiveTextures(const WindowBuilder* b) {
    return b->num_active > 0 ? std::min(b->num_active, b->texture_count) : b->texture_count;
}
const void* nvnWindowBuilderGetTexture(const WindowBuilder* b, int index) {
    return b->textures && index >= 0 && index < b->texture_count ? b->textures[index] : nullptr;
}

nvn::Boolean nvnWindowInitialize(void* window, const WindowBuilder* b) {
    nvn::Window& w = nvn::g_windows.create(window);
    w.native_window = b->native_window;
    w.present_interval = b->present_interval;
    NVN_LOG("ventana con intervalo de presentación %d\n", w.present_interval);
    w.textures.assign(b->textures, b->textures + b->texture_count);
    w.num_active = b->num_active;
    return create_swapchain(w) ? 1 : 0;
}
void nvnWindowFinalize(void* window) {
    // La cola puede tener aún una presentación de esta ventana (guarda el puntero al Window): primero, que salga. Unity
    // solo la finaliza al cerrar o al rehacer la ventana (main+0x95d094), nunca en un frame normal.
    if (nvn::g_windows.get(window)) {
        nvn::wait_idle();
        g_present_thread.drain();
    }
    nvn::g_windows.destroy(window);
}
int nvnWindowGetPresentInterval(const void* window) {
    nvn::Window* w = nvn::g_windows.get(window);
    return w ? w->present_interval : 1;
}
void nvnWindowSetPresentInterval(void* window, int interval) {
    static int last = -1;
    if (interval != last) NVN_LOG("intervalo de presentación %d\n", interval), last = interval;
    if (nvn::Window* w = nvn::g_windows.get(window)) w->present_interval = interval;
}
int nvnWindowGetNumTextures(const void* window) {
    nvn::Window* w = nvn::g_windows.get(window);
    return w ? static_cast<int>(w->textures.size()) : 0;
}
void nvnWindowSetCrop(void* window, int x, int y, int w, int h) {
    nvn::Window* win = nvn::g_windows.get(window);
    if (!win) return;
    static VkRect2D logged{};  // DEPURACIÓN: cada recorte nuevo
    const VkRect2D crop{{x, y}, {static_cast<uint32_t>(std::max(w, 0)), static_cast<uint32_t>(std::max(h, 0))}};
    if (memcmp(&crop, &logged, sizeof crop) != 0) {
        NVN_LOG("recorte de la ventana %d,%d %dx%d\n", x, y, w, h), logged = crop;
    }
    win->crop = crop;
}
// NVNrectangle: x, y, ancho, alto.
void nvnWindowGetCrop(const void* window, int* rect) {
    const nvn::Window* w = nvn::g_windows.get(window);
    rect[0] = w ? w->crop.offset.x : 0, rect[1] = w ? w->crop.offset.y : 0;
    rect[2] = w ? static_cast<int>(w->crop.extent.width) : 0, rect[3] = w ? static_cast<int>(w->crop.extent.height) : 0;
}
void* nvnWindowGetNativeWindow(const void* window) {
    const nvn::Window* w = nvn::g_windows.get(window);
    return w ? w->native_window : nullptr;
}
// Las texturas por las que rota AcquireTexture (las primeras count; el resto se quedan sin usar).
int nvnWindowGetNumActiveTextures(const void* window) {
    const nvn::Window* w = nvn::g_windows.get(window);
    if (!w) return 0;
    const int count = static_cast<int>(w->textures.size());
    return w->num_active > 0 ? std::min(w->num_active, count) : count;
}
void nvnWindowSetNumActiveTextures(void* window, int count) {
    if (nvn::Window* w = nvn::g_windows.get(window)) {
        NVN_LOG("ventana con %d texturas activas de %zu\n", count, w->textures.size());
        w->num_active = count;
    }
}
// Etiquetas para herramientas de depuración de GPU: sin VK_EXT_debug_utils en el Adreno no hay quien las lea.
void nvnWindowSetDebugLabel(void*, const char*) {}

}  // extern "C"

NVN_PROC(nvnWindowBuilderSetDefaults);
NVN_PROC(nvnWindowBuilderSetDevice);
NVN_PROC(nvnWindowBuilderSetNativeWindow);
NVN_PROC(nvnWindowBuilderSetPresentInterval);
NVN_PROC(nvnWindowBuilderSetTextures);
NVN_PROC(nvnWindowInitialize);
NVN_PROC(nvnWindowFinalize);
NVN_PROC(nvnWindowGetPresentInterval);
NVN_PROC(nvnWindowSetPresentInterval);
NVN_PROC(nvnWindowGetNumTextures);
NVN_PROC(nvnWindowSetCrop);
NVN_PROC(nvnWindowGetCrop);
NVN_PROC(nvnWindowSetDebugLabel);
NVN_PROC(nvnWindowBuilderSetNumActiveTextures);
NVN_PROC(nvnWindowBuilderGetDevice);
NVN_PROC(nvnWindowBuilderGetNativeWindow);
NVN_PROC(nvnWindowBuilderGetPresentInterval);
NVN_PROC(nvnWindowBuilderGetNumTextures);
NVN_PROC(nvnWindowBuilderGetNumActiveTextures);
NVN_PROC(nvnWindowBuilderGetTexture);
NVN_PROC(nvnWindowGetNativeWindow);
NVN_PROC(nvnWindowGetNumActiveTextures);
NVN_PROC(nvnWindowSetNumActiveTextures);
