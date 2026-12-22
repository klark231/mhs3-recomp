#pragma once
// ReShade effects (.fx) on the finished picture: our own small Vulkan runtime around ReShade's FX compiler
// (runtime/external/reshadefx, BSD-3, Patrick Mours), which turns each effect into SPIR-V. It loads a ReShade preset
// (.ini: Techniques, TechniqueSorting, PreprocessorDefinitions, and each effect's [file.fx] values), finds the effects,
// their includes and textures in a library folder, builds their textures, render passes and pipelines, and runs the
// enabled techniques in order over a copy of the game's frame, the way ReShade does: passes without a render target
// draw on the back buffer, and the COLOR texture is refreshed from it before the next pass that reads it.
//
// Not supported: the depth buffer (DEPTH reads as a blank texture, "bufready_depth" is false), stencil states (the pass
// runs without them), mouse and key inputs (zero), DDS textures other than uncompressed RGBA8/BGRA8.
//
// Platform-free (no Android, no NVN): the device, the log and the image loader are given to it, so tools can test it
// on a desktop Vulkan driver.

#include <volk.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace nvn::reshade {

struct Gpu {
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
};

// Decodes the image file at path into tightly packed RGBA8, scaled to width x height. false: it can't.
using ImageLoader = std::function<bool(const std::string& path, uint32_t width, uint32_t height, std::vector<uint8_t>& rgba)>;
using Logger = std::function<void(const std::string& line)>;

struct Options {
    std::string preset;   // the preset .ini
    std::string library;  // where the effects, their includes and textures are looked for (all its folders)
    ImageLoader load_image;
    Logger log;
};

class Engine {
public:
    explicit Engine(Gpu gpu);
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // Compiles the preset's effects for pictures of this size (again whenever the size changes, or after reset()).
    // false: nothing to run (no preset, no effect that compiled), and apply() won't do anything.
    bool load(const Options& options, uint32_t width, uint32_t height);
    // Frees everything (waits for the GPU): the next load() starts over.
    void reset();
    bool loaded() const;
    uint32_t width() const;
    uint32_t height() const;
    // Effects that compiled, and the techniques that run, for the settings menu's status line.
    const std::string& summary() const;

    // Records the effects over src (an R8G8B8A8 image of the loaded size, in VK_IMAGE_LAYOUT_GENERAL, its writes made
    // available to the GPU), into its own image, returned as out / out_view (UNORM, GENERAL, shader-readable and a
    // transfer source when this returns). frame_ms: the time since the last frame, for "frametime" and the timers.
    bool record(VkCommandBuffer cmd, VkImage src, VkImage& out, VkImageView& out_view, float frame_ms);

private:
    struct State;
    std::unique_ptr<State> s_;
};

}  // namespace nvn::reshade
