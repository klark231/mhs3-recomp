#pragma once
// ReShade presets on the game's frames and frame generation's (engine.h does the work). mhs3.ini reshade = 1 turns it
// on, reshade_preset = the preset's file name in <data>/reshade/presets; the effects, their includes and textures are
// looked for in <data>/reshade/library (shader packs imported from the settings menu, each in its own folder). It runs
// before the picture filter. Status for the settings menu: <data>/reshade/status.txt.

#include "nnsdk/nvn/vk.h"

namespace nvn::reshade {

// As filters::apply: the effects over image (an RGBA8 image of size extent, in GENERAL; its sampled view src) into an
// image of ours, returned in image / view (UNORM, GENERAL, readable by a shader or a transfer). false with ReShade off
// or nothing to run: the caller keeps its picture.
bool apply(VkCommandBuffer cmd, VkImageView src, VkFormat format, VkExtent2D extent, VkImage& image, VkImageView& view);

// The same for a generated frame (lsfg/framegen.cpp), with its own engine, so it looks like the real ones around it.
bool apply_generated(VkCommandBuffer cmd, VkImageView src, VkFormat format, VkExtent2D extent, VkImage& image,
                     VkImageView& view);

}  // namespace nvn::reshade
