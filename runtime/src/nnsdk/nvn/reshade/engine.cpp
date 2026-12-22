// ReShade effects on the finished picture (see engine.h). Every image of ours stays in VK_IMAGE_LAYOUT_GENERAL, and
// the passes are ordered with full memory barriers: a handful of passes a frame, so simple beats clever here.

#include "nnsdk/nvn/reshade/engine.h"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <random>
#include <unordered_map>

#include "effect_codegen.hpp"
#include "effect_parser.hpp"
#include "effect_preprocessor.hpp"

namespace nvn::reshade {

namespace {

constexpr uint32_t kRing = 4;  // uniform buffer copies: one per frame the GPU may still be reading
// The ReShade version effects see in __RESHADE__ (6.3.0): some check it for features this compiler has
constexpr int kReShadeVersion = 60300;
constexpr int kRendererVulkan = 0x20000;

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= s.size()) {
        const size_t end = s.find(sep, start);
        const std::string part = trim(s.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (!part.empty()) out.push_back(part);
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return out;
}

std::string base_name(const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

bool is_file(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

// A ReShade preset: [section] -> key -> value ("" is the part before the first section)
using Ini = std::map<std::string, std::map<std::string, std::string>>;

Ini read_ini(const std::string& path) {
    Ini ini;
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return ini;
    std::string section;
    char buf[8192];
    while (fgets(buf, sizeof buf, f)) {
        std::string line = trim(buf);
        if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF) line = line.substr(3);  // (UTF-8 BOM)
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line[0] == '[') {
            const size_t end = line.find(']');
            section = trim(line.substr(1, end == std::string::npos ? std::string::npos : end - 1));
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        ini[section][trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
    }
    fclose(f);
    return ini;
}

const std::string* ini_value(const Ini& ini, const std::string& section, const std::string& key) {
    const auto s = ini.find(section);
    if (s == ini.end()) return nullptr;
    const auto k = s->second.find(key);
    return k == s->second.end() ? nullptr : &k->second;
}

// Every file under the library, by lower-case name (and by lower-case path from the library), and the folders that
// hold .fx / .fxh files: the include paths.
struct Library {
    std::string root;
    std::unordered_multimap<std::string, std::string> by_name;
    std::unordered_map<std::string, std::string> by_path;
    std::vector<std::string> include_dirs;

    void scan(const std::string& dir, const std::string& rel, int depth) {
        if (depth > 12) return;
        DIR* d = opendir(dir.c_str());
        if (!d) return;
        bool shaders = false;
        std::vector<std::string> subdirs;
        while (const dirent* e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            const std::string path = dir + "/" + e->d_name;
            const std::string r = rel.empty() ? e->d_name : rel + "/" + e->d_name;
            struct stat st;
            if (stat(path.c_str(), &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) {
                subdirs.push_back(e->d_name);
            } else if (S_ISREG(st.st_mode)) {
                const std::string name = lower(e->d_name);
                by_name.emplace(name, path);
                by_path.emplace(lower(r), path);
                if (name.size() > 3 && (name.compare(name.size() - 3, 3, ".fx") == 0 ||
                                        (name.size() > 4 && name.compare(name.size() - 4, 4, ".fxh") == 0)))
                    shaders = true;
            }
        }
        closedir(d);
        if (shaders) include_dirs.push_back(dir);
        std::sort(subdirs.begin(), subdirs.end());
        for (const std::string& s : subdirs) scan(dir + "/" + s, rel.empty() ? s : rel + "/" + s, depth + 1);
    }

    // A file the preset or an effect names: as a path from the library, else by its name anywhere in it (the first
    // in path order when there are several)
    std::string find(const std::string& name, const std::string& near = {}) const {
        std::string n = name;
        std::replace(n.begin(), n.end(), '\\', '/');
        if (!near.empty() && is_file(near + "/" + n)) return near + "/" + n;
        if (const auto it = by_path.find(lower(n)); it != by_path.end()) return it->second;
        const auto range = by_name.equal_range(lower(base_name(n)));
        std::string best;
        for (auto it = range.first; it != range.second; ++it)
            if (best.empty() || it->second < best) best = it->second;
        return best;
    }
};

std::string annotation_string(const std::vector<reshadefx::annotation>& list, const char* name) {
    for (const auto& a : list)
        if (a.name == name && a.type.base == reshadefx::type::t_string) return a.value.string_data;
    return {};
}

double annotation_number(const std::vector<reshadefx::annotation>& list, const char* name, unsigned index,
                         double fallback) {
    for (const auto& a : list) {
        if (a.name != name) continue;
        if (index >= 16) return fallback;
        if (a.type.is_floating_point()) return a.value.as_float[index];
        if (a.type.is_signed()) return a.value.as_int[index];
        if (a.type.is_numeric()) return a.value.as_uint[index];
        return fallback;
    }
    return fallback;
}

VkFormat vk_format(reshadefx::texture_format f) {
    using F = reshadefx::texture_format;
    switch (f) {
        case F::r8: return VK_FORMAT_R8_UNORM;
        case F::r16f: return VK_FORMAT_R16_SFLOAT;
        case F::r16: return VK_FORMAT_R16_UNORM;
        case F::r32f: return VK_FORMAT_R32_SFLOAT;
        case F::r32u: return VK_FORMAT_R32_UINT;
        case F::r32i: return VK_FORMAT_R32_SINT;
        case F::rg8: return VK_FORMAT_R8G8_UNORM;
        case F::rg16f: return VK_FORMAT_R16G16_SFLOAT;
        case F::rg16: return VK_FORMAT_R16G16_UNORM;
        case F::rg32f: return VK_FORMAT_R32G32_SFLOAT;
        case F::rgba8: return VK_FORMAT_R8G8B8A8_UNORM;
        case F::rgba16f: return VK_FORMAT_R16G16B16A16_SFLOAT;
        case F::rgba16: return VK_FORMAT_R16G16B16A16_UNORM;
        case F::rgba32f: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case F::rgba32u: return VK_FORMAT_R32G32B32A32_UINT;
        case F::rgba32i: return VK_FORMAT_R32G32B32A32_SINT;
        case F::rgb10a2: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        case F::rg11b10f: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        default: return VK_FORMAT_UNDEFINED;
    }
}

// A format the GPU can't use the way the texture needs: the nearest one it can (16-bit UNORM is optional on phones)
VkFormat fallback_format(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R16_UNORM: return VK_FORMAT_R16_SFLOAT;
        case VK_FORMAT_R16G16_UNORM: return VK_FORMAT_R16G16_SFLOAT;
        case VK_FORMAT_R16G16B16A16_UNORM: return VK_FORMAT_R16G16B16A16_SFLOAT;
        case VK_FORMAT_R32G32_SFLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return VK_FORMAT_R16G16B16A16_SFLOAT;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return VK_FORMAT_R16G16B16A16_SFLOAT;
        case VK_FORMAT_R8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_R8G8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
        default: return VK_FORMAT_UNDEFINED;
    }
}

VkBlendFactor vk_blend(reshadefx::blend_factor f) {
    using B = reshadefx::blend_factor;
    switch (f) {
        case B::zero: return VK_BLEND_FACTOR_ZERO;
        case B::one: return VK_BLEND_FACTOR_ONE;
        case B::source_color: return VK_BLEND_FACTOR_SRC_COLOR;
        case B::one_minus_source_color: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case B::dest_color: return VK_BLEND_FACTOR_DST_COLOR;
        case B::one_minus_dest_color: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case B::source_alpha: return VK_BLEND_FACTOR_SRC_ALPHA;
        case B::one_minus_source_alpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case B::dest_alpha: return VK_BLEND_FACTOR_DST_ALPHA;
        case B::one_minus_dest_alpha: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    }
    return VK_BLEND_FACTOR_ONE;
}

VkBlendOp vk_blend_op(reshadefx::blend_op o) {
    using O = reshadefx::blend_op;
    switch (o) {
        case O::add: return VK_BLEND_OP_ADD;
        case O::subtract: return VK_BLEND_OP_SUBTRACT;
        case O::reverse_subtract: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case O::min: return VK_BLEND_OP_MIN;
        case O::max: return VK_BLEND_OP_MAX;
    }
    return VK_BLEND_OP_ADD;
}

VkPrimitiveTopology vk_topology(reshadefx::primitive_topology t) {
    using T = reshadefx::primitive_topology;
    switch (t) {
        case T::point_list: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        case T::line_list: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case T::line_strip: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
        case T::triangle_list: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        case T::triangle_strip: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    }
    return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

VkSamplerAddressMode vk_address(reshadefx::texture_address_mode m) {
    using A = reshadefx::texture_address_mode;
    switch (m) {
        case A::wrap: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case A::mirror: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case A::clamp: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case A::border: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    }
    return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
}

// A little DDS reader: uncompressed 32-bit RGBA / BGRA only (the rest goes through the image loader, which says no)
bool load_dds(const std::string& path, uint32_t width, uint32_t height, std::vector<uint8_t>& rgba) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    uint8_t header[128];
    const bool ok = fread(header, 1, sizeof header, f) == sizeof header && memcmp(header, "DDS ", 4) == 0;
    if (!ok) {
        fclose(f);
        return false;
    }
    auto u32 = [&](size_t at) { return header[at] | header[at + 1] << 8 | header[at + 2] << 16 | uint32_t(header[at + 3]) << 24; };
    const uint32_t h = u32(12), w = u32(16), pf_flags = u32(80), bits = u32(88), rmask = u32(92);
    if (!(pf_flags & 0x40) || bits != 32 || !w || !h) {  // DDPF_RGB, 32 bpp
        fclose(f);
        return false;
    }
    std::vector<uint8_t> src(size_t(w) * h * 4);
    const bool read = fread(src.data(), 1, src.size(), f) == src.size();
    fclose(f);
    if (!read) return false;
    const bool bgra = rmask == 0x00FF0000;
    rgba.assign(size_t(width) * height * 4, 0);
    for (uint32_t y = 0; y < height; y++)
        for (uint32_t x = 0; x < width; x++) {  // (nearest, when the texture's size differs)
            const uint8_t* p = &src[(size_t(y * h / height) * w + x * w / width) * 4];
            uint8_t* q = &rgba[(size_t(y) * width + x) * 4];
            q[0] = bgra ? p[2] : p[0];
            q[1] = p[1];
            q[2] = bgra ? p[0] : p[2];
            q[3] = p[3];
        }
    return true;
}

}  // namespace

struct Engine::State {
    Gpu gpu;
    VkPhysicalDeviceProperties props{};
    VkPhysicalDeviceMemoryProperties memory{};
    Logger log;
    std::string summary;
    bool loaded = false;
    uint32_t width = 0, height = 0;
    uint64_t frame = 0;
    double timer_ms = 0;
    std::mt19937 rng{12345};

    struct Image {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t width = 1, height = 1, levels = 1;
        VkImageView view = VK_NULL_HANDLE;        // all levels, UNORM (or its own format)
        VkImageView view_srgb = VK_NULL_HANDLE;   // all levels, sRGB (RGBA8 only)
        VkImageView target = VK_NULL_HANDLE;      // level 0, for render passes
        VkImageView target_srgb = VK_NULL_HANDLE;
        std::vector<VkImageView> level_views;     // one per level, for storage
        bool mip_blit = false;                    // the GPU can blit it (mipmaps)
        std::vector<uint8_t> upload;              // a texture's picture, uploaded on the first record()
        bool fresh = true;                        // still UNDEFINED: cleared on the first record()
    };

    struct Pass {
        bool compute = false;
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkRenderPass render_pass = VK_NULL_HANDLE;
        VkFramebuffer framebuffer = VK_NULL_HANDLE;
        VkDescriptorSet samplers = VK_NULL_HANDLE, storages = VK_NULL_HANDLE;
        uint32_t width = 0, height = 0, groups_z = 1, vertices = 3, targets = 0;
        bool to_back = false, clear = false;
        std::vector<Image*> mipmaps;  // written with more than one level: mipmaps made after the pass
    };

    struct Uniform {
        reshadefx::uniform info;
        enum class Source { none, frametime, framecount, random, pingpong, date, timer, zero } source = Source::none;
    };

    struct Effect {
        std::string file, name;
        reshadefx::effect_module module;
        std::vector<Uniform> uniforms;
        std::vector<uint8_t> data;
        VkDeviceSize stride = 0;
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory buffer_memory = VK_NULL_HANDLE;
        uint8_t* mapped = nullptr;
        VkDescriptorSetLayout layouts[3] = {};
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        VkDescriptorSet ubo_set = VK_NULL_HANDLE;
        std::vector<VkSampler> samplers;
        std::vector<Image*> textures;  // by module.textures index (nullptr: a semantic one, see view_of)
        std::vector<std::vector<Pass>> techniques;
        std::vector<std::string> technique_names;
    };

    std::vector<std::unique_ptr<Image>> images;
    std::unordered_map<std::string, Image*> shared;  // textures by unique name, shared between effects as in ReShade
    std::vector<std::unique_ptr<Effect>> effects;
    struct Run {
        Effect* effect;
        size_t technique;
    };
    std::vector<Run> order;
    Image back, color, blank;

    void say(const std::string& line) {
        if (log) log(line);
    }

    uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) const {
        for (uint32_t i = 0; i < memory.memoryTypeCount; i++)
            if ((bits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & want) == want) return i;
        return UINT32_MAX;
    }

    VkFormatFeatureFlags features(VkFormat f) const {
        VkFormatProperties p{};
        vkGetPhysicalDeviceFormatProperties(gpu.physical, f, &p);
        return p.optimalTilingFeatures;
    }

    bool make_view(VkImage image, VkFormat format, uint32_t base, uint32_t count, VkImageView& view) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, base, count, 0, 1};
        return vkCreateImageView(gpu.device, &vi, nullptr, &view) == VK_SUCCESS;
    }

    bool make_image(Image& im, VkFormat format, uint32_t w, uint32_t h, uint32_t levels, bool target, bool storage) {
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                          (target ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT : 0) |
                                          (storage ? VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT : 0);
        for (int tries = 0; (features(format) & need) != need; tries++) {
            const VkFormat next = fallback_format(format);
            if (next == VK_FORMAT_UNDEFINED || tries > 3) return false;
            format = next;
        }
        w = std::max(w, 1u);
        h = std::max(h, 1u);
        uint32_t most = 1;
        while ((std::max(w, h) >> most) > 0) most++;
        levels = std::clamp(levels, 1u, most);
        const bool rgba8 = format == VK_FORMAT_R8G8B8A8_UNORM;
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.flags = rgba8 ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = format;
        ii.extent = {w, h, 1};
        ii.mipLevels = levels;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                   (target ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0) | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(gpu.device, &ii, nullptr, &im.image) != VK_SUCCESS) return false;
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(gpu.device, im.image, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (ai.memoryTypeIndex == UINT32_MAX) ai.memoryTypeIndex = memory_type(req.memoryTypeBits, 0);
        if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(gpu.device, &ai, nullptr, &im.memory) != VK_SUCCESS ||
            vkBindImageMemory(gpu.device, im.image, im.memory, 0) != VK_SUCCESS)
            return false;
        im.format = format;
        im.width = w;
        im.height = h;
        im.levels = levels;
        if (!make_view(im.image, format, 0, levels, im.view)) return false;
        if (rgba8 && !make_view(im.image, VK_FORMAT_R8G8B8A8_SRGB, 0, levels, im.view_srgb)) return false;
        if (target) {
            if (!make_view(im.image, format, 0, 1, im.target)) return false;
            if (rgba8 && (features(VK_FORMAT_R8G8B8A8_SRGB) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) &&
                !make_view(im.image, VK_FORMAT_R8G8B8A8_SRGB, 0, 1, im.target_srgb))
                return false;
        }
        if (storage) {
            im.level_views.resize(levels);
            for (uint32_t l = 0; l < levels; l++)
                if (!make_view(im.image, format, l, 1, im.level_views[l])) return false;
        }
        const VkFormatFeatureFlags blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                          VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        im.mip_blit = (features(format) & blit) == blit;
        im.fresh = true;
        return true;
    }

    void free_image(Image& im) {
        VkDevice d = gpu.device;
        for (VkImageView v : im.level_views) vkDestroyImageView(d, v, nullptr);
        for (VkImageView v : {im.view, im.view_srgb, im.target, im.target_srgb})
            if (v) vkDestroyImageView(d, v, nullptr);
        if (im.image) vkDestroyImage(d, im.image, nullptr);
        if (im.memory) vkFreeMemory(d, im.memory, nullptr);
        im = Image{};
    }

    void free_effect(Effect& e) {
        VkDevice d = gpu.device;
        for (auto& tech : e.techniques)
            for (Pass& p : tech) {
                if (p.pipeline) vkDestroyPipeline(d, p.pipeline, nullptr);
                if (p.framebuffer) vkDestroyFramebuffer(d, p.framebuffer, nullptr);
                if (p.render_pass) vkDestroyRenderPass(d, p.render_pass, nullptr);
            }
        for (VkSampler s : e.samplers)
            if (s) vkDestroySampler(d, s, nullptr);
        if (e.pool) vkDestroyDescriptorPool(d, e.pool, nullptr);
        if (e.layout) vkDestroyPipelineLayout(d, e.layout, nullptr);
        for (VkDescriptorSetLayout l : e.layouts)
            if (l) vkDestroyDescriptorSetLayout(d, l, nullptr);
        if (e.buffer) vkDestroyBuffer(d, e.buffer, nullptr);
        if (e.buffer_memory) vkFreeMemory(d, e.buffer_memory, nullptr);
    }

    void reset() {
        if (!gpu.device) return;
        if (loaded || !effects.empty() || !images.empty() || back.image) vkDeviceWaitIdle(gpu.device);
        for (auto& e : effects) free_effect(*e);
        effects.clear();
        for (auto& im : images) free_image(*im);
        images.clear();
        shared.clear();
        order.clear();
        free_image(back);
        free_image(color);
        free_image(blank);
        loaded = false;
        summary.clear();
    }

    // ---- uniforms ----------------------------------------------------------------------------------------------------

    // values (count of them, in the order of the type's components, row by row) into the uniform's storage, converted
    // to its type, with std140's 16-byte rows for arrays and matrices (as ReShade's set_uniform_value)
    void set(Effect& e, const reshadefx::uniform& u, const double* values, size_t count, size_t base = 0) {
        const reshadefx::type& t = u.type;
        const size_t array_length = t.is_array() ? t.array_length : 1;
        auto put = [&](size_t offset, double v) {
            if (u.offset + offset + 4 > e.data.size()) return;
            uint8_t* p = e.data.data() + u.offset + offset;
            if (t.is_floating_point()) {
                const float f = static_cast<float>(v);
                memcpy(p, &f, 4);
            } else if (t.is_boolean()) {
                const uint32_t b = v != 0 ? 1 : 0;
                memcpy(p, &b, 4);
            } else if (t.is_signed()) {
                const int32_t i = static_cast<int32_t>(v);
                memcpy(p, &i, 4);
            } else {
                const uint32_t i = static_cast<uint32_t>(std::max(v, 0.0));
                memcpy(p, &i, 4);
            }
        };
        size_t i = 0;
        if (t.is_matrix()) {
            for (size_t a = base; a < array_length; a++)
                for (size_t row = 0; row < t.rows; row++)
                    for (size_t col = 0; col < t.cols && i < count; col++, i++)
                        put((a * t.rows * 4 + row * 4 + col) * 4, values[i]);
        } else if (array_length > 1) {
            for (size_t a = base; a < array_length; a++)
                for (size_t row = 0; row < t.rows && i < count; row++, i++) put((a * 4 + row) * 4, values[i]);
        } else {
            for (; i < count && i < t.components(); i++) put(i * 4, values[i]);
        }
    }

    void get_floats(const Effect& e, const reshadefx::uniform& u, float* out, size_t count) {
        for (size_t i = 0; i < count; i++) {
            if (u.offset + i * 4 + 4 > e.data.size()) return;
            const uint8_t* p = e.data.data() + u.offset + i * 4;
            if (u.type.is_floating_point()) memcpy(&out[i], p, 4);
            else if (u.type.is_signed()) {
                int32_t v;
                memcpy(&v, p, 4);
                out[i] = static_cast<float>(v);
            } else {
                uint32_t v;
                memcpy(&v, p, 4);
                out[i] = static_cast<float>(v);
            }
        }
    }

    void initial_values(Effect& e, Uniform& un) {
        const reshadefx::uniform& u = un.info;
        if (un.source != Uniform::Source::none || !u.has_initializer_value) return;
        const size_t array_length = u.type.is_array() ? u.type.array_length : 1;
        for (size_t a = 0; a < array_length; a++) {
            const reshadefx::constant& c =
                u.type.is_array() ? (a < u.initializer_value.array_data.size() ? u.initializer_value.array_data[a]
                                                                                : u.initializer_value)
                                  : u.initializer_value;
            double v[16];
            for (unsigned k = 0; k < 16; k++)
                v[k] = u.type.is_floating_point() ? c.as_float[k]
                       : u.type.is_signed()        ? c.as_int[k]
                                                   : c.as_uint[k];
            set(e, u, v, u.type.components(), a);
            if (!u.type.is_array()) break;
        }
    }

    void update_uniforms(Effect& e, float frame_ms) {
        for (Uniform& un : e.uniforms) {
            const reshadefx::uniform& u = un.info;
            switch (un.source) {
                case Uniform::Source::none: break;
                case Uniform::Source::zero: break;
                case Uniform::Source::frametime: {
                    const double v = frame_ms;
                    set(e, u, &v, 1);
                    break;
                }
                case Uniform::Source::framecount: {
                    const double v = u.type.is_boolean() ? double(frame % 2 == 0) : double(frame % 0xFFFFFFFFull);
                    set(e, u, &v, 1);
                    break;
                }
                case Uniform::Source::random: {
                    const int lo = static_cast<int>(annotation_number(u.annotations, "min", 0, 0));
                    const int hi = static_cast<int>(annotation_number(u.annotations, "max", 0, RAND_MAX));
                    const double v = lo + static_cast<double>(rng() % (static_cast<uint32_t>(std::abs(hi - lo)) + 1));
                    set(e, u, &v, 1);
                    break;
                }
                case Uniform::Source::pingpong: {
                    const float lo = static_cast<float>(annotation_number(u.annotations, "min", 0, 0));
                    const float hi = static_cast<float>(annotation_number(u.annotations, "max", 0, 1));
                    const float step_min = static_cast<float>(annotation_number(u.annotations, "step", 0, 0));
                    const float step_max = static_cast<float>(annotation_number(u.annotations, "step", 1, 0));
                    const float smoothing = static_cast<float>(annotation_number(u.annotations, "smoothing", 0, 0));
                    float inc = step_max == 0 ? step_min
                                              : step_min + std::fmod(static_cast<float>(rng() % 32768), step_max - step_min + 1);
                    float v[2] = {0, 0};
                    get_floats(e, u, v, 2);
                    const float seconds = frame_ms / 1000.0f;
                    if (v[1] >= 0) {
                        inc = std::max(inc - std::max(0.0f, smoothing - (hi - v[0])), 0.05f) * seconds;
                        if ((v[0] += inc) >= hi) v[0] = hi, v[1] = -1;
                    } else {
                        inc = std::max(inc - std::max(0.0f, smoothing - (v[0] - lo)), 0.05f) * seconds;
                        if ((v[0] -= inc) <= lo) v[0] = lo, v[1] = +1;
                    }
                    const double d[2] = {v[0], v[1]};
                    set(e, u, d, 2);
                    break;
                }
                case Uniform::Source::date: {
                    const time_t now = time(nullptr);
                    struct tm tm{};
                    localtime_r(&now, &tm);
                    const double d[4] = {double(tm.tm_year + 1900), double(tm.tm_mon + 1), double(tm.tm_mday),
                                         double(tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec)};
                    set(e, u, d, 4);
                    break;
                }
                case Uniform::Source::timer: {
                    const double v = std::floor(timer_ms);
                    set(e, u, &v, 1);
                    break;
                }
            }
        }
    }

    // ---- loading -----------------------------------------------------------------------------------------------------

    Image* new_image() {
        images.push_back(std::make_unique<Image>());
        return images.back().get();
    }

    // The view a sampler reads: its texture's, the COLOR copy of the back buffer, or a blank one for other semantics
    VkImageView view_of(const Effect& e, const std::string& texture_name, bool srgb) {
        for (size_t i = 0; i < e.module.textures.size(); i++) {
            const reshadefx::texture& t = e.module.textures[i];
            if (t.unique_name != texture_name && t.name != texture_name) continue;
            const Image* im = e.textures[i];
            if (!im) im = t.semantic == "COLOR" ? &color : &blank;
            return srgb && im->view_srgb ? im->view_srgb : im->view;
        }
        return blank.view;
    }

    Image* texture_image(const Effect& e, const std::string& texture_name) {
        for (size_t i = 0; i < e.module.textures.size(); i++) {
            const reshadefx::texture& t = e.module.textures[i];
            if (t.unique_name == texture_name || t.name == texture_name) return e.textures[i];
        }
        return nullptr;
    }

    bool compile(Effect& e, const std::string& path, const Library& lib, const std::vector<std::pair<std::string, std::string>>& defines,
                 std::string& errors) {
        reshadefx::preprocessor pp;
        pp.add_macro_definition("__RESHADE__", std::to_string(kReShadeVersion));
        pp.add_macro_definition("__RESHADE_PERMUTATION__", "0");
        pp.add_macro_definition("__RESHADE_PERFORMANCE_MODE__", "1");
        pp.add_macro_definition("__VENDOR__", std::to_string(props.vendorID));
        pp.add_macro_definition("__DEVICE__", std::to_string(props.deviceID));
        pp.add_macro_definition("__RENDERER__", std::to_string(kRendererVulkan));
        pp.add_macro_definition("__APPLICATION__", "0");
        pp.add_macro_definition("BUFFER_WIDTH", std::to_string(width));
        pp.add_macro_definition("BUFFER_HEIGHT", std::to_string(height));
        pp.add_macro_definition("BUFFER_RCP_WIDTH", "(1.0 / BUFFER_WIDTH)");
        pp.add_macro_definition("BUFFER_RCP_HEIGHT", "(1.0 / BUFFER_HEIGHT)");
        pp.add_macro_definition("BUFFER_COLOR_SPACE", "1");       // sRGB
        pp.add_macro_definition("BUFFER_COLOR_FORMAT", "28");     // RGBA8 UNORM
        pp.add_macro_definition("BUFFER_COLOR_BIT_DEPTH", "8");
        for (const auto& [name, value] : defines) pp.add_macro_definition(name, value.empty() ? "1" : value);
        const std::string dir = path.substr(0, path.find_last_of('/'));
        pp.add_include_path(dir);
        for (const std::string& inc : lib.include_dirs)
            if (inc != dir) pp.add_include_path(inc);
        pp.append_string(
            "#define tex2Doffset(s, coords, offset) tex2D(s, coords, offset)\n"
            "#define tex2Dlodoffset(s, coords, offset) tex2Dlod(s, coords, offset)\n"
            "#define tex2Dgather(s, t, c) tex2Dgather##c(s, t)\n"
            "#define tex2Dgatheroffset(s, t, o, c) tex2Dgather##c(s, t, o)\n"
            "#define tex2Dgather0 tex2DgatherR\n"
            "#define tex2Dgather1 tex2DgatherG\n"
            "#define tex2Dgather2 tex2DgatherB\n"
            "#define tex2Dgather3 tex2DgatherA\n");
        const bool preprocessed = pp.append_file(std::filesystem::path(path));
        errors += pp.errors();
        if (!preprocessed) return false;
        std::unique_ptr<reshadefx::codegen> codegen(reshadefx::create_codegen_spirv(true, false, false, false, false));
        reshadefx::parser parser;
        const bool parsed = parser.parse(pp.output(), codegen.get());
        errors += parser.errors();
        if (!parsed) return false;
        e.module = codegen->module();
        std::unordered_map<std::string, VkShaderModule> shaders;
        bool ok = true;
        for (const auto& [entry, type] : e.module.entry_points) {
            std::string binary, assembly;
            if (!codegen->assemble_code_for_entry_point(entry, binary, assembly, errors) || binary.size() % 4) {
                ok = false;
                break;
            }
            VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            mi.codeSize = binary.size();
            mi.pCode = reinterpret_cast<const uint32_t*>(binary.data());
            VkShaderModule m;
            if (vkCreateShaderModule(gpu.device, &mi, nullptr, &m) != VK_SUCCESS) {
                errors += "vkCreateShaderModule failed for " + entry + "\n";
                ok = false;
                break;
            }
            shaders[entry] = m;
        }
        if (ok) ok = build(e, shaders, lib, errors);
        for (auto& [name, m] : shaders) vkDestroyShaderModule(gpu.device, m, nullptr);
        return ok;
    }

    bool build_textures(Effect& e, const Library& lib, std::string& errors) {
        e.textures.assign(e.module.textures.size(), nullptr);
        for (size_t i = 0; i < e.module.textures.size(); i++) {
            const reshadefx::texture& t = e.module.textures[i];
            if (!t.semantic.empty()) continue;  // COLOR, DEPTH...: see view_of
            if (t.type != reshadefx::texture_type::texture_2d) {
                errors += t.unique_name + ": only 2D textures are supported\n";
                return false;
            }
            if (const auto it = shared.find(t.unique_name); it != shared.end()) {
                e.textures[i] = it->second;
                continue;
            }
            Image* im = new_image();
            VkFormat format = vk_format(t.format);
            if (format == VK_FORMAT_UNDEFINED) format = VK_FORMAT_R8G8B8A8_UNORM;
            if (!make_image(*im, format, t.width, t.height, t.levels, t.render_target, t.storage_access)) {
                errors += t.unique_name + ": can't make a " + std::to_string(t.width) + "x" + std::to_string(t.height) +
                          " texture in its format\n";
                return false;
            }
            const std::string source = annotation_string(t.annotations, "source");
            if (!source.empty()) {
                const std::string file = lib.find(source);
                std::vector<uint8_t> rgba;
                const bool loaded_image =
                    !file.empty() && (load_dds(file, im->width, im->height, rgba) ||
                                      (load_image_fn && load_image_fn(file, im->width, im->height, rgba)));
                if (!loaded_image) {
                    say("reshade: " + e.name + ": texture " + source + (file.empty() ? " not found" : " can't be read") +
                        " (blank instead)");
                } else if (im->format == VK_FORMAT_R8G8B8A8_UNORM) {
                    im->upload = std::move(rgba);
                } else {
                    say("reshade: " + e.name + ": texture " + source + " isn't RGBA8 (blank instead)");
                }
            }
            shared[t.unique_name] = im;
            e.textures[i] = im;
        }
        return true;
    }

    bool build(Effect& e, std::unordered_map<std::string, VkShaderModule>& shaders, const Library& lib, std::string& errors) {
        VkDevice d = gpu.device;
        if (!build_textures(e, lib, errors)) return false;

        // Uniforms: one buffer, kRing copies, bound with a dynamic offset
        e.data.assign((e.module.total_uniform_size + 15) & ~15u, 0);
        for (const reshadefx::uniform& u : e.module.uniforms) {
            Uniform un;
            un.info = u;
            const std::string source = annotation_string(u.annotations, "source");
            using S = Uniform::Source;
            if (source.empty()) un.source = S::none;
            else if (source == "frametime") un.source = S::frametime;
            else if (source == "framecount") un.source = S::framecount;
            else if (source == "random") un.source = S::random;
            else if (source == "pingpong") un.source = S::pingpong;
            else if (source == "date") un.source = S::date;
            else if (source == "timer") un.source = S::timer;
            else un.source = S::zero;  // keys, mouse, overlay, depth readiness...: nothing here
            e.uniforms.push_back(un);
        }
        for (Uniform& un : e.uniforms) initial_values(e, un);
        const VkDeviceSize align = std::max<VkDeviceSize>(props.limits.minUniformBufferOffsetAlignment, 16);
        e.stride = (std::max<VkDeviceSize>(e.data.size(), 16) + align - 1) / align * align;
        {
            VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bi.size = e.stride * kRing;
            bi.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
            if (vkCreateBuffer(d, &bi, nullptr, &e.buffer) != VK_SUCCESS) return errors += "vkCreateBuffer\n", false;
            VkMemoryRequirements req;
            vkGetBufferMemoryRequirements(d, e.buffer, &req);
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            ai.allocationSize = req.size;
            ai.memoryTypeIndex =
                memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            void* p = nullptr;
            if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(d, &ai, nullptr, &e.buffer_memory) != VK_SUCCESS ||
                vkBindBufferMemory(d, e.buffer, e.buffer_memory, 0) != VK_SUCCESS ||
                vkMapMemory(d, e.buffer_memory, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS)
                return errors += "no memory for the uniforms\n", false;
            e.mapped = static_cast<uint8_t*>(p);
        }

        // Samplers, as declared (the texture view is chosen per pass binding)
        for (const reshadefx::sampler& s : e.module.samplers) {
            using Fm = reshadefx::filter_mode;
            const unsigned f = static_cast<unsigned>(s.filter);
            // filter_mode encodes min (0x10 bit), mag (0x04), mip (0x01) as linear when set
            VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
            si.minFilter = (f & 0x10) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            si.magFilter = (f & 0x04) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            si.mipmapMode = (f & 0x01) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
            if (s.filter == Fm::anisotropic) {
                si.minFilter = si.magFilter = VK_FILTER_LINEAR;
                si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
            }
            si.addressModeU = vk_address(s.address_u);
            si.addressModeV = vk_address(s.address_v);
            si.addressModeW = vk_address(s.address_w);
            si.mipLodBias = s.lod_bias;
            si.minLod = std::max(s.min_lod, 0.0f);
            si.maxLod = std::min(s.max_lod, VK_LOD_CLAMP_NONE);
            si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
            VkSampler sampler;
            if (vkCreateSampler(d, &si, nullptr, &sampler) != VK_SUCCESS) return errors += "vkCreateSampler\n", false;
            e.samplers.push_back(sampler);
        }

        // Layouts: set 0 the uniforms, set 1 the samplers, set 2 the storages (bindings as the compiler gave them)
        uint32_t n_samplers = 0, n_storages = 0, n_passes = 0;
        for (const reshadefx::technique& tech : e.module.techniques)
            for (const reshadefx::pass& p : tech.passes) {
                n_passes++;
                for (const auto& b : p.texture_bindings) n_samplers = std::max(n_samplers, b.entry_point_binding + 1);
                for (const auto& b : p.storage_bindings) n_storages = std::max(n_storages, b.entry_point_binding + 1);
            }
        {
            const VkDescriptorSetLayoutBinding ubo{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_ALL, nullptr};
            std::vector<VkDescriptorSetLayoutBinding> sb(n_samplers), st(n_storages);
            for (uint32_t i = 0; i < n_samplers; i++)
                sb[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_ALL, nullptr};
            for (uint32_t i = 0; i < n_storages; i++)
                st[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
            const VkDescriptorSetLayoutBinding* lists[3] = {&ubo, sb.data(), st.data()};
            const uint32_t counts[3] = {1, n_samplers, n_storages};
            for (int i = 0; i < 3; i++) {
                VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
                li.bindingCount = counts[i];
                li.pBindings = counts[i] ? lists[i] : nullptr;
                if (vkCreateDescriptorSetLayout(d, &li, nullptr, &e.layouts[i]) != VK_SUCCESS)
                    return errors += "vkCreateDescriptorSetLayout\n", false;
            }
            VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            pl.setLayoutCount = 3;
            pl.pSetLayouts = e.layouts;
            if (vkCreatePipelineLayout(d, &pl, nullptr, &e.layout) != VK_SUCCESS)
                return errors += "vkCreatePipelineLayout\n", false;
            std::vector<VkDescriptorPoolSize> sizes = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1}};
            if (n_samplers) sizes.push_back({VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, n_samplers * n_passes});
            if (n_storages) sizes.push_back({VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, n_storages * n_passes});
            VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            pi.maxSets = 1 + 2 * n_passes;
            pi.poolSizeCount = static_cast<uint32_t>(sizes.size());
            pi.pPoolSizes = sizes.data();
            if (vkCreateDescriptorPool(d, &pi, nullptr, &e.pool) != VK_SUCCESS)
                return errors += "vkCreateDescriptorPool\n", false;
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = e.pool;
            ai.descriptorSetCount = 1;
            ai.pSetLayouts = &e.layouts[0];
            if (vkAllocateDescriptorSets(d, &ai, &e.ubo_set) != VK_SUCCESS) return errors += "descriptor set\n", false;
            VkDescriptorBufferInfo bi{e.buffer, 0, e.stride};
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = e.ubo_set;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            w.pBufferInfo = &bi;
            vkUpdateDescriptorSets(d, 1, &w, 0, nullptr);
        }

        // The passes
        for (const reshadefx::technique& tech : e.module.techniques) {
            std::vector<Pass> passes;
            for (const reshadefx::pass& p : tech.passes) {
                passes.emplace_back();
                Pass& out = passes.back();
                if (!build_pass(e, p, shaders, n_samplers, n_storages, out, errors)) {
                    errors += tech.name + ": pass " + (p.name.empty() ? std::to_string(passes.size() - 1) : p.name) +
                              " can't be built\n";
                    for (Pass& q : passes) {
                        if (q.pipeline) vkDestroyPipeline(d, q.pipeline, nullptr);
                        if (q.framebuffer) vkDestroyFramebuffer(d, q.framebuffer, nullptr);
                        if (q.render_pass) vkDestroyRenderPass(d, q.render_pass, nullptr);
                    }
                    passes.clear();
                    break;
                }
            }
            e.techniques.push_back(std::move(passes));
            e.technique_names.push_back(tech.name);
        }
        return true;
    }

    bool build_pass(Effect& e, const reshadefx::pass& p, std::unordered_map<std::string, VkShaderModule>& shaders,
                    uint32_t n_samplers, uint32_t n_storages, Pass& out, std::string& errors) {
        VkDevice d = gpu.device;
        // Descriptors: every binding written (a blank texture where the pass binds nothing)
        if (n_samplers) {
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = e.pool;
            ai.descriptorSetCount = 1;
            ai.pSetLayouts = &e.layouts[1];
            if (vkAllocateDescriptorSets(d, &ai, &out.samplers) != VK_SUCCESS) return errors += "descriptor set\n", false;
            std::vector<VkDescriptorImageInfo> infos(n_samplers, {e.samplers.empty() ? VK_NULL_HANDLE : e.samplers[0],
                                                                  blank.view, VK_IMAGE_LAYOUT_GENERAL});
            if (e.samplers.empty()) return errors += "no sampler\n", false;
            for (size_t i = 0; i < p.texture_bindings.size(); i++) {
                const auto& tb = p.texture_bindings[i];
                const reshadefx::sampler& s = e.module.samplers[tb.index];
                infos[tb.entry_point_binding] = {e.samplers[tb.index], view_of(e, s.texture_name, tb.srgb || s.srgb),
                                                 VK_IMAGE_LAYOUT_GENERAL};
            }
            std::vector<VkWriteDescriptorSet> writes(n_samplers, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET});
            for (uint32_t i = 0; i < n_samplers; i++) {
                writes[i].dstSet = out.samplers;
                writes[i].dstBinding = i;
                writes[i].descriptorCount = 1;
                writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[i].pImageInfo = &infos[i];
            }
            vkUpdateDescriptorSets(d, n_samplers, writes.data(), 0, nullptr);
        }
        std::vector<Image*> written;
        if (n_storages) {
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = e.pool;
            ai.descriptorSetCount = 1;
            ai.pSetLayouts = &e.layouts[2];
            if (vkAllocateDescriptorSets(d, &ai, &out.storages) != VK_SUCCESS) return errors += "descriptor set\n", false;
            std::vector<VkDescriptorImageInfo> infos(n_storages, {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL});
            std::vector<VkWriteDescriptorSet> writes;
            for (const auto& sb : p.storage_bindings) {
                const reshadefx::storage& st = e.module.storages[sb.index];
                Image* im = texture_image(e, st.texture_name);
                if (!im || im->level_views.empty() || st.level >= im->level_views.size())
                    return errors += st.texture_name + ": not a storage texture\n", false;
                infos[sb.entry_point_binding].imageView = im->level_views[st.level];
                written.push_back(im);
            }
            for (uint32_t i = 0; i < n_storages; i++) {
                if (!infos[i].imageView) continue;  // (unbound: never read by this pass)
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.dstSet = out.storages;
                w.dstBinding = i;
                w.descriptorCount = 1;
                w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                w.pImageInfo = &infos[i];
                writes.push_back(w);
            }
            vkUpdateDescriptorSets(d, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
        }

        if (!p.cs_entry_point.empty()) {
            out.compute = true;
            out.width = p.viewport_width;
            out.height = p.viewport_height;
            out.groups_z = std::max(p.viewport_dispatch_z, 1u);
            const auto cs = shaders.find(p.cs_entry_point);
            if (cs == shaders.end()) return errors += "no compute shader " + p.cs_entry_point + "\n", false;
            VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            ci.stage.module = cs->second;
            ci.stage.pName = p.cs_entry_point.c_str();
            ci.layout = e.layout;
            if (vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, &ci, nullptr, &out.pipeline) != VK_SUCCESS)
                return errors += "vkCreateComputePipelines\n", false;
            for (Image* im : written)
                if (im->levels > 1 && p.generate_mipmaps &&
                    std::find(out.mipmaps.begin(), out.mipmaps.end(), im) == out.mipmaps.end())
                    out.mipmaps.push_back(im);
            return true;
        }

        // A graphics pass: its render targets, or the back buffer
        std::vector<VkImageView> views;
        std::vector<VkFormat> formats;
        if (p.render_target_names[0].empty()) {
            out.to_back = true;
            const bool srgb = p.srgb_write_enable && back.target_srgb;
            views.push_back(srgb ? back.target_srgb : back.target);
            formats.push_back(srgb ? VK_FORMAT_R8G8B8A8_SRGB : back.format);
            out.width = back.width;
            out.height = back.height;
        } else {
            for (int i = 0; i < 8 && !p.render_target_names[i].empty(); i++) {
                Image* im = texture_image(e, p.render_target_names[i]);
                if (!im || !im->target) return errors += p.render_target_names[i] + ": not a render target\n", false;
                const bool srgb = p.srgb_write_enable && im->target_srgb;
                views.push_back(srgb ? im->target_srgb : im->target);
                formats.push_back(srgb ? VK_FORMAT_R8G8B8A8_SRGB : im->format);
                if (im->levels > 1 && p.generate_mipmaps) out.mipmaps.push_back(im);
                if (i == 0) {
                    out.width = im->width;
                    out.height = im->height;
                }
            }
        }
        if (p.viewport_width && p.viewport_height && !out.to_back) {
            out.width = std::min(out.width, p.viewport_width);
            out.height = std::min(out.height, p.viewport_height);
        }
        out.targets = static_cast<uint32_t>(views.size());
        out.clear = p.clear_render_targets;
        out.vertices = p.num_vertices;
        if (p.stencil_enable) say("reshade: " + e.name + ": a pass uses the stencil buffer; it runs without it");

        std::vector<VkAttachmentDescription> attachments(views.size());
        std::vector<VkAttachmentReference> refs(views.size());
        for (size_t i = 0; i < views.size(); i++) {
            attachments[i].format = formats[i];
            attachments[i].samples = VK_SAMPLE_COUNT_1_BIT;
            attachments[i].loadOp = out.clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            attachments[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            attachments[i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            attachments[i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            attachments[i].initialLayout = VK_IMAGE_LAYOUT_GENERAL;
            attachments[i].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
            refs[i] = {static_cast<uint32_t>(i), VK_IMAGE_LAYOUT_GENERAL};
        }
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = static_cast<uint32_t>(refs.size());
        sub.pColorAttachments = refs.data();
        VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        rp.attachmentCount = static_cast<uint32_t>(attachments.size());
        rp.pAttachments = attachments.data();
        rp.subpassCount = 1;
        rp.pSubpasses = &sub;
        if (vkCreateRenderPass(d, &rp, nullptr, &out.render_pass) != VK_SUCCESS) return errors += "vkCreateRenderPass\n", false;
        uint32_t fb_w = UINT32_MAX, fb_h = UINT32_MAX;
        if (out.to_back) fb_w = back.width, fb_h = back.height;
        else
            for (int i = 0; i < 8 && !p.render_target_names[i].empty(); i++) {
                const Image* im = texture_image(e, p.render_target_names[i]);
                fb_w = std::min(fb_w, im->width);
                fb_h = std::min(fb_h, im->height);
            }
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass = out.render_pass;
        fi.attachmentCount = static_cast<uint32_t>(views.size());
        fi.pAttachments = views.data();
        fi.width = fb_w;
        fi.height = fb_h;
        fi.layers = 1;
        if (vkCreateFramebuffer(d, &fi, nullptr, &out.framebuffer) != VK_SUCCESS) return errors += "vkCreateFramebuffer\n", false;
        out.width = std::min(out.width, fb_w);
        out.height = std::min(out.height, fb_h);

        const auto vs = shaders.find(p.vs_entry_point);
        if (vs == shaders.end()) return errors += "no vertex shader " + p.vs_entry_point + "\n", false;
        VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                     {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vs->second;
        stages[0].pName = p.vs_entry_point.c_str();
        uint32_t stage_count = 1;
        if (!p.ps_entry_point.empty()) {
            const auto ps = shaders.find(p.ps_entry_point);
            if (ps == shaders.end()) return errors += "no pixel shader " + p.ps_entry_point + "\n", false;
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = ps->second;
            stages[1].pName = p.ps_entry_point.c_str();
            stage_count = 2;
        }
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = vk_topology(p.topology);
        // ReShade's coordinates are Direct3D's (y up): a flipped viewport, as ReShade's own Vulkan runtime does
        const VkViewport viewport{0, static_cast<float>(out.height), static_cast<float>(out.width),
                                  -static_cast<float>(out.height), 0, 1};
        const VkRect2D scissor{{0, 0}, {out.width, out.height}};
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = 1;
        vp.pViewports = &viewport;
        vp.scissorCount = 1;
        vp.pScissors = &scissor;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        std::vector<VkPipelineColorBlendAttachmentState> blends(views.size());
        for (size_t i = 0; i < views.size(); i++) {
            VkPipelineColorBlendAttachmentState& b = blends[i];
            const bool blend_ok = features(formats[i]) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
            b.blendEnable = p.blend_enable[i] && blend_ok ? VK_TRUE : VK_FALSE;
            b.srcColorBlendFactor = vk_blend(p.source_color_blend_factor[i]);
            b.dstColorBlendFactor = vk_blend(p.dest_color_blend_factor[i]);
            b.colorBlendOp = vk_blend_op(p.color_blend_op[i]);
            b.srcAlphaBlendFactor = vk_blend(p.source_alpha_blend_factor[i]);
            b.dstAlphaBlendFactor = vk_blend(p.dest_alpha_blend_factor[i]);
            b.alphaBlendOp = vk_blend_op(p.alpha_blend_op[i]);
            b.colorWriteMask = p.render_target_write_mask[i] & 0xF;
        }
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = static_cast<uint32_t>(blends.size());
        cb.pAttachments = blends.data();
        VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.stageCount = stage_count;
        gi.pStages = stages;
        gi.pVertexInputState = &vi;
        gi.pInputAssemblyState = &ia;
        gi.pViewportState = &vp;
        gi.pRasterizationState = &rs;
        gi.pMultisampleState = &ms;
        gi.pColorBlendState = &cb;
        gi.layout = e.layout;
        gi.renderPass = out.render_pass;
        if (vkCreateGraphicsPipelines(d, VK_NULL_HANDLE, 1, &gi, nullptr, &out.pipeline) != VK_SUCCESS)
            return errors += "vkCreateGraphicsPipelines\n", false;
        return true;
    }

    void apply_preset_values(Effect& e, const Ini& ini) {
        // ReShade keeps an effect's values under [file.fx] (its name, not its path)
        auto section = ini.find(e.name);
        if (section == ini.end()) section = ini.find(e.file);
        if (section == ini.end()) return;
        for (Uniform& un : e.uniforms) {
            if (un.source != Uniform::Source::none) continue;
            const auto it = section->second.find(un.info.name);
            if (it == section->second.end()) continue;
            std::vector<double> values;
            for (const std::string& part : split(it->second, ',')) values.push_back(strtod(part.c_str(), nullptr));
            if (!values.empty()) set(e, un.info, values.data(), values.size());
        }
    }

    bool load(const Options& o, uint32_t w, uint32_t h) {
        reset();
        log = o.log;
        load_image_fn = o.load_image;
        width = w;
        height = h;
        if (o.preset.empty() || !is_file(o.preset)) {
            summary = "no preset";
            return false;
        }
        const Ini ini = read_ini(o.preset);
        Library lib;
        lib.root = o.library;
        lib.scan(o.library, "", 0);

        // Which techniques, from which files, in which order
        struct Wanted {
            std::string technique, file;
        };
        std::vector<Wanted> wanted;
        const std::string* techniques = ini_value(ini, "", "Techniques");
        const std::string* sorting = ini_value(ini, "", "TechniqueSorting");
        if (!techniques) {
            summary = "the preset enables no technique";
            say("reshade: " + summary);
            return false;
        }
        std::vector<std::string> on = split(*techniques, ',');
        if (sorting) {
            std::vector<std::string> sorted;
            for (const std::string& t : split(*sorting, ','))
                if (std::find(on.begin(), on.end(), t) != on.end()) sorted.push_back(t);
            for (const std::string& t : on)
                if (std::find(sorted.begin(), sorted.end(), t) == sorted.end()) sorted.push_back(t);
            on = sorted;
        }
        for (const std::string& t : on) {
            const size_t at = t.find('@');
            wanted.push_back({at == std::string::npos ? t : t.substr(0, at), at == std::string::npos ? std::string() : t.substr(at + 1)});
        }
        std::vector<std::pair<std::string, std::string>> defines;
        if (const std::string* defs = ini_value(ini, "", "PreprocessorDefinitions"))
            for (const std::string& d : split(*defs, ',')) {
                const size_t eq = d.find('=');
                defines.emplace_back(trim(d.substr(0, eq)), eq == std::string::npos ? std::string() : trim(d.substr(eq + 1)));
            }

        // The back buffer and its COLOR copy, and a blank texture for semantics we don't have
        if (!make_image(back, VK_FORMAT_R8G8B8A8_UNORM, w, h, 1, true, false) ||
            !make_image(color, VK_FORMAT_R8G8B8A8_UNORM, w, h, 1, false, false) ||
            !make_image(blank, VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, false, false)) {
            summary = "no memory for its pictures";
            say("reshade: " + summary);
            reset();
            return false;
        }

        // Each file once, then its wanted techniques
        std::map<std::string, Effect*> by_file;
        std::vector<std::string> failed;
        for (const Wanted& want : wanted) {
            std::string file = want.file;
            if (file.empty()) {  // (an old preset: just names) the first effect that has it
                for (const auto& [path, eff] : by_file)
                    if (eff && std::find(eff->technique_names.begin(), eff->technique_names.end(), want.technique) !=
                                   eff->technique_names.end())
                        file = path;
                if (file.empty()) {
                    failed.push_back(want.technique + " (no file named)");
                    continue;
                }
            }
            if (!by_file.count(file)) {
                const std::string path = lib.find(file);
                Effect* eff = nullptr;
                if (path.empty()) {
                    say("reshade: " + file + " isn't in the library");
                } else {
                    auto e = std::make_unique<Effect>();
                    e->file = file;
                    e->name = base_name(path);
                    std::string errors;
                    // The preset's per-effect definitions are global in ReShade 5 and up; both kinds are applied
                    if (compile(*e, path, lib, defines, errors)) {
                        apply_preset_values(*e, ini);
                        eff = e.get();
                        effects.push_back(std::move(e));
                        if (!errors.empty()) say("reshade: " + base_name(path) + ": " + first_lines(errors, 6));
                    } else {
                        say("reshade: " + base_name(path) + " doesn't compile: " + first_lines(errors, 12));
                        free_effect(*e);
                    }
                }
                by_file[file] = eff;
            }
            Effect* eff = by_file[file];
            if (!eff) {
                failed.push_back(want.technique);
                continue;
            }
            const auto it = std::find(eff->technique_names.begin(), eff->technique_names.end(), want.technique);
            if (it == eff->technique_names.end() || eff->techniques[it - eff->technique_names.begin()].empty()) {
                failed.push_back(want.technique);
                if (it == eff->technique_names.end()) say("reshade: " + file + " has no technique " + want.technique);
                continue;
            }
            order.push_back({eff, static_cast<size_t>(it - eff->technique_names.begin())});
        }
        std::string names;
        for (const Run& r : order) names += (names.empty() ? "" : ", ") + r.effect->technique_names[r.technique];
        summary = order.empty() ? "nothing runs" : names;
        if (!failed.empty()) {
            std::string f;
            for (const std::string& t : failed) f += (f.empty() ? "" : ", ") + t;
            summary += (order.empty() ? ": " : "; not running: ") + f;
        }
        say("reshade: " + std::to_string(w) + "x" + std::to_string(h) + ": " + summary);
        loaded = !order.empty();
        if (!loaded) {
            const std::string why = summary;
            reset();
            summary = why;
        }
        frame = 0;
        timer_ms = 0;
        return loaded;
    }

    static std::string first_lines(const std::string& s, int n) {
        std::string out;
        size_t start = 0;
        for (int i = 0; i < n && start < s.size(); i++) {
            const size_t end = s.find('\n', start);
            out += (out.empty() ? "" : " | ") + s.substr(start, end == std::string::npos ? std::string::npos : end - start);
            if (end == std::string::npos) break;
            start = end + 1;
        }
        return out;
    }

    // ---- recording ---------------------------------------------------------------------------------------------------

    static void barrier(VkCommandBuffer cmd) {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
    }

    void copy(VkCommandBuffer cmd, VkImage from, VkImage to) {
        VkImageCopy region{};
        region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.extent = {width, height, 1};
        vkCmdCopyImage(cmd, from, VK_IMAGE_LAYOUT_GENERAL, to, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    }

    void mipmaps(VkCommandBuffer cmd, Image& im) {
        if (!im.mip_blit) return;
        for (uint32_t l = 1; l < im.levels; l++) {
            barrier(cmd);
            VkImageBlit b{};
            b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l - 1, 0, 1};
            b.srcOffsets[1] = {int32_t(std::max(im.width >> (l - 1), 1u)), int32_t(std::max(im.height >> (l - 1), 1u)), 1};
            b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1};
            b.dstOffsets[1] = {int32_t(std::max(im.width >> l, 1u)), int32_t(std::max(im.height >> l, 1u)), 1};
            vkCmdBlitImage(cmd, im.image, VK_IMAGE_LAYOUT_GENERAL, im.image, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_LINEAR);
        }
    }

    // The first time: every image from UNDEFINED to GENERAL, cleared, and the textures' pictures uploaded
    std::vector<std::pair<VkBuffer, VkDeviceMemory>> staging;
    uint64_t staging_frame = 0;

    void first_use(VkCommandBuffer cmd) {
        std::vector<Image*> all = {&back, &color, &blank};
        for (auto& im : images) all.push_back(im.get());
        std::vector<VkImageMemoryBarrier> bs;
        for (Image* im : all) {
            if (!im->fresh || !im->image) continue;
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = im->image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, im->levels, 0, 1};
            bs.push_back(b);
        }
        if (bs.empty()) return;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, static_cast<uint32_t>(bs.size()), bs.data());
        const VkClearColorValue zero{};
        for (Image* im : all) {
            if (!im->fresh || !im->image) continue;
            im->fresh = false;
            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, im->levels, 0, 1};
            vkCmdClearColorImage(cmd, im->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
            if (im->upload.empty()) continue;
            VkBuffer buf;
            VkDeviceMemory mem;
            VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bi.size = im->upload.size();
            bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            if (vkCreateBuffer(gpu.device, &bi, nullptr, &buf) != VK_SUCCESS) continue;
            VkMemoryRequirements req;
            vkGetBufferMemoryRequirements(gpu.device, buf, &req);
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            ai.allocationSize = req.size;
            ai.memoryTypeIndex =
                memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            void* p = nullptr;
            if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(gpu.device, &ai, nullptr, &mem) != VK_SUCCESS) {
                vkDestroyBuffer(gpu.device, buf, nullptr);
                continue;
            }
            vkBindBufferMemory(gpu.device, buf, mem, 0);
            vkMapMemory(gpu.device, mem, 0, VK_WHOLE_SIZE, 0, &p);
            memcpy(p, im->upload.data(), im->upload.size());
            vkUnmapMemory(gpu.device, mem);
            staging.emplace_back(buf, mem);
            barrier(cmd);
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {im->width, im->height, 1};
            vkCmdCopyBufferToImage(cmd, buf, im->image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
            im->upload.clear();
            im->upload.shrink_to_fit();
            if (im->levels > 1) mipmaps(cmd, *im);
        }
        staging_frame = frame;
        barrier(cmd);
    }

    bool record(VkCommandBuffer cmd, VkImage src, VkImage& out, VkImageView& out_view, float frame_ms) {
        if (!loaded) return false;
        if (!staging.empty() && frame > staging_frame + 2 * kRing) {  // (long done with: the GPU read them frames ago)
            for (auto& [b, m] : staging) {
                vkDestroyBuffer(gpu.device, b, nullptr);
                vkFreeMemory(gpu.device, m, nullptr);
            }
            staging.clear();
        }
        first_use(cmd);
        timer_ms += frame_ms;
        const uint32_t slot = static_cast<uint32_t>(frame % kRing);
        for (auto& e : effects) {
            update_uniforms(*e, frame_ms);
            memcpy(e->mapped + slot * e->stride, e->data.data(), e->data.size());
        }
        barrier(cmd);  // (the game's picture, and last frame's reads of ours)
        copy(cmd, src, back.image);
        bool back_changed = true;  // the COLOR copy is behind the back buffer
        for (const Run& run : order) {
            Effect& e = *run.effect;
            const uint32_t offset = static_cast<uint32_t>(slot * e.stride);
            for (Pass& p : e.techniques[run.technique]) {
                if (back_changed) {
                    barrier(cmd);
                    copy(cmd, back.image, color.image);
                    back_changed = false;
                }
                barrier(cmd);
                const VkPipelineBindPoint point = p.compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
                vkCmdBindPipeline(cmd, point, p.pipeline);
                vkCmdBindDescriptorSets(cmd, point, e.layout, 0, 1, &e.ubo_set, 1, &offset);
                if (p.samplers) vkCmdBindDescriptorSets(cmd, point, e.layout, 1, 1, &p.samplers, 0, nullptr);
                if (p.storages) vkCmdBindDescriptorSets(cmd, point, e.layout, 2, 1, &p.storages, 0, nullptr);
                if (p.compute) {
                    vkCmdDispatch(cmd, p.width, p.height, p.groups_z);
                } else {
                    std::vector<VkClearValue> clears(p.targets);
                    VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
                    bi.renderPass = p.render_pass;
                    bi.framebuffer = p.framebuffer;
                    bi.renderArea = {{0, 0}, {p.width, p.height}};
                    bi.clearValueCount = p.clear ? p.targets : 0;
                    bi.pClearValues = p.clear ? clears.data() : nullptr;
                    vkCmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
                    vkCmdDraw(cmd, p.vertices, 1, 0, 0);
                    vkCmdEndRenderPass(cmd);
                    if (p.to_back) back_changed = true;
                }
                for (Image* im : p.mipmaps) mipmaps(cmd, *im);
            }
        }
        // For FSR (a compute shader) or the blit (a transfer)
        barrier(cmd);
        frame++;
        out = back.image;
        out_view = back.view;
        return true;
    }

    ImageLoader load_image_fn;
};

Engine::Engine(Gpu gpu) : s_(std::make_unique<State>()) {
    s_->gpu = gpu;
    vkGetPhysicalDeviceProperties(gpu.physical, &s_->props);
    vkGetPhysicalDeviceMemoryProperties(gpu.physical, &s_->memory);
}

Engine::~Engine() { s_->reset(); }

bool Engine::load(const Options& options, uint32_t width, uint32_t height) { return s_->load(options, width, height); }
void Engine::reset() { s_->reset(); }
bool Engine::loaded() const { return s_->loaded; }
uint32_t Engine::width() const { return s_->width; }
uint32_t Engine::height() const { return s_->height; }
const std::string& Engine::summary() const { return s_->summary; }

bool Engine::record(VkCommandBuffer cmd, VkImage src, VkImage& out, VkImageView& out_view, float frame_ms) {
    return s_->record(cmd, src, out, out_view, frame_ms);
}

}  // namespace nvn::reshade
