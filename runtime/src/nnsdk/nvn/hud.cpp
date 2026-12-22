// HUD de rendimiento (ver hud.h). Todo en el hilo que presenta: sin locks.

#include "nnsdk/nvn/hud.h"

#include <fcntl.h>
#include <ctime>
#include <thread>
#include <pthread.h>
#include <dlfcn.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <climits>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include "nnsdk/host.h"
#include "nnsdk/nvn/commands.h"
#include "nnsdk/nvn/flags.h"
#include "nnsdk/nvn/nvn.h"
#include "nnsdk/nvn/shaders/spirv.h"
#include "nnsdk/runtime.h"
#include "nnsdk/ini.h"

namespace nvn {
// Android's thermal headroom (Android 12+), read by a thread of its own every 11 s; -1 where there is none. Below.
float thermal_headroom();
// The hottest CPU / GPU thermal zone in °C (as Peanuts Native's overlay reads it), by a thread of its own every 2 s;
// INT_MIN where this phone doesn't let apps read any. Below.
int soc_celsius();
}  // namespace nvn

namespace nvn::hud {
namespace {

uint32_t find_memory(uint32_t bits, VkMemoryPropertyFlags props) {
    const VkPhysicalDeviceMemoryProperties& m = vk()->memory;
    for (uint32_t k = 0; k < m.memoryTypeCount; k++)
        if ((bits & (1u << k)) && (m.memoryTypes[k].propertyFlags & props) == props) return k;
    return UINT32_MAX;
}

constexpr uint32_t kW = 44, kH = 26;       // en píxeles del swapchain (1920x1080): solo el número, que no estorbe
constexpr int32_t kX = 8, kY = 8;          // esquina superior izquierda
constexpr uint32_t kRing = 12;             // buffers: más que presentaciones en vuelo (3 reales + 3 de LSFG)
// The overlay with its other lines: a box at most this big (scale-2 text, 12 x 20 pixels a character and a line)
constexpr uint32_t kStatsW = 1024, kStatsH = 260;  // room for the biggest size and the horizontal strip
constexpr int kStatsPad = 8, kStatsLines = 8;
std::atomic<int> g_building{0};  // pipelines in the background threads (shader_queued / shader_done)
std::atomic<int> g_warm_done{-1}, g_warm_total{0};  // the shader pack's warm-up (warmup_progress)
// Fuente de 5x7: cada fila, 5 bits (el alto a la izquierda).
struct Glyph {
    char c;
    uint8_t rows[7];
};
constexpr Glyph kFont[] = {
    {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}}, {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'2', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}}, {'3', {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}},
    {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}}, {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
    {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}}, {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}}, {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
    {'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}}, {'%', {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03}},
    {'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}}, {'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}},
    {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}}, {'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}},
    {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}}, {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}}, {'G', {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}},
    {'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}}, {'/', {0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10}},
    {'-', {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}}, {':', {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00}},
    {'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}}, {'N', {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}},
    {'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}}, {'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}},
    {'D', {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E}}, {'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'I', {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}}, {'J', {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}},
    {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}}, {'Q', {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}},
    {'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}}, {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}}, {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A}},
    {'X', {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}}, {'Y', {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}},
    {'Z', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}},
    {'^', {0x0C, 0x12, 0x12, 0x0C, 0x00, 0x00, 0x00}},  // ° (written as ^ in the overlay's text)
};

struct Rgba {
    uint8_t r, g, b, a;
};
constexpr Rgba kBack{12, 12, 14, 255};
constexpr Rgba kGood{80, 210, 110, 255}, kWarn{235, 195, 60, 255}, kBad{235, 80, 70, 255};
constexpr Rgba kText{232, 232, 238, 255}, kDim{150, 150, 160, 255};

class Hud {
public:
    void real_frame(int64_t now) {
        if (last_real_ && now > last_real_) {
            intervals_.push_back((now - last_real_) / 1e6);
            if (intervals_.size() > 300) intervals_.pop_front();
        }
        last_real_ = now;
        reals_.push_back(now);
        trim(reals_, now);
        trim(generated_, now);  // (with frame generation off none are added: the old ones go here)
    }
    void generated_frame() {
        generated_.push_back(last_real_);
        trim(generated_, last_real_);
    }
    void record(VkCommandBuffer cmd, VkImage image, VkExtent2D extent, VkFormat format) {
        // The counter goes off with <datos>/sin_fps (live, as always) (the Settings menu writes that same line).
        if (const bool file = NVN_FLAG("sin_fps"); !flag_seen_ || file != flag_) flag_seen_ = true, flag_ = hidden_ = file;
        const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        if (failed_) return;
        const bool bgra = format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB;
        if (!bgra && format != VK_FORMAT_R8G8B8A8_UNORM && format != VK_FORMAT_R8G8B8A8_SRGB) return;
        const bool stats = !NVN_FLAG("no_hud_frametime") || !NVN_FLAG("no_hud_cpu") || !NVN_FLAG("no_hud_gpu") || !NVN_FLAG("no_hud_ram") ||
                           !NVN_FLAG("no_hud_heat") || !NVN_FLAG("no_hud_shaders");
        refresh_config(now);
        if (!hidden_ && stats) {
            if (extent.width >= 2 * kX + 64 && extent.height >= 2 * kY + 32 &&
                (!stats_buffers_.empty() || create(stats_buffers_, kStatsW, kStatsH))) {
                sample(now);
                const uint32_t slot = stats_next_;
                Buffer& b = stats_buffers_[slot];
                stats_next_ = (stats_next_ + 1) % kRing;
                uint32_t bw = 0, bh = 0;
                draw_stats(reinterpret_cast<Rgba*>(b.data), bgra, &bw, &bh);
                bw = std::min(bw, extent.width - 2 * kX);
                bh = std::min(bh, extent.height - 2 * kY);
                const int32_t ox = anchor_x(extent.width, bw);
                const int32_t oy = pos_bottom_ ? static_cast<int32_t>(extent.height - bh) - kY : kY;
                if (bw == 0 || bh == 0) {
                    // (nothing to draw)
                } else if (opacity_ < 100 && blend_ready()) {
                    blend_record(cmd, image, slot, ox, oy, bw, bh, bgra);
                } else {
                    // Opacity: the copy has no blending, so a lower opacity leaves out rows of the background (and the
                    // space around the text) and the game shows through between the stripes: a see-through screen door.
                    VkBufferImageCopy regions[kStatsH];
                    uint32_t nr = 0;
                    int run_y = -1, run_x0 = 0, run_x1 = 0;
                    const auto flush = [&](int end_y) {
                        if (run_y < 0) return;
                        VkBufferImageCopy& r = regions[nr++];
                        r = {};
                        r.bufferOffset = (static_cast<VkDeviceSize>(run_y) * kStatsW + run_x0) * 4;
                        r.bufferRowLength = kStatsW;
                        r.bufferImageHeight = kStatsH;
                        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                        r.imageOffset = {ox + run_x0, oy + run_y, 0};
                        r.imageExtent = {static_cast<uint32_t>(run_x1 - run_x0), static_cast<uint32_t>(end_y - run_y), 1};
                        run_y = -1;
                    };
                    for (int y = 0; y < static_cast<int>(bh); y++) {
                        const bool keep_bg = ((y + 1) * opacity_) / 100 > (y * opacity_) / 100;
                        int x0 = 0, x1 = 0;
                        if (keep_bg || opacity_ >= 100) x1 = static_cast<int>(bw);
                        else if (row_max_[y] >= 0) x0 = std::max(0, row_min_[y] - 2), x1 = std::min<int>(bw, row_max_[y] + 3);
                        if (x1 <= x0) {
                            flush(y);
                            continue;
                        }
                        if (run_y >= 0 && (x0 != run_x0 || x1 != run_x1)) flush(y);
                        if (run_y < 0) run_y = y, run_x0 = x0, run_x1 = x1;
                    }
                    flush(static_cast<int>(bh));
                    if (nr) vkCmdCopyBufferToImage(cmd, b.buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, nr, regions);
                }
            }
        } else if (!hidden_ && extent.width >= 2 * kX + kW && extent.height >= 2 * kY + kH && (!buffers_.empty() || create(buffers_, kW, kH))) {
            Buffer& b = buffers_[next_];
            next_ = (next_ + 1) % kRing;
            draw(reinterpret_cast<Rgba*>(b.data), bgra);
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageOffset = {anchor_x(extent.width, kW),
                                  pos_bottom_ ? static_cast<int32_t>(extent.height - kH) - kY : kY, 0};
            region.imageExtent = {kW, kH, 1};
            vkCmdCopyBufferToImage(cmd, b.buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        }
    }

private:
    // Real transparency: the copy onto the swapchain image can't blend, so with an opacity under 100 the part of the picture
    // under the box is copied to a buffer, hud_blend.comp mixes the box into it (the background by the opacity, the text
    // solid) and the result is copied back. Three small copies and a dispatch a frame, only while the opacity is under 100.
    // Without the shader, or if its pipeline fails, the box goes back to the striped background of the plain copy.
#ifdef HAVE_hud_blend_SPV
    struct Blend {
        VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        VkBuffer under = VK_NULL_HANDLE;  // the picture beneath the box; one for all frames (barriers order their use)
        VkDeviceMemory under_memory = VK_NULL_HANDLE;
        std::vector<VkDescriptorSet> sets;  // one a box buffer of the ring
        bool tried = false, ok = false;
    } blend_;
    bool blend_ready() {
        if (!blend_.tried && !stats_buffers_.empty()) {
            blend_.tried = true;
            blend_.ok = blend_init();
            NVN_LOG("hud: %s\n", blend_.ok ? "see-through background on the GPU" : "no see-through background (the background is striped)");
        }
        return blend_.ok;
    }
    bool blend_init() {
        VkContext* c = vk();
        VkDescriptorSetLayoutBinding bindings[2]{};
        for (uint32_t k = 0; k < 2; k++) {
            bindings[k].binding = k;
            bindings[k].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            bindings[k].descriptorCount = 1;
            bindings[k].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = 2;
        li.pBindings = bindings;
        if (vkCreateDescriptorSetLayout(c->device, &li, nullptr, &blend_.set_layout) != VK_SUCCESS) return false;
        VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, 5 * sizeof(uint32_t)};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &blend_.set_layout;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &range;
        if (vkCreatePipelineLayout(c->device, &pli, nullptr, &blend_.layout) != VK_SUCCESS) return false;
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = sizeof k_hud_blend_spv;
        mi.pCode = k_hud_blend_spv;
        VkShaderModule module = VK_NULL_HANDLE;
        if (vkCreateShaderModule(c->device, &mi, nullptr, &module) != VK_SUCCESS) return false;
        VkComputePipelineCreateInfo pi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
        pi.layout = blend_.layout;
        const VkResult made = vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &pi, nullptr, &blend_.pipeline);
        vkDestroyShaderModule(c->device, module, nullptr);
        if (made != VK_SUCCESS) return false;

        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = VkDeviceSize{kStatsW} * kStatsH * 4;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        if (vkCreateBuffer(c->device, &bi, nullptr, &blend_.under) != VK_SUCCESS) return false;
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(c->device, blend_.under, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = find_memory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (ai.memoryTypeIndex == UINT32_MAX) ai.memoryTypeIndex = find_memory(req.memoryTypeBits, 0);
        if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(c->device, &ai, nullptr, &blend_.under_memory) != VK_SUCCESS ||
            vkBindBufferMemory(c->device, blend_.under, blend_.under_memory, 0) != VK_SUCCESS)
            return false;

        const uint32_t count = static_cast<uint32_t>(stats_buffers_.size());
        VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * count};
        VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpi.maxSets = count;
        dpi.poolSizeCount = 1;
        dpi.pPoolSizes = &size;
        if (vkCreateDescriptorPool(c->device, &dpi, nullptr, &blend_.pool) != VK_SUCCESS) return false;
        std::vector<VkDescriptorSetLayout> layouts(count, blend_.set_layout);
        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorPool = blend_.pool;
        dai.descriptorSetCount = count;
        dai.pSetLayouts = layouts.data();
        blend_.sets.resize(count);
        if (vkAllocateDescriptorSets(c->device, &dai, blend_.sets.data()) != VK_SUCCESS) return false;
        for (uint32_t k = 0; k < count; k++) {
            VkDescriptorBufferInfo infos[2] = {{blend_.under, 0, VK_WHOLE_SIZE}, {stats_buffers_[k].buffer, 0, VK_WHOLE_SIZE}};
            VkWriteDescriptorSet writes[2]{};
            for (uint32_t b = 0; b < 2; b++) {
                writes[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[b].dstSet = blend_.sets[k];
                writes[b].dstBinding = b;
                writes[b].descriptorCount = 1;
                writes[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                writes[b].pBufferInfo = &infos[b];
            }
            vkUpdateDescriptorSets(c->device, 2, writes, 0, nullptr);
        }
        return true;
    }
    // The box (bw x bh, drawn in the ring's buffer "slot") onto the swapchain image at (ox, oy). The image is in
    // TRANSFER_DST_OPTIMAL and goes back to it.
    void blend_record(VkCommandBuffer cmd, VkImage image, uint32_t slot, int32_t ox, int32_t oy, uint32_t bw, uint32_t bh, bool bgra) {
        const VkImageSubresourceRange sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        const auto layout = [&](VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst) {
            VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            ib.srcAccessMask = src;
            ib.dstAccessMask = dst;
            ib.oldLayout = from;
            ib.newLayout = to;
            ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib.image = image;
            ib.subresourceRange = sub;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
        };
        // The last frame's use of the shared buffer (its copy back) must be over before this one writes it
        VkMemoryBarrier before{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        before.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        before.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &before, 0, nullptr, 0, nullptr);

        VkBufferImageCopy region{};
        region.bufferRowLength = kStatsW;
        region.bufferImageHeight = kStatsH;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageOffset = {ox, oy, 0};
        region.imageExtent = {bw, bh, 1};
        layout(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, blend_.under, 1, &region);

        VkMemoryBarrier to_shader{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        to_shader.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        to_shader.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &to_shader, 0, nullptr, 0, nullptr);
        const Rgba back = bgra ? Rgba{kBack.b, kBack.g, kBack.r, kBack.a} : kBack;
        uint32_t backdrop;
        memcpy(&backdrop, &back, sizeof backdrop);
        const uint32_t params[5] = {bw, bh, kStatsW, backdrop, static_cast<uint32_t>(opacity_)};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, blend_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, blend_.layout, 0, 1, &blend_.sets[slot], 0, nullptr);
        vkCmdPushConstants(cmd, blend_.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof params, params);
        vkCmdDispatch(cmd, (bw + 15) / 16, (bh + 7) / 8, 1);

        VkMemoryBarrier from_shader{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        from_shader.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        from_shader.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &from_shader, 0, nullptr, 0, nullptr);
        layout(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdCopyBufferToImage(cmd, blend_.under, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    }
#else
    bool blend_ready() { return false; }
    void blend_record(VkCommandBuffer, VkImage, uint32_t, int32_t, int32_t, uint32_t, uint32_t, bool) {}
#endif
    // Overlay options from mhs3.ini, read twice a second: hud_pos (0 top left, 1 top middle, 2 top right, 3 bottom left,
    // 4 bottom middle, 5 bottom right), hud_size (0 small, 1 normal, 2 large), hud_horizontal (one row instead of a column), hud_opacity (0-100).
    void refresh_config(int64_t now) {
        if (cfg_at_ && now - cfg_at_ < 500000000) return;
        cfg_at_ = now;
        const auto v = [](const char* name, int def, int lo, int hi) {
            const ::nnsdk::ini::Values values = ::nnsdk::ini::read();
            const auto it = values.find(name);
            if (it == values.end() || it->second.empty()) return def;
            return std::clamp(static_cast<int>(strtol(it->second.c_str(), nullptr, 10)), lo, hi);
        };
        const int pos = v("hud_pos", 0, 0, 5);
        pos_col_ = pos % 3;
        pos_bottom_ = pos >= 3;
        cell_ = 1 + v("hud_size", 1, 0, 2);
        horizontal_ = v("hud_horizontal", 0, 0, 1) != 0;
        opacity_ = v("hud_opacity", 100, 0, 100);
    }
    // Left edge of a box w pixels wide: against the left or right edge (kX away), or centred
    int32_t anchor_x(uint32_t screen, uint32_t w) const {
        if (pos_col_ == 1) return static_cast<int32_t>((screen - w) / 2);
        return pos_col_ == 2 ? static_cast<int32_t>(screen - w) - kX : kX;
    }
    int pos_col_ = 0;  // 0 left, 1 middle, 2 right
    bool pos_bottom_ = false, horizontal_ = false;
    int cell_ = 2, opacity_ = 100;
    int64_t cfg_at_ = 0;
    int16_t row_min_[kStatsH]{}, row_max_[kStatsH]{};
    struct Buffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        void* data = nullptr;
    };
    static void trim(std::deque<int64_t>& q, int64_t now) {
        while (!q.empty() && now - q.front() > 1000000000) q.pop_front();
    }
    bool create(std::vector<Buffer>& buffers, uint32_t width, uint32_t height, uint32_t count = kRing) {
        VkContext* c = vk();
        for (uint32_t k = 0; k < count; k++) {
            Buffer b;
            VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bi.size = VkDeviceSize{width} * height * 4;
            bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;  // (the box is also read by hud_blend.comp)
            VkMemoryRequirements req;
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            if (vkCreateBuffer(c->device, &bi, nullptr, &b.buffer) != VK_SUCCESS) return fail();
            vkGetBufferMemoryRequirements(c->device, b.buffer, &req);
            ai.allocationSize = req.size;
            ai.memoryTypeIndex =
                find_memory(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(c->device, &ai, nullptr, &b.memory) != VK_SUCCESS ||
                vkBindBufferMemory(c->device, b.buffer, b.memory, 0) != VK_SUCCESS ||
                vkMapMemory(c->device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.data) != VK_SUCCESS)
                return fail();
            buffers.push_back(b);
        }
        return true;
    }
    bool fail() {
        NVN_LOG("hud: no se pudo crear su buffer; sin HUD\n");
        failed_ = true;
        return false;
    }

    // A small text file's first bytes (sysfs, /proc), or false if it can't be read from the app
    static bool read_file(const char* path, char* out, size_t size) {
        const int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        const ssize_t n = read(fd, out, size - 1);
        close(fd);
        if (n <= 0) return false;
        out[n] = 0;
        return true;
    }
    // The GPU's busy %, from wherever this phone's driver puts it: Adreno's two kgsl files, or the one many Mali and
    // PowerVR kernels have. -1 where none of them can be read (most phones keep them from apps on newer Android).
    int gpu_busy() {
        // (MediaTek's GED driver has its own: "loading idle block", the first is the busy %)
        static const char* const kPaths[] = {"/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage",
                                             "/sys/class/kgsl/kgsl-3d0/gpubusy", "/sys/kernel/gpu/gpu_busy",
                                             "/sys/kernel/ged/hal/gpu_utilization"};
        constexpr int kCount = sizeof kPaths / sizeof kPaths[0];
        char buf[64];
        for (int k = gpu_source_ >= 0 ? gpu_source_ : 0; k < kCount; k++) {
            if (gpu_source_ == -1) break;
            if (!read_file(kPaths[k], buf, sizeof buf)) {
                if (gpu_source_ >= 0) return -1;  // (it was readable a moment ago: a hiccup)
                continue;
            }
            int value = -1;
            if (k == 1) {  // "busy total": cycles in the last sample window
                unsigned long long busy = 0, total = 0;
                if (sscanf(buf, "%llu %llu", &busy, &total) == 2) value = total ? static_cast<int>(busy * 100 / total) : 0;
            } else {
                value = atoi(buf);
            }
            if (value < 0) continue;
            if (gpu_source_ < 0) NVN_LOG("hud: GPU load from %s\n", kPaths[k]);
            gpu_source_ = k;
            return std::min(value, 100);
        }
        if (gpu_source_ == -2) NVN_LOG("hud: this phone doesn't let apps read the GPU load\n");
        gpu_source_ = -1;
        return -1;
    }
    // Everything the lines show, twice a second (a few small reads: nothing next to a frame)
    void sample(int64_t now) {
        if (sampled_at_ && now - sampled_at_ < 500'000'000) return;
        char buf[512];
        uint64_t ticks = 0;
        if (read_file("/proc/self/stat", buf, sizeof buf)) {
            // (after the name in brackets: state, then 10 fields, then utime and stime)
            if (const char* p = strrchr(buf, ')')) {
                unsigned long ut = 0, st = 0;
                if (sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &ut, &st) == 2) ticks = ut + st;
            }
        }
        if (sampled_at_ && ticks >= cpu_ticks_) {
            static const double hz = static_cast<double>(sysconf(_SC_CLK_TCK));
            static const double cores = static_cast<double>(std::max(1L, sysconf(_SC_NPROCESSORS_CONF)));
            const double busy = static_cast<double>(ticks - cpu_ticks_) / hz, wall = (now - sampled_at_) / 1e9;
            cpu_ = static_cast<int>(std::min(100.0, 100.0 * busy / (wall * cores)) + 0.5);
        }
        cpu_ticks_ = ticks;
        sampled_at_ = now;
        if (!NVN_FLAG("no_hud_gpu")) gpu_ = gpu_busy();
        if (read_file("/proc/self/statm", buf, sizeof buf)) {
            unsigned long size = 0, resident = 0;
            if (sscanf(buf, "%lu %lu", &size, &resident) == 2)
                ram_app_ = static_cast<float>(resident * static_cast<double>(getpagesize()) / 1073741824.0);
        }
        if (read_file("/proc/meminfo", buf, sizeof buf)) {
            unsigned long total = 0, available = 0;
            if (const char* t = strstr(buf, "MemTotal:")) sscanf(t + 9, "%lu", &total);
            if (const char* a = strstr(buf, "MemAvailable:")) sscanf(a + 13, "%lu", &available);
            if (total) ram_total_ = total / 1048576.0f, ram_used_ = (total - std::min(total, available)) / 1048576.0f;
        }
        // The game's frames: their average length over the last half second or so, and the 1 % low (the fps of the
        // slowest 1 % of the last 300)
        if (!intervals_.empty()) {
            const size_t n = std::min<size_t>(intervals_.size(), 15);
            double sum = 0;
            for (size_t k = intervals_.size() - n; k < intervals_.size(); k++) sum += intervals_[k];
            frame_ms_ = static_cast<float>(sum / n);
            std::vector<double> sorted(intervals_.begin(), intervals_.end());
            const size_t at = sorted.size() - 1 - sorted.size() / 100;
            std::nth_element(sorted.begin(), sorted.begin() + at, sorted.end());
            low_fps_ = sorted[at] > 0 ? static_cast<float>(1000.0 / sorted[at]) : 0.0f;
        }
    }
    // The box: the FPS (in its colour) and each line that's on. bw, bh: the part of the buffer drawn.
    void draw_stats(Rgba* px, bool bgra, uint32_t* bw, uint32_t* bh) {
        if (last_real_ - text_at_ > 250000000 || !text_at_) {
            text_at_ = last_real_;
            shown_ = static_cast<int>(reals_.size() + generated_.size());
        }
        struct Line {
            char text[40];
            Rgba color;
        };
        Line lines[kStatsLines];
        int n = 0;
        const int target = generated_.empty() ? 30 : 60;
        const Rgba fps_color = shown_ >= target - 1 ? kGood : shown_ >= target * 5 / 6 ? kWarn : kBad;
        if (generated_.empty()) snprintf(lines[n].text, sizeof lines[n].text, "%d FPS", std::min(shown_, 999));
        else snprintf(lines[n].text, sizeof lines[n].text, "%d FPS  %d REAL", std::min(shown_, 999),
                      static_cast<int>(reals_.size()));
        lines[n++].color = fps_color;
        if (!NVN_FLAG("no_hud_frametime")) {
            snprintf(lines[n].text, sizeof lines[n].text, "%.1f MS  1%% LOW %.0f", frame_ms_, low_fps_);
            lines[n++].color = kText;
        }
        if (!NVN_FLAG("no_hud_cpu")) {
            if (cpu_ >= 0) snprintf(lines[n].text, sizeof lines[n].text, "CPU %d%%", cpu_);
            else snprintf(lines[n].text, sizeof lines[n].text, "CPU --");
            lines[n++].color = cpu_ >= 85 ? kWarn : kText;
        }
        if (!NVN_FLAG("no_hud_gpu")) {
            if (gpu_ >= 0) snprintf(lines[n].text, sizeof lines[n].text, "GPU %d%%", gpu_);
            else snprintf(lines[n].text, sizeof lines[n].text, "GPU N/A");
            lines[n++].color = gpu_ >= 95 ? kWarn : gpu_ < 0 ? kDim : kText;
        }
        if (!NVN_FLAG("no_hud_ram")) {
            snprintf(lines[n].text, sizeof lines[n].text, "RAM %.1f GB  %.1f/%.1f", ram_app_, ram_used_, ram_total_);
            lines[n++].color = ram_total_ > 0 && ram_used_ > ram_total_ * 0.9f ? kWarn : kText;
        }
        if (!NVN_FLAG("no_hud_heat")) {
            // The chip's temperature (hottest CPU / GPU zone): red from 80 °C, as Peanuts Native; where the phone doesn't
            // let apps read it, Android's thermal headroom instead (100 % is where it starts to throttle hard)
            const int c = nvn::soc_celsius();
            if (c != INT_MIN) {
                snprintf(lines[n].text, sizeof lines[n].text, "TEMP %d^C", c);
                lines[n++].color = c >= 80 ? kBad : c >= 70 ? kWarn : kText;
            } else {
                const float h = nvn::thermal_headroom();
                if (h >= 0.0f) snprintf(lines[n].text, sizeof lines[n].text, "HEAT %d%%", static_cast<int>(h * 100.0f + 0.5f));
                else snprintf(lines[n].text, sizeof lines[n].text, "TEMP N/A");
                lines[n++].color = h >= 0.95f ? kBad : h >= 0.8f ? kWarn : h < 0.0f ? kDim : kText;
            }
        }
        if (!NVN_FLAG("no_hud_shaders")) {
            const int building = g_building.load(std::memory_order_relaxed);
            const int warm = g_warm_done.load(std::memory_order_relaxed), warm_total = g_warm_total.load(std::memory_order_relaxed);
            if (warm >= 0 && warm < warm_total) {  // the shader pack's warm-up running: how far
                snprintf(lines[n].text, sizeof lines[n].text, "SHADERS %d  PREP %d/%d", std::max(building, 0), warm, warm_total);
                lines[n++].color = kWarn;
            } else {
                snprintf(lines[n].text, sizeof lines[n].text, "SHADERS %d", std::max(building, 0));
                lines[n++].color = building > 0 ? kWarn : kDim;
            }
        }
        // Debug → Detailed log or GPU breadcrumbs left on: the game runs at a third of its speed or less with either,
        // which looks like stutter and a low frame rate. Said here, so it isn't taken for the port being slow.
        if (n < kStatsLines && (NVN_FLAG("registro") || NVN_FLAG("migas") || NVN_FLAG("migas_compute") ||
                                NVN_FLAG("migas_ligeras"))) {
            snprintf(lines[n].text, sizeof lines[n].text, "DEBUG ON  SLOW");
            lines[n++].color = kBad;
        }
        const int cell = cell_;                  // pixels per font dot (1, 2 or 3)
        const int cw = 6 * cell, lh = 10 * cell;  // character advance, line height
        const int pad = kStatsPad * cell / 2;
        int xs[kStatsLines] = {}, ys[kStatsLines] = {};
        int w = 0, h = 0;
        if (horizontal_) {  // one row: items side by side, those that don't fit in the buffer are left out
            int x = pad, used = 0;
            for (int k = 0; k < n; k++) {
                const int len = static_cast<int>(strlen(lines[k].text)) * cw;
                if (x + len + pad > static_cast<int>(kStatsW)) break;
                xs[k] = x;
                ys[k] = pad;
                x += len + 2 * cw;
                used++;
            }
            n = used;
            w = std::max(0, x - 2 * cw + pad);
            h = 7 * cell + 2 * pad;
        } else {
            size_t longest = 0;
            for (int k = 0; k < n; k++) longest = std::max(longest, strlen(lines[k].text));
            for (int k = 0; k < n; k++) xs[k] = pad, ys[k] = pad + k * lh;
            w = std::min<int>(kStatsW, static_cast<int>(longest) * cw - cell + 2 * pad);
            h = std::min<int>(kStatsH, n * lh + 2 * pad - 3 * cell);
        }
        w = std::min<int>(w, kStatsW);
        h = std::min<int>(h, kStatsH);
        for (int y = 0; y < h; y++) row_min_[y] = 0x7fff, row_max_[y] = -1;
        const auto put = [&](int x, int y, Rgba c) {
            if (x < 0 || y < 0 || x >= w || y >= h) return;
            px[y * static_cast<int>(kStatsW) + x] = bgra ? Rgba{c.b, c.g, c.r, c.a} : c;
        };
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) put(x, y, kBack);
        for (int k = 0; k < n; k++) {
            int x = xs[k];
            const int y = ys[k];
            for (const char* s = lines[k].text; *s; s++, x += cw) {
                const Glyph* g = nullptr;
                for (const Glyph& f : kFont)
                    if (f.c == *s) g = &f;
                if (!g) continue;  // (a space)
                for (int r = 0; r < 7; r++)
                    for (int b = 0; b < 5; b++)
                        if (g->rows[r] & (0x10 >> b))
                            for (int yy = 0; yy < cell; yy++)
                                for (int xx = 0; xx < cell; xx++) {
                                    put(x + b * cell + xx, y + r * cell + yy, lines[k].color);
                                    const int py = y + r * cell + yy, px_ = x + b * cell + xx;
                                    if (py >= 0 && py < h && px_ >= 0 && px_ < w) {
                                        row_min_[py] = std::min<int16_t>(row_min_[py], static_cast<int16_t>(px_));
                                        row_max_[py] = std::max<int16_t>(row_max_[py], static_cast<int16_t>(px_));
                                    }
                                }
            }
        }
        *bw = static_cast<uint32_t>(w);
        *bh = static_cast<uint32_t>(h);
    }

    void draw(Rgba* px, bool bgra) {
        const auto put = [&](int x, int y, Rgba c) {
            if (x < 0 || y < 0 || x >= static_cast<int>(kW) || y >= static_cast<int>(kH)) return;
            px[y * kW + x] = bgra ? Rgba{c.b, c.g, c.r, c.a} : c;
        };
        const auto rect = [&](int x0, int y0, int w, int h, Rgba c) {
            for (int y = y0; y < y0 + h; y++)
                for (int x = x0; x < x0 + w; x++) put(x, y, c);
        };
        const auto text = [&](int x, int y, int scale, const char* s, Rgba c) {
            for (; *s; s++, x += 6 * scale) {
                const Glyph* g = nullptr;
                for (const Glyph& f : kFont)
                    if (f.c == *s) g = &f;
                if (!g) continue;
                for (int r = 0; r < 7; r++)
                    for (int b = 0; b < 5; b++)
                        if (g->rows[r] & (0x10 >> b)) rect(x + b * scale, y + r * scale, scale, scale, c);
            }
        };
        rect(0, 0, kW, kH, kBack);

        // El número cambia cuatro veces por segundo, para que se pueda leer.
        if (last_real_ - text_at_ > 250000000 || !text_at_) {
            text_at_ = last_real_;
            shown_ = static_cast<int>(reals_.size() + generated_.size());
        }
        // Verde a su ritmo (30, o 60 con LSFG), amarillo si se queda corto, rojo si va mal.
        const int target = generated_.empty() ? 30 : 60;
        const Rgba color = shown_ >= target - 1 ? kGood : shown_ >= target * 5 / 6 ? kWarn : kBad;
        char line[8];
        snprintf(line, sizeof line, "%d", std::min(shown_, 99));
        const int width = static_cast<int>(strlen(line)) * 6 * 3 - 3;
        text((static_cast<int>(kW) - width) / 2, 3, 3, line, color);
    }

    std::vector<Buffer> buffers_, stats_buffers_;
    uint32_t next_ = 0, stats_next_ = 0;
    // What the overlay's lines show, read twice a second (sample)
    int64_t sampled_at_ = 0;
    uint64_t cpu_ticks_ = 0;  // the process's user + system time, in clock ticks, at sampled_at_
    int cpu_ = -1, gpu_ = -1, gpu_source_ = -2;  // % (-1: can't be read here); gpu_source_ -2: not looked yet
    float ram_app_ = 0.0f, ram_used_ = 0.0f, ram_total_ = 0.0f;  // GB
    float frame_ms_ = 0.0f, low_fps_ = 0.0f;
    bool failed_ = false;
    bool hidden_ = false, flag_ = false, flag_seen_ = false;  // the counter off; what no_fps said last
    std::deque<double> intervals_;          // ms entre frames reales (para el 1 % más lento, si vuelve a hacer falta)
    std::deque<int64_t> reals_, generated_;  // en el último segundo
    int64_t last_real_ = 0, text_at_ = 0;
    int shown_ = 0;
};

Hud g_hud;

}  // namespace

void real_frame(int64_t now_ns) { g_hud.real_frame(now_ns); }
void shader_queued() { g_building.fetch_add(1, std::memory_order_relaxed); }
void shader_done() { g_building.fetch_sub(1, std::memory_order_relaxed); }
void warmup_progress(int done, int total) {
    g_warm_total.store(total, std::memory_order_relaxed);
    g_warm_done.store(done, std::memory_order_relaxed);
}
void generated_frame() { g_hud.generated_frame(); }
void record(VkCommandBuffer cmd, VkImage image, VkExtent2D extent, VkFormat format) {
    g_hud.record(cmd, image, extent, format);
}

}  // namespace nvn::hud

// ---- thermal headroom (the overlay's HEAT line): AThermal from libandroid.so, looked up at run time ----------------------

namespace nvn {

namespace {
struct AThermalManager;
std::atomic<float> g_headroom{-1.0f};
}  // namespace

float thermal_headroom() {
    static const bool started = [] {
        std::thread([] {
            pthread_setname_np(pthread_self(), "Thermal");
            void* lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
            auto acquire = lib ? reinterpret_cast<AThermalManager* (*)()>(dlsym(lib, "AThermal_acquireManager")) : nullptr;
            auto headroom = lib ? reinterpret_cast<float (*)(AThermalManager*, int)>(dlsym(lib, "AThermal_getThermalHeadroom"))
                                : nullptr;
            AThermalManager* m = acquire && headroom ? acquire() : nullptr;
            NVN_LOG("thermal headroom: %s\n", m ? "yes" : "no (Android older than 12)");
            if (!m) return;
            for (;;) {
                const float h = headroom(m, 0);  // (now, not a forecast: forecasts are less accurate)
                if (h == h) g_headroom.store(h, std::memory_order_relaxed);  // (NaN: too soon, or not on this phone)
                timespec ts{11, 0};
                nanosleep(&ts, nullptr);
            }
        }).detach();
        return true;
    }();
    (void)started;
    return g_headroom.load(std::memory_order_relaxed);
}

// ---- the chip's temperature (the overlay's TEMP line): /sys/class/thermal ------------------------------------------------
// The zones whose type names a CPU or GPU sensor (Qualcomm cpu-1-0-usr / gpuss-0, MediaTek mtktscpu / soc_max / gpu,
// Exynos and Tensor BIG / MID / LITTLE / G3D; not the skin, battery, charger, modem or trip points), found once; each
// read every 2 s and the hottest shown. A value over 1000 is millidegrees; 200 °C or more, or below -40, is no reading.
namespace {
bool cpu_or_gpu_zone(std::string t) {
    for (char& ch : t) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
    for (const char* no : {"trip", "skin", "batt", "charg", "usb", "modem", "pa_", "pmic", "xo", "wifi", "camera", "flash"})
        if (t.find(no) != std::string::npos) return false;
    for (const char* yes : {"cpu", "gpu", "g3d", "soc", "big", "mid", "little", "tsens", "apc", "cluster"})
        if (t.find(yes) != std::string::npos) return true;
    return false;
}

int zone_celsius(const char* path) {
    char buf[32] = {};
    FILE* f = fopen(path, "r");
    if (!f) return INT_MIN;
    const size_t got = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    if (!got) return INT_MIN;
    char* end = nullptr;
    long v = strtol(buf, &end, 10);
    if (end == buf) return INT_MIN;
    if (v > 1000 || v < -1000) v /= 1000;
    return v < 200 && v > -40 ? static_cast<int>(v) : INT_MIN;
}

std::atomic<int> g_celsius{INT_MIN};
}  // namespace

int soc_celsius() {
    static const bool started = [] {
        std::thread([] {
            pthread_setname_np(pthread_self(), "Thermal");
            std::vector<std::string> zones;
            std::string names;
            for (int i = 0; i < 200 && zones.size() < 64; i++) {
                char type_path[64], temp_path[64], type[64] = {};
                snprintf(type_path, sizeof type_path, "/sys/class/thermal/thermal_zone%d/type", i);
                snprintf(temp_path, sizeof temp_path, "/sys/class/thermal/thermal_zone%d/temp", i);
                FILE* f = fopen(type_path, "r");
                if (!f) {
                    if (access(temp_path, F_OK) != 0) break;  // (a zone whose type can't be read, past the last one)
                    continue;
                }
                const size_t got = fread(type, 1, sizeof type - 1, f);
                fclose(f);
                std::string t(type, got);
                while (!t.empty() && (t.back() == '\n' || t.back() == ' ')) t.pop_back();
                if (!cpu_or_gpu_zone(t) || zone_celsius(temp_path) == INT_MIN) continue;
                zones.push_back(temp_path);
                if (names.size() < 160) names += (names.empty() ? "" : ", ") + t;
            }
            if (zones.empty()) {
                NVN_LOG("hud: the phone doesn't let apps read the chip's temperature: the overlay shows the thermal headroom\n");
                return;
            }
            NVN_LOG("hud: chip temperature from %zu thermal zones (%s)\n", zones.size(), names.c_str());
            for (;;) {
                int hottest = INT_MIN;
                for (const std::string& z : zones) hottest = std::max(hottest, zone_celsius(z.c_str()));
                g_celsius.store(hottest, std::memory_order_relaxed);
                timespec ts{2, 0};
                nanosleep(&ts, nullptr);
            }
        }).detach();
        return true;
    }();
    (void)started;
    return g_celsius.load(std::memory_order_relaxed);
}

}  // namespace nvn
