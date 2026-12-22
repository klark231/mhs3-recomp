// NVIDIA NGX (DLSS) for Monster Hunter Stories 3: on the console it is subsdk1, NVIDIA's library running DLSS through
// Vulkan on the Switch 2's GPU (NVSDK_NGX_VULKAN_*). Its networks are NVIDIA tensor-core work that no Android GPU runs,
// so the runtime doesn't load that module (run.cpp, load_subsdks) and answers its API itself: DLSS isn't available.
// Every call fails with NVSDK_NGX_Result_Fail and writes nothing: the game is left to its other upscaling paths.
#include <cstdint>
#include <cstdio>

namespace {
constexpr uint32_t kFail = 0xBAD00000;  // NVSDK_NGX_Result_Fail
void note(const char* what) {
    static int logged = 0;
    if (logged++ < 8) printf("[ngx] %s: sin DLSS en Android\n", what);
}
}  // namespace

extern "C" {

uint32_t NVSDK_NGX_VULKAN_Init(...) { note("Init"); return kFail; }
uint32_t NVSDK_NGX_VULKAN_Init_with_ProjectID(...) { note("Init_with_ProjectID"); return kFail; }
uint32_t NVSDK_NGX_VULKAN_Shutdown(...) { return kFail; }
uint32_t NVSDK_NGX_VULKAN_GetCapabilityParameters(void** out) {
    note("GetCapabilityParameters");
    if (out) *out = nullptr;
    return kFail;
}
uint32_t NVSDK_NGX_VULKAN_GetParameters(void** out) {
    if (out) *out = nullptr;
    return kFail;
}
uint32_t NVSDK_NGX_VULKAN_AllocateParameters(void** out) {
    if (out) *out = nullptr;
    return kFail;
}
uint32_t NVSDK_NGX_VULKAN_DestroyParameters(...) { return kFail; }
uint32_t NVSDK_NGX_VULKAN_CreateFeature(...) { note("CreateFeature"); return kFail; }
uint32_t NVSDK_NGX_VULKAN_CreateFeature1(...) { note("CreateFeature1"); return kFail; }
uint32_t NVSDK_NGX_VULKAN_ReleaseFeature(...) { return kFail; }
uint32_t NVSDK_NGX_VULKAN_EvaluateFeature_C(...) { return kFail; }
uint32_t NVSDK_NGX_VULKAN_GetScratchBufferSize(...) { return kFail; }
uint32_t NVSDK_NGX_VULKAN_GetFeatureRequirements(...) { return kFail; }
uint32_t NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(...) { return kFail; }
uint32_t NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(...) { return kFail; }
uint32_t NVSDK_NGX_VULKAN_RequiredExtensions(...) { return kFail; }
uint32_t NVSDK_NGX_UpdateFeature(...) { return kFail; }
uint32_t NVSDK_NGX_Parameter_GetF(...) { return kFail; }
uint32_t NVSDK_NGX_Parameter_GetUI(...) { return kFail; }
uint32_t NVSDK_NGX_Parameter_GetULL(...) { return kFail; }
uint32_t NVSDK_NGX_Parameter_GetVoidPointer(...) { return kFail; }
void NVSDK_NGX_Parameter_SetF(...) {}
void NVSDK_NGX_Parameter_SetI(...) {}
void NVSDK_NGX_Parameter_SetUI(...) {}
void NVSDK_NGX_Parameter_SetVoidPointer(...) {}
const wchar_t* GetNGXResultAsString(uint32_t) { return L"NGX unavailable (Android)"; }

}  // extern "C"
