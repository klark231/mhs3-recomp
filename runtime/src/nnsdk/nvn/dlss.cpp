// NVN2's built-in DLSS (nvnDlssNetworkBuilder*): Monster Hunter Stories 3 asks it for the render size that goes with its
// output size (GetOptimalSettings, main+0x723c3f8 / main+0x723c574) and makes its render targets that size. With the
// calls left as stubs it got 0 x 0 and the texture creator returned null for it (main+0x527160: width and height 0),
// and the frame code crashed on that (main+0x70808a8 -> nvnTextureGetFormat). No Android GPU runs DLSS, so the answer
// is the output size itself (render at full size, 1:1): the game can then copy instead of upscaling. The builder is
// the game's memory; what it was told is kept here by its address.
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <mutex>
#include <unordered_map>

#include "nnsdk/nvn/nvn.h"

namespace {
struct Network {
    uint32_t width = 0, height = 0;
    int preset = 0, method = 0;
};
std::mutex g_m;
std::unordered_map<const void*, Network> g_networks;
Network& network(const void* b) { return g_networks[b]; }
}  // namespace

extern "C" {

void nvnDlssNetworkBuilderSetDefaults(void* b) {
    std::lock_guard lock(g_m);
    network(b) = {};
}
void nvnDlssNetworkBuilderSetDevice(void*, void*) {}
void nvnDlssNetworkBuilderSetOutputResolution(void* b, uint32_t width, uint32_t height) {
    std::lock_guard lock(g_m);
    network(b).width = width, network(b).height = height;
}
void nvnDlssNetworkBuilderSetPreset(void* b, int preset) {
    std::lock_guard lock(g_m);
    network(b).preset = preset;
}
void nvnDlssNetworkBuilderSetMethod(void* b, int method) {
    std::lock_guard lock(g_m);
    network(b).method = method;
}
// Memory the network would need: a page, so the game has something non-zero to allocate.
uint64_t nvnDlssNetworkBuilderGetStorageSize(const void*) { return 0x1000; }
// The render size for the output size: the same (1:1). The game passes eight arguments (main+0x723c3d0): the
// builder, the optimal width and height, then two more pairs (the largest and smallest dynamic render sizes) and a
// last word (the sharpness, a float). All sizes are the output size; sharpness 0.
void nvnDlssNetworkBuilderGetOptimalSettings(const void* b, uint32_t* width, uint32_t* height, uint32_t* max_width,
                                             uint32_t* max_height, uint32_t* min_width, uint32_t* min_height,
                                             float* sharpness) {
    Network n;
    {
        std::lock_guard lock(g_m);
        n = network(b);
    }
    for (uint32_t* w : {width, max_width, min_width})
        if (w) *w = n.width;
    for (uint32_t* h : {height, max_height, min_height})
        if (h) *h = n.height;
    if (sharpness) *sharpness = 0.0f;
    static int logged = 0;
    if (logged++ < 4)
        printf("[nvn] DLSS: tamaño de render para %ux%u (método %d): el mismo, sin escalar\n", n.width, n.height, n.method);
}

}  // extern "C"

NVN_PROC(nvnDlssNetworkBuilderSetDefaults);
NVN_PROC(nvnDlssNetworkBuilderSetDevice);
NVN_PROC(nvnDlssNetworkBuilderSetOutputResolution);
NVN_PROC(nvnDlssNetworkBuilderSetPreset);
NVN_PROC(nvnDlssNetworkBuilderSetMethod);
NVN_PROC(nvnDlssNetworkBuilderGetStorageSize);
NVN_PROC(nvnDlssNetworkBuilderGetOptimalSettings);
