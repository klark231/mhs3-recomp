#pragma once
// Picture filters (mhs3.ini picture_filter = 1..9, 9 Cartoon, filter_strength = 0..100): a compute pass over the finished picture,
// before FSR or the blit take it to the screen, on the game's frames and on frame generation's (shaders/filters.comp).
// Off by default: then nothing runs and nothing is allocated.

#include "nnsdk/nvn/vk.h"

namespace nvn::filters {

// The filtered copy of src (a sampled view, in GENERAL, of an RGBA8 image of size extent) in image/view, also in
// GENERAL, ready to be read by a compute shader or a transfer. false with the filters off or if they can't run: the
// caller keeps src.
bool apply(VkCommandBuffer cmd, VkImageView src, VkFormat format, VkExtent2D extent, VkImage& image, VkImageView& view);

// The same for a generated frame (lsfg/framegen.cpp), with its own image: without it, generated frames went out
// unfiltered between filtered real ones, and the picture flickered at the game's frame rate.
bool apply_generated(VkCommandBuffer cmd, VkImageView src, VkFormat format, VkExtent2D extent, VkImage& image,
                     VkImageView& view);

}  // namespace nvn::filters
