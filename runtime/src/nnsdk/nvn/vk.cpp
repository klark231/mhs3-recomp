#include "nnsdk/nvn/vk.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <mutex>
#include <vector>

#include "nnsdk/ini.h"
#include "nnsdk/nvn/driver.h"
#include "nnsdk/nvn/nvn.h"

namespace nvn {

const char* vk_result_name(VkResult r) {
    switch (r) {
        case VK_SUCCESS: return "VK_SUCCESS";
        case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
        case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
        case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
        case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
        case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
        case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
        case VK_NOT_READY: return "VK_NOT_READY";
        case VK_TIMEOUT: return "VK_TIMEOUT";
        case VK_INCOMPLETE: return "VK_INCOMPLETE";
        case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST (GPU perdida)";
        case VK_ERROR_MEMORY_MAP_FAILED: return "VK_ERROR_MEMORY_MAP_FAILED";
        case VK_ERROR_LAYER_NOT_PRESENT: return "VK_ERROR_LAYER_NOT_PRESENT";
        case VK_ERROR_INCOMPATIBLE_DRIVER: return "VK_ERROR_INCOMPATIBLE_DRIVER";
        case VK_ERROR_TOO_MANY_OBJECTS: return "VK_ERROR_TOO_MANY_OBJECTS";
        case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
        case VK_ERROR_FRAGMENTED_POOL: return "VK_ERROR_FRAGMENTED_POOL";
        case VK_ERROR_UNKNOWN: return "VK_ERROR_UNKNOWN";
        case VK_ERROR_OUT_OF_POOL_MEMORY: return "VK_ERROR_OUT_OF_POOL_MEMORY";
        case VK_ERROR_FRAGMENTATION: return "VK_ERROR_FRAGMENTATION";
        case VK_PIPELINE_COMPILE_REQUIRED: return "VK_PIPELINE_COMPILE_REQUIRED";
        case VK_ERROR_INVALID_SHADER_NV: return "VK_ERROR_INVALID_SHADER_NV";
        default: {
            // 0.26z20: the number, for the codes not named here
            static thread_local char b[40];
            snprintf(b, sizeof b, "VkResult %d", static_cast<int>(r));
            return b;
        }
    }
}

namespace {

// DEPURACIÓN (NIER_SONDA_MEMORIA): cuántas imágenes y cuántas reservas aguanta el driver antes de fallar.
// Las imágenes van todas en una misma reserva, como con gpu_memory.cpp.
void probe_limits(VkContext& c) {
    uint32_t type = 0;
    for (uint32_t k = 0; k < c.memory.memoryTypeCount; k++)
        if (c.memory.memoryTypes[k].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
            type = k;
            break;
        }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = 256ull << 20;
    ai.memoryTypeIndex = type;
    VkDeviceMemory block = VK_NULL_HANDLE;
    vkAllocateMemory(c.device, &ai, nullptr, &block);
    std::vector<VkImage> images;
    std::vector<VkImageView> views;
    VkDeviceSize offset = 0;
    const char* fail = "ninguno";
    for (int n = 0; n < 6000 && block; n++) {
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = VK_FORMAT_R8G8B8A8_UNORM;
        ii.extent = {64, 64, 1};
        ii.mipLevels = ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VkImage img;
        if (vkCreateImage(c.device, &ii, nullptr, &img) != VK_SUCCESS) { fail = "vkCreateImage"; break; }
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(c.device, img, &req);
        offset = (offset + req.alignment - 1) / req.alignment * req.alignment;
        if (offset + req.size > ai.allocationSize || vkBindImageMemory(c.device, img, block, offset) != VK_SUCCESS) {
            vkDestroyImage(c.device, img, nullptr);
            fail = "sin sitio o vkBindImageMemory";
            break;
        }
        offset += req.size;
        images.push_back(img);
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = img;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = ii.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView view;
        if (vkCreateImageView(c.device, &vi, nullptr, &view) != VK_SUCCESS) { fail = "vkCreateImageView"; break; }
        views.push_back(view);
    }
    NVN_LOG("sonda: %zu imágenes con vista en una reserva (falla: %s)\n", images.size(), fail);
    for (VkImageView v : views) vkDestroyImageView(c.device, v, nullptr);
    for (VkImage i : images) vkDestroyImage(c.device, i, nullptr);
    if (block) vkFreeMemory(c.device, block, nullptr);
    std::vector<VkDeviceMemory> mems;
    ai.allocationSize = 64 * 1024;
    for (int n = 0; n < 6000; n++) {
        VkDeviceMemory m;
        if (vkAllocateMemory(c.device, &ai, nullptr, &m) != VK_SUCCESS) break;
        mems.push_back(m);
    }
    NVN_LOG("sonda: %zu reservas de 64 KB\n", mems.size());
    for (VkDeviceMemory m : mems) vkFreeMemory(c.device, m, nullptr);
}

// Driver environment (Settings → Driver → Driver environment, from MH Rise's port): set before the driver loads. Mesa's
// drivers (Turnip) read their debug settings from the environment when the Vulkan instance is created
// (TU_DEBUG=sysmem,nolrz,noubwc, FD_DEV_FEATURES=…), and keep compiled shaders on disk in $HOME/.cache or
// $XDG_CACHE_HOME, which an Android app doesn't have: the app's own files folder instead (a MESA_SHADER_CACHE_DIR of the
// user's own wins).
void driver_environment() {
    if (const char* home = getenv("NIER_INTERNO"); home && *home && !getenv("MESA_SHADER_CACHE_DIR")) {
        const std::string dir = std::string(home) + "/mesa_cache";
        mkdir(dir.c_str(), 0700);
        setenv("MESA_SHADER_CACHE_DIR", dir.c_str(), 0);
        setenv("MESA_GLSL_CACHE_DIR", dir.c_str(), 0);  // (older Mesa's name for it)
        NVN_LOG("driver environment: MESA_SHADER_CACHE_DIR=%s\n", dir.c_str());
    }
    // "env.NAME = value" lines of mhs3.ini
    for (const auto& [key, value] : nnsdk::ini::read()) {
        if (key.compare(0, 4, "env.") != 0 || key.size() == 4) continue;
        setenv(key.c_str() + 4, value.c_str(), 1);
        NVN_LOG("driver environment: %s=%s\n", key.c_str() + 4, value.c_str());
    }
}

bool create(VkContext& c, bool system_driver) {
    driver_environment();
    if (!driver::load(system_driver)) return false;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "Monster Hunter Stories 3 port";
    app.apiVersion = VK_API_VERSION_1_1;
    const char* instance_ext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = instance_ext;
    if (VkResult r = vkCreateInstance(&ici, nullptr, &c.instance); r != VK_SUCCESS) {
        NVN_LOG("vkCreateInstance: %s\n", vk_result_name(r));
        return false;
    }
    driver::load_instance(c.instance);

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(c.instance, &count, nullptr);
    if (!count) {
        NVN_LOG("no hay GPU Vulkan\n");
        return false;
    }
    std::vector<VkPhysicalDevice> gpus(count);
    vkEnumeratePhysicalDevices(c.instance, &count, gpus.data());
    c.gpu = gpus[0];
    vkGetPhysicalDeviceProperties(c.gpu, &c.props);
    {
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &c.subgroup;
        vkGetPhysicalDeviceProperties2(c.gpu, &p2);
        NVN_LOG("subgrupos: tamaño %u, etapas 0x%x, operaciones 0x%x\n", c.subgroup.subgroupSize,
                c.subgroup.supportedStages, c.subgroup.supportedOperations);
    }
    vkGetPhysicalDeviceMemoryProperties(c.gpu, &c.memory);
    NVN_LOG("GPU: %s, Vulkan %u.%u.%u, driver 0x%x\n", c.props.deviceName, VK_VERSION_MAJOR(c.props.apiVersion),
            VK_VERSION_MINOR(c.props.apiVersion), VK_VERSION_PATCH(c.props.apiVersion), c.props.driverVersion);

    uint32_t ext_count = 0;
    vkEnumerateDeviceExtensionProperties(c.gpu, nullptr, &ext_count, nullptr);
    std::vector<VkExtensionProperties> exts(ext_count);
    vkEnumerateDeviceExtensionProperties(c.gpu, nullptr, &ext_count, exts.data());
    for (const char* wanted : {"VK_EXT_external_memory_host", "VK_EXT_vertex_attribute_divisor",
                               "VK_EXT_custom_border_color", "VK_EXT_descriptor_indexing", "VK_EXT_sampler_filter_minmax",
                               "VK_EXT_index_type_uint8", "VK_KHR_sampler_mirror_clamp_to_edge",
                               "VK_EXT_extended_dynamic_state", "VK_KHR_imageless_framebuffer",
                               "VK_EXT_depth_clip_enable", "VK_KHR_dynamic_rendering",
                               VK_QCOM_RENDER_PASS_STORE_OPS_EXTENSION_NAME}) {
        bool found = false;
        for (const VkExtensionProperties& e : exts) found |= strcmp(e.extensionName, wanted) == 0;
        NVN_LOG("extensión %s: %s\n", wanted, found ? "sí" : "no");
    }

    vkGetPhysicalDeviceQueueFamilyProperties(c.gpu, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(c.gpu, &count, families.data());
    c.queue_family = UINT32_MAX;
    for (uint32_t k = 0; k < count && c.queue_family == UINT32_MAX; k++)
        if (families[k].queueFlags & VK_QUEUE_GRAPHICS_BIT && families[k].queueFlags & VK_QUEUE_COMPUTE_BIT)
            c.queue_family = k;
    if (c.queue_family == UINT32_MAX) {
        NVN_LOG("no hay cola gráfica\n");
        return false;
    }

    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = c.queue_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    std::vector<const char*> device_ext = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    bool draw_indirect_count = false;
    // Opcionales: STORE_OP_NONE (Qualcomm) para no guardar los adjuntos que un pase no escribe (ver el ejecutor).
    for (const VkExtensionProperties& e : exts)
        if (strcmp(e.extensionName, VK_QCOM_RENDER_PASS_STORE_OPS_EXTENSION_NAME) == 0) {
            device_ext.push_back(VK_QCOM_RENDER_PASS_STORE_OPS_EXTENSION_NAME);
            c.store_op_none = true;
        } else if (strcmp(e.extensionName, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME) == 0) {
            device_ext.push_back(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
            c.display_timing = true;
        } else if (strcmp(e.extensionName, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) == 0) {
            device_ext.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
            c.push_descriptor = true;
        } else if (strcmp(e.extensionName, VK_KHR_DRAW_INDIRECT_COUNT_EXTENSION_NAME) == 0) {
            device_ext.push_back(VK_KHR_DRAW_INDIRECT_COUNT_EXTENSION_NAME);
            draw_indirect_count = true;
        }
    // Todo lo que soporte el driver (ASTC y BCn para las texturas del juego, lo que pidan los shaders
    // traducidos…), menos robustBufferAccess, que cuesta rendimiento y el juego no lo necesita.
    VkPhysicalDeviceFeatures features{};
    vkGetPhysicalDeviceFeatures(c.gpu, &features);
    features.robustBufferAccess = VK_FALSE;
    c.depth_bias_clamp = features.depthBiasClamp == VK_TRUE;
    c.depth_clamp = features.depthClamp == VK_TRUE;
    c.int64 = features.shaderInt64 == VK_TRUE;  // (enabled with the rest)
    c.logic_op = features.logicOp == VK_TRUE;  // va encendida con el resto (pEnabledFeatures = features)
    // robustBufferAccess: a read past the end of a buffer gives 0 (as Maxwell's constant buffers do) instead of whatever
    // memory is there. MH Rise's port needs it on Mali (GPU page faults there); MH Stories 2 doesn't, and it costs
    // speed, so it's opt-in: <data>/robusto at start-up (Settings → Debug → Guarded buffer reads).
    bool robust = false;
    if (nnsdk::ini::on("robusto")) {
        features.robustBufferAccess = VK_TRUE;
        robust = true;
        NVN_LOG("robustBufferAccess: sí (<datos>/robusto)\n");
    }
    NVN_LOG("límites: salidas de vértice %u, entradas de fragmento %u, geometry entradas %u salidas %u vértices %u\n",
            c.props.limits.maxVertexOutputComponents, c.props.limits.maxFragmentInputComponents,
            c.props.limits.maxGeometryInputComponents, c.props.limits.maxGeometryOutputComponents,
            c.props.limits.maxGeometryOutputVertices);
    NVN_LOG("memoria: máx. %u reservas, granularidad buffer/imagen %llu\n", c.props.limits.maxMemoryAllocationCount,
            static_cast<unsigned long long>(c.props.limits.bufferImageGranularity));
    for (uint32_t k = 0; k < c.memory.memoryHeapCount; k++)
        NVN_LOG("memoria: heap %u de %llu MB, flags 0x%x\n", k, static_cast<unsigned long long>(c.memory.memoryHeaps[k].size >> 20),
                c.memory.memoryHeaps[k].flags);
    NVN_LOG("features: ASTC %d, BC %d, ETC2 %d, geometry %d, tess %d, anisotropía %d, escrituras en vértice %d y fragmento %d, logicOp %d\n",
            features.textureCompressionASTC_LDR, features.textureCompressionBC, features.textureCompressionETC2,
            features.geometryShader, features.tessellationShader, features.samplerAnisotropy,
            features.vertexPipelineStoresAndAtomics, features.fragmentStoresAndAtomics, features.logicOp);
    // For the settings menu (GpuInfo.java), which shows the options of this GPU only (Textures as ASTC without BC)
    if (FILE* g = fopen((nnsdk::ini::data_dir() + "/gpu.txt").c_str(), "w")) {
        fprintf(g, "vendor 0x%x\nbc %d\nastc %d\nname %s\n", c.props.vendorID, features.textureCompressionBC ? 1 : 0,
                features.textureCompressionASTC_LDR ? 1 : 0, c.props.deviceName);
        fclose(g);
    }
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.pEnabledFeatures = &features;
    // shaderFloat16 (solo eso de VK_KHR_shader_float16_int8): lo piden los shaders FP16 de LSFG (lsfg/); sin él,
    // LSFG usa los FP32. El resto del dispositivo no cambia.
    VkPhysicalDeviceShaderFloat16Int8FeaturesKHR float16{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES_KHR};
    for (const VkExtensionProperties& e : exts)
        if (strcmp(e.extensionName, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME) == 0) {
            VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            f2.pNext = &float16;
            vkGetPhysicalDeviceFeatures2(c.gpu, &f2);
        }
    if (float16.shaderFloat16) {
        float16.shaderInt8 = VK_FALSE;
        dci.pNext = &float16;
        device_ext.push_back(VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME);
    }
    // Con <datos>/robusto, también robustBufferAccess2 (VK_EXT_robustness2): los índices leídos fuera del buffer de
    // índices (robustBufferAccess no los cubre) dan 0 en vez de un fallo de página.
    VkPhysicalDeviceRobustness2FeaturesEXT robust2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    if (robust)
        for (const VkExtensionProperties& e : exts)
            if (strcmp(e.extensionName, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME) == 0) {
                VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
                f2.pNext = &robust2;
                vkGetPhysicalDeviceFeatures2(c.gpu, &f2);
                robust2.nullDescriptor = VK_FALSE;
                robust2.robustImageAccess2 = VK_FALSE;
                if (robust2.robustBufferAccess2) {
                    robust2.pNext = const_cast<void*>(dci.pNext);
                    dci.pNext = &robust2;
                    device_ext.push_back(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);
                    NVN_LOG("robustBufferAccess2: sí\n");
                }
            }
    // robustImageAccess (VK_EXT_image_robustness, core in 1.3): a storage image write or texel fetch outside the image
    // is dropped (or reads 0) instead of reaching other memory. On Maxwell an unbound or smaller image does that by
    // itself; here an image the game leaves unbound gets the 1x1 dummy (dummy_storage_), and a fragment shader writing
    // it at every pixel wrote past it. MH Stories 3: the 1264x712 lighting pass (e3a79e37705e2fb5, an image written at
    // c2[0x120]) lost the GPU on Qualcomm's driver when entering the world. Cheap (bounds on images only).
    // <data>/sin_robustez_imagen: off, as before.
    VkPhysicalDeviceImageRobustnessFeaturesEXT image_robust{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_ROBUSTNESS_FEATURES_EXT};
    if (!nnsdk::ini::on("sin_robustez_imagen")) {
        bool ext = false;
        for (const VkExtensionProperties& e : exts)
            ext |= strcmp(e.extensionName, VK_EXT_IMAGE_ROBUSTNESS_EXTENSION_NAME) == 0;
        if (ext) {  // the extension: the instance asks for Vulkan 1.1, so the core 1.3 feature alone is not ours
            VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            f2.pNext = &image_robust;
            vkGetPhysicalDeviceFeatures2(c.gpu, &f2);
            if (image_robust.robustImageAccess) {
                image_robust.pNext = const_cast<void*>(dci.pNext);
                dci.pNext = &image_robust;
                device_ext.push_back(VK_EXT_IMAGE_ROBUSTNESS_EXTENSION_NAME);
            }
        }
        NVN_LOG("robustImageAccess: %s\n", image_robust.robustImageAccess ? "sí" : "no (el driver no lo tiene)");
    }
    // gl_DrawID, gl_BaseVertex y gl_BaseInstance en los shaders traducidos (el DrawID de los multi-draw).
    VkPhysicalDeviceShaderDrawParametersFeatures draw_parameters{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES};
    {
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        f2.pNext = &draw_parameters;
        vkGetPhysicalDeviceFeatures2(c.gpu, &f2);
        draw_parameters.pNext = const_cast<void*>(dci.pNext);
        if (draw_parameters.shaderDrawParameters) dci.pNext = &draw_parameters;
    }
    NVN_LOG("shaderDrawParameters: %s, draw_indirect_count: %s\n", draw_parameters.shaderDrawParameters ? "sí" : "no",
            draw_indirect_count ? "sí" : "no");
    // Bindless (arrays de texturas con índice por píxel), bordes exactos y reducción MIN/MAX: solo lo que se usa.
    auto has_ext = [&](const char* name) {
        for (const VkExtensionProperties& e : exts)
            if (strcmp(e.extensionName, name) == 0) return true;
        return false;
    };
    VkPhysicalDeviceDescriptorIndexingFeaturesEXT indexing_query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES_EXT};
    VkPhysicalDeviceDescriptorIndexingFeaturesEXT indexing{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES_EXT};
    if (has_ext(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        f2.pNext = &indexing_query;
        vkGetPhysicalDeviceFeatures2(c.gpu, &f2);
        NVN_LOG("descriptor_indexing: no uniforme (texturas) %d, runtimeDescriptorArray %d, partiallyBound %d, "
                "updateAfterBind (texturas) %d, variableDescriptorCount %d\n",
                indexing_query.shaderSampledImageArrayNonUniformIndexing, indexing_query.runtimeDescriptorArray,
                indexing_query.descriptorBindingPartiallyBound, indexing_query.descriptorBindingSampledImageUpdateAfterBind,
                indexing_query.descriptorBindingVariableDescriptorCount);
        if (indexing_query.shaderSampledImageArrayNonUniformIndexing) {
            indexing.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
            indexing.pNext = const_cast<void*>(dci.pNext);
            dci.pNext = &indexing;
            device_ext.push_back(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME);
            c.nonuniform_sampled = true;
        }
    }
    VkPhysicalDeviceCustomBorderColorFeaturesEXT border{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    if (has_ext(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        f2.pNext = &border;
        vkGetPhysicalDeviceFeatures2(c.gpu, &f2);
        VkPhysicalDeviceCustomBorderColorPropertiesEXT border_props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &border_props;
        vkGetPhysicalDeviceProperties2(c.gpu, &p2);
        NVN_LOG("custom_border_color: %d, sin formato %d, hasta %u samplers\n", border.customBorderColors,
                border.customBorderColorWithoutFormat, border_props.maxCustomBorderColorSamplers);
        if (border.customBorderColors && border.customBorderColorWithoutFormat) {
            border.pNext = const_cast<void*>(dci.pNext);
            dci.pNext = &border;
            device_ext.push_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
            c.custom_border_color = true;
            c.max_custom_border_samplers = border_props.maxCustomBorderColorSamplers;
        }
    }
    if (has_ext(VK_EXT_SAMPLER_FILTER_MINMAX_EXTENSION_NAME)) {
        device_ext.push_back(VK_EXT_SAMPLER_FILTER_MINMAX_EXTENSION_NAME);
        c.filter_minmax = true;
    }
    // Espejo una vez (NVN MIRROR_CLAMP*): el ejecutor ya usaba MIRROR_CLAMP_TO_EDGE sin pedir la extensión (Vulkan 1.1 la
    // exige; es del núcleo desde 1.2). El Adreno 650 la ofrece.
    if (has_ext(VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME)) {
        device_ext.push_back(VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME);
        c.mirror_clamp_to_edge = true;
    }
    VkPhysicalDeviceBufferDeviceAddressFeaturesKHR bda{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_KHR};
    if (has_ext(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        f2.pNext = &bda;
        vkGetPhysicalDeviceFeatures2(c.gpu, &f2);
        if (bda.bufferDeviceAddress) {
            bda.bufferDeviceAddressCaptureReplay = bda.bufferDeviceAddressMultiDevice = VK_FALSE;
            bda.pNext = const_cast<void*>(dci.pNext);
            dci.pNext = &bda;
            device_ext.push_back(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
            c.buffer_address = true;
        }
    }
    NVN_LOG("[mesh] bufferDeviceAddress: %d\n", c.buffer_address);
    // The game's compute shaders are written for the Switch's 32-thread warp; Turnip runs them at up to 128. Require the
    // size closest to 32 that the driver allows.
    VkPhysicalDeviceSubgroupSizeControlFeaturesEXT sized{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES_EXT};
    if (has_ext(VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        f2.pNext = &sized;
        vkGetPhysicalDeviceFeatures2(c.gpu, &f2);
        VkPhysicalDeviceSubgroupSizeControlPropertiesEXT range{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &range;
        vkGetPhysicalDeviceProperties2(c.gpu, &p2);
        if (sized.subgroupSizeControl && (range.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT)) {
            c.compute_subgroup = std::min(std::max(32u, range.minSubgroupSize), range.maxSubgroupSize);
            sized.computeFullSubgroups = VK_FALSE;
            sized.pNext = const_cast<void*>(dci.pNext);
            dci.pNext = &sized;
            device_ext.push_back(VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME);
        }
        NVN_LOG("[mesh] subgroup size range %u-%u, compute pinned to %u\n", range.minSubgroupSize, range.maxSubgroupSize,
                c.compute_subgroup);
    }
    NVN_LOG("shaderFloat16: %s\n", float16.shaderFloat16 ? "sí" : "no");
    dci.enabledExtensionCount = static_cast<uint32_t>(device_ext.size());
    dci.ppEnabledExtensionNames = device_ext.data();
    VkResult r = vkCreateDevice(c.gpu, &dci, nullptr, &c.device);
    if (r != VK_SUCCESS && device_ext.size() > 1) {  // sin las opcionales, antes que no arrancar
        NVN_LOG("vkCreateDevice con extensiones opcionales: %s; sin ellas\n", vk_result_name(r));
        c.store_op_none = c.display_timing = c.push_descriptor = false;
        c.nonuniform_sampled = c.custom_border_color = c.filter_minmax = c.mirror_clamp_to_edge = false;
        float16.shaderFloat16 = VK_FALSE;
        c.buffer_address = false;
        c.compute_subgroup = 0;
        draw_indirect_count = false;
        dci.pNext = nullptr;
        dci.enabledExtensionCount = 1;
        r = vkCreateDevice(c.gpu, &dci, nullptr, &c.device);
    }
    if (r != VK_SUCCESS) {
        NVN_LOG("vkCreateDevice: %s\n", vk_result_name(r));
        return false;
    }
    vkGetDeviceQueue(c.device, c.queue_family, 0, &c.queue);
    driver::check();
    c.shader_float16 = float16.shaderFloat16;
    if (draw_indirect_count) {
        c.draw_indexed_indirect_count = reinterpret_cast<PFN_vkCmdDrawIndexedIndirectCountKHR>(
            vkGetDeviceProcAddr(c.device, "vkCmdDrawIndexedIndirectCountKHR"));
        c.draw_indirect_count = reinterpret_cast<PFN_vkCmdDrawIndirectCountKHR>(vkGetDeviceProcAddr(c.device, "vkCmdDrawIndirectCountKHR"));
    }
    if (const char* probe = getenv("NIER_SONDA_MEMORIA"); probe && *probe) probe_limits(c);
    return true;
}

}  // namespace

VkContext* vk() {
    static VkContext context;
    static bool ok = false;
    static std::once_flag once;
    std::call_once(once, [] {
        ok = create(context, false);
        if (!ok && driver::custom()) {  // con el driver del usuario no arrancó: el del sistema, en este mismo arranque
            driver::give_up("could not create the instance, GPU or device");
            if (context.device) vkDestroyDevice(context.device, nullptr);
            if (context.instance) vkDestroyInstance(context.instance, nullptr);
            context = VkContext{};
            ok = create(context, true);
        }
    });
    return ok ? &context : nullptr;
}

}  // namespace nvn
