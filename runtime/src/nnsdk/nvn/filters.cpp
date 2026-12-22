// Picture filters when presenting (see filters.h). On the presenting thread, with executor_mutex() held by the caller
// (the game's frames) or g_present_mutex (frame generation's): one Filters each, as their pictures differ in size, and
// one choice for both, so a generated frame looks like the real ones around it.

#include "nnsdk/nvn/filters.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <mutex>

#include "nnsdk/ini.h"
#include "nnsdk/nvn/nvn.h"
#include "nnsdk/nvn/shaders/spirv.h"

namespace nvn::filters {
namespace {

uint32_t find_memory(uint32_t bits, VkMemoryPropertyFlags props) {
    const VkPhysicalDeviceMemoryProperties& m = vk()->memory;
    for (uint32_t k = 0; k < m.memoryTypeCount; k++)
        if ((bits & (1u << k)) && (m.memoryTypes[k].propertyFlags & props) == props) return k;
    return UINT32_MAX;
}

// The menu's choice, read again when mhs3.ini changes (looked at once a second): picture_filter = 1..8 and
// filter_strength. mhs3.ini from before has filter = 1..11 (the Winlator presets): each goes to the nearest of these.
struct Choice {
    int effect = 0;
    float strength = 0.65f;
};

constexpr int kEffects = 9;

Choice choice() {
    static std::mutex m;
    static Choice current;
    static long long stamp_seen = -1;
    static std::chrono::steady_clock::time_point checked{};
    std::lock_guard lock(m);
    const auto now = std::chrono::steady_clock::now();
    if (checked != std::chrono::steady_clock::time_point{} && now - checked < std::chrono::seconds(1)) return current;
    checked = now;
    const long long stamp = nnsdk::ini::stamp();
    if (stamp == stamp_seen) return current;
    stamp_seen = stamp;
    const nnsdk::ini::Values values = nnsdk::ini::read();
    auto number = [&](const char* name, float fallback) {
        const auto it = values.find(name);
        return it != values.end() ? strtof(it->second.c_str(), nullptr) : fallback;
    };
    int effect = static_cast<int>(number("picture_filter", -1));
    if (effect < 0) {
        // Game Clarity, Cinematic, Vivid, Competitive, Adaptive Sharpen, Filmic, Arcade, Retro CRT, Upscale Sharp,
        // Pixel Clean, Anime Edge, Cartoon -> Clarity, Cinematic, Vivid, Bright, Sharpen, Cinematic, Vivid, off, Sharpen, off,
        // Sharpen, Cartoon
        static constexpr int kOld[13] = {0, 3, 5, 4, 6, 2, 5, 4, 0, 2, 0, 2, 9};
        const int old = static_cast<int>(number("filter", 0));
        effect = old >= 1 && old <= 12 ? kOld[old] : 0;
    }
    Choice next;
    next.effect = effect >= 1 && effect <= kEffects ? effect : 0;
    next.strength = std::clamp(number("filter_strength", 65) / 100.0f, 0.0f, 1.0f);
    if (next.effect != current.effect || next.strength != current.strength)
        NVN_LOG("filters: %d at %.0f %%\n", next.effect, next.strength * 100);
    current = next;
    return current;
}

class Filters {
public:
    bool apply(VkCommandBuffer cmd, VkImageView src, VkFormat format, VkExtent2D extent, VkImage& image, VkImageView& view) {
        const Choice now = choice();
        effect_ = now.effect;
        strength_ = now.strength;
        if (effect_ <= 0 || failed_ || !src || format != VK_FORMAT_R8G8B8A8_UNORM || !extent.width || !extent.height)
            return false;
        if (!setup() || !target(extent)) return false;

        // What the game drew (and last frame's reads of out_) before this.
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
        if (pending_layout_) {  // the first time: from UNDEFINED to GENERAL
            pending_layout_ = false;
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = out_.image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &b);
        }
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
        VkDescriptorImageInfo in{sampler_, src, VK_IMAGE_LAYOUT_GENERAL}, store{VK_NULL_HANDLE, out_.view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
        w[0].dstBinding = 0;
        w[0].descriptorCount = 1;
        w[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[0].pImageInfo = &in;
        w[1].dstBinding = 1;
        w[1].descriptorCount = 1;
        w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w[1].pImageInfo = &store;
        push_(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 2, w);
        struct {
            int32_t effect;
            float strength, width, height;
        } constants{effect_, strength_, static_cast<float>(extent.width), static_cast<float>(extent.height)};
        vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof constants, &constants);
        vkCmdDispatch(cmd, (extent.width + 7) / 8, (extent.height + 7) / 8, 1);

        // For FSR (a compute shader) or the blit (a transfer).
        VkMemoryBarrier rw{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        rw.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        rw.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &rw, 0, nullptr, 0,
                             nullptr);
        image = out_.image;
        view = out_.view;
        return true;
    }

private:
    struct Image {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
    };

    bool fail(const char* why) {
        NVN_LOG("filters: %s; the picture goes out without them\n", why);
        failed_ = true;
        return false;
    }

    bool setup() {
        if (pipeline_) return true;
#ifndef HAVE_filters_SPV
        return fail("not built in (tools/shaders.sh)");
#else
        VkContext* c = vk();
        if (!c->push_descriptor) return fail("no VK_KHR_push_descriptor");
        push_ = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(vkGetDeviceProcAddr(c->device, "vkCmdPushDescriptorSetKHR"));
        if (!push_) return fail("no vkCmdPushDescriptorSetKHR");
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = VK_FILTER_LINEAR;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vkCreateSampler(c->device, &si, nullptr, &sampler_) != VK_SUCCESS) return fail("vkCreateSampler");
        const VkDescriptorSetLayoutBinding b[2] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
        VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        dl.bindingCount = 2;
        dl.pBindings = b;
        if (vkCreateDescriptorSetLayout(c->device, &dl, nullptr, &set_layout_) != VK_SUCCESS)
            return fail("vkCreateDescriptorSetLayout");
        const VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &set_layout_;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &pc;
        if (vkCreatePipelineLayout(c->device, &pl, nullptr, &layout_) != VK_SUCCESS) return fail("vkCreatePipelineLayout");
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = sizeof k_filters_spv;
        mi.pCode = k_filters_spv;
        VkShaderModule module;
        if (vkCreateShaderModule(c->device, &mi, nullptr, &module) != VK_SUCCESS) return fail("vkCreateShaderModule");
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = module;
        ci.stage.pName = "main";
        ci.layout = layout_;
        const VkResult r = vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline_);
        vkDestroyShaderModule(c->device, module, nullptr);
        if (r != VK_SUCCESS) return fail("vkCreateComputePipelines");
        NVN_LOG("filters: ready\n");
        return true;
#endif
    }

    // The filtered picture, the size of the game's (made again if that changes).
    bool target(VkExtent2D extent) {
        if (out_.image && extent_.width == extent.width && extent_.height == extent.height) return true;
        VkContext* c = vk();
        if (out_.image) {  // (rare: a new size, or frame generation turned on with another. The GPU may still read the old one)
            vkDeviceWaitIdle(c->device);
            vkDestroyImageView(c->device, out_.view, nullptr);
            vkDestroyImage(c->device, out_.image, nullptr);
            vkFreeMemory(c->device, out_.memory, nullptr);
            out_ = {};
        }
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = VK_FORMAT_R8G8B8A8_UNORM;
        ii.extent = {extent.width, extent.height, 1};
        ii.mipLevels = ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(c->device, &ii, nullptr, &out_.image) != VK_SUCCESS) return fail("vkCreateImage");
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(c->device, out_.image, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = find_memory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(c->device, &ai, nullptr, &out_.memory) != VK_SUCCESS ||
            vkBindImageMemory(c->device, out_.image, out_.memory, 0) != VK_SUCCESS)
            return fail("no memory for its image");
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = out_.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = VK_FORMAT_R8G8B8A8_UNORM;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(c->device, &vi, nullptr, &out_.view) != VK_SUCCESS) return fail("vkCreateImageView");
        extent_ = extent;
        pending_layout_ = true;
        return true;
    }

    bool failed_ = false, pending_layout_ = false;
    int effect_ = 0;
    float strength_ = 0.65f;
    PFN_vkCmdPushDescriptorSetKHR push_ = nullptr;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    Image out_;
    VkExtent2D extent_{};
};

Filters g_filters, g_generated;

}  // namespace

bool apply(VkCommandBuffer cmd, VkImageView src, VkFormat format, VkExtent2D extent, VkImage& image, VkImageView& view) {
    return g_filters.apply(cmd, src, format, extent, image, view);
}

bool apply_generated(VkCommandBuffer cmd, VkImageView src, VkFormat format, VkExtent2D extent, VkImage& image,
                     VkImageView& view) {
    return g_generated.apply(cmd, src, format, extent, image, view);
}

}  // namespace nvn::filters
