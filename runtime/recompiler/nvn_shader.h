// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Traducción de una etapa NVN (código en memoria: cabecera NVN de 0x30 bytes, SPH de Maxwell e
// instrucciones) a SPIR-V con el recompilador de Eden. Lo usan libnnsdk.so y tools/shadertool.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace nvnshader {

enum class Stage { Vertex, TessControl, TessEval, Geometry, Fragment, Compute };

// Un recurso del shader y su binding en el set 0 (bindings unificados, en el orden de Eden).
struct Resource {
    enum Kind { UniformBuffer, StorageBuffer, TextureBuffer, ImageBuffer, Texture, Image } kind;
    uint32_t binding;
    uint32_t cbuf_index;   // UBO: banco Maxwell (c0..c17). Resto: banco donde está el handle
    uint32_t cbuf_offset;  // offset del handle (texturas/imágenes/SSBO)
    uint32_t texture_type;  // Shader::TextureType para texturas e imágenes
    bool is_depth = false;
    bool is_written = false;
    // Textura o imagen declarada entera (usampler/uimage: Eden con is_integer). Lo decide translate: las de
    // integer_textures (lecturas con texelFetch solo como enteros, imágenes con formato entero o atómicos) y las de
    // Options::integer_handles (la vista enlazada es entera). Va en la caché de SPIR-V (la palabra de reserva).
    bool is_integer = false;
    // Textura declarada input attachment (>= 0: el adjunto de color con ese índice del pase): Options::
    // input_attachment_handles. Su descriptor es VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT. Va en la caché de SPIR-V (en la
    // misma palabra que is_integer).
    int8_t input_attachment = -1;
    // Storage buffer whose word is a bindless constant buffer handle (address >> 4 in bits 0..44, size >> 4 in 45..63),
    // not a raw pointer (Eden's StorageBufferDescriptor::is_handle). Va en la caché de SPIR-V (bit 16 de la palabra 17).
    bool is_handle = false;
    // Texturas con handle partido (textura | sampler leídos de dos sitios y combinados con OR).
    bool has_secondary = false;
    uint32_t secondary_cbuf_index = 0, secondary_cbuf_offset = 0;
    uint32_t shift_left = 0, secondary_shift_left = 0;
    // Texturas: cuántos descriptores tiene (Eden hace un array si el handle sale de un cbuf con índice dinámico: en el
    // pixel shader de luz directa de MH Rise, los decals de c9[0x5c/0x60/0x64 + 128·i] y las sondas de reflexión de
    // c6[0xc83c + 64·i]). El elemento i lee su handle en cbuf_offset + (i << size_shift).
    uint32_t count = 1;
    uint32_t size_shift = 3;
    // Lo que hace el shader con la palabra leída: handle = (palabra & handle_and_mask) | handle_or (el sampler fijo que
    // el compilador ORea: las sondas son (v & 0x7fff) | 0x10b00000).
    uint32_t handle_and_mask = ~0u, handle_or = 0;
    // Set de descriptores: 0 (el del draw) o 1 (kBindlessSet: los arrays con índice dinámico, con bindings propios,
    // ver translate). El set 1 lo comparten los shaders que leen los mismos handles.
    uint32_t set = 0;
};

constexpr uint32_t kBindlessSet = 1;
// The texture pool as a descriptor array (Options::texture_pool_handles): its resources' cbuf_index (Eden's
// TEXTURE_POOL_CBUF_INDEX). Element k is the texture with ID k, with the sampler the executor last saw it bound with.
constexpr uint32_t kTexturePoolBank = 0x7d;
constexpr uint32_t kBindlessPerStage = 16;  // bindings del set 1 por etapa: etapa · 16 + j

// Transform feedback emulado (el Adreno no tiene VK_EXT_transform_feedback). Un vertex shader de captura (escribe
// atributos genéricos y no la posición: Xenoblade deforma así con el viento la hierba alta del campo, draws de puntos con
// el rasterizador descartado que el juego captura en el buffer de skinning y que luego lee como stream 1 de vértices)
// guarda además sus salidas en un SSBO: el recurso lleva este banco ficticio en cbuf_index y el stride en bytes en
// texture_type. Las componentes escritas van seguidas, en el orden de los atributos (genérico 0 x,y,z,w, genérico 1…).
// Por draw lee de c0, en kXfbParams: vértices por instancia, stride efectivo (0 = no capturar: todo cae en los primeros
// bytes) y desplazamiento en bytes dentro del buffer de captura. El índice capturado es instancia · vértices + vértice.
constexpr uint32_t kXfbBank = 0x7e;
// Compute loads through pointers kept in memory: the executor's table of game memory regions and their device
// addresses (also written as 0x7a in the SPIR-V backend).
constexpr uint32_t kTableBank = 0x7a;
constexpr uint32_t kXfbParams = 0x6e0;
// Captura desde un geometry shader (Options::xfb_gs_capture): cuántos vértices lleva el buffer está en la GPU (el GS
// puede emitir 0 o varios por entrada), en un contador de 4 bytes con este banco ficticio (el ejecutor lo enlaza a un
// VkDrawIndirectCommand suyo: DrawTransformFeedback es un draw indirecto con él). c0[kXfbParams] es entonces la
// capacidad del buffer en vértices; +4, el stride; +8, 0.
constexpr uint32_t kXfbCountBank = 0x7f;

struct Translated {
    Stage stage = Stage::Vertex;
    std::vector<uint32_t> spirv;
    std::vector<Resource> resources;
    uint32_t constant_buffer_mask = 0;
    uint32_t constant_buffer_used[32] = {};  // bytes leídos de cada banco (0 si no se usa); 24..29: push constants de NVN2
    // NVN2 compute: c0 is laid out per shader (Nvn2ComputeC0): {1, pb, ub, sb, hb, uniform entries, storage entries,
    // texture handles}; zero when not an NVN2 compute shader. The executor fills its c0 so. Va en la caché de SPIR-V.
    uint32_t nvn2_c0[10] = {};  // {valid, pb, ub, sb, hb, ubos, ssbos, combined textures, separate textures, separate samplers}
    uint64_t input_generics = 0;   // atributos genéricos que lee (vertex: entradas)
    uint64_t output_generics = 0;  // atributos genéricos que escribe (para la etapa siguiente)
    uint32_t color_outputs = 0;    // fragment: salidas de color escritas (bit por RT)
    bool has_brx = false;          // tiene un switch (BRX): Eden leyó su tabla de c1
    bool geometry_passthrough = false;  // geometry shader de paso (copia las salidas del vertex shader)
    bool layer_cull = false;       // variante de tanda de capas que recorta lo de fuera (Options::layer_chunk_cull)
    bool has_bindless_set = false; // tiene arrays de texturas en el set 1 (kBindlessSet)
    bool global_memory_int64 = false;  // 0.26z24: translated again with 64-bit integers (Options::int64)
    int conditional_barriers = 0;  // barreras de grupo dentro de un if/bucle que se quitaron (ver keep_conditional_barriers)
    int uniform_barriers = 0;      // las que se dejaron por estar en flujo uniforme (Options::uniform_barriers; no va en la caché)
    uint32_t integer_textures = 0; // texturas declaradas U32 porque el shader las lee como enteros (no va en la caché)
    int shared_to_local = 0;       // accesos a memoria compartida privada de cada invocación pasados a memoria local
                                   // (ver Options::shared_to_local; no va en la caché de SPIR-V: 0 si sale de ella)
    // Optimizador de SPIRV-Tools (Options::optimize_stages): 1 si el SPIR-V salió de él, -1 si falló (spirv_opt_error; queda
    // el de Eden), 0 si no se intentó. Tampoco va en la caché: 0 si sale de ella.
    int spirv_opt = 0;
    uint32_t spirv_opt_us = 0;     // lo que tardó (validar, optimizar, validar y comparar la interfaz)
    uint32_t spirv_opt_from = 0;   // palabras del de Eden
    std::string spirv_opt_error;
    // Capa escrita por el vertex shader (gl_Layer: Unreal Engine 5 pinta así los cortes de sus texturas 3D, la tabla de
    // color del tonemapper y los volúmenes de luz de los translúcidos, con un draw instanciado). El Adreno 650 no tiene
    // VK_EXT_shader_viewport_index_layer, así que Eden la saca por un genérico libre (LayerPass) y aquí va el geometry
    // shader de paso que la pone (GenerateGeometryPassthrough), para triángulos. Vacío si el shader no escribe la capa.
    // El ejecutor lo mete en la pipeline cuando no hay geometry shader del juego. Va en la caché de SPIR-V.
    std::vector<uint32_t> layer_gs;
    std::string error;             // vacío si salió bien
};

struct Options {
    uint32_t spirv_version = 0x00010300;  // Vulkan 1.1
    uint32_t texture_bound_buffer = 2;  // TEX con índice inmediato: handle en c2[índice·4] (tabla de NVN)
    bool convert_depth_mode = false;
    std::string* ir = nullptr;  // si no es nulo, recibe el IR de Eden en texto (depuración)
    // Compute (de la sección de control del shader): inicio del código, workgroup, memoria compartida.
    uint32_t compute_code_offset = 0x100;
    // La sección de control dice compute (+0x714 == 5). En MH Rise (SDK 11.4) el código de compute empieza sin la
    // cabecera 0x12345679 de NieR: directamente en las instrucciones, en el offset del control (0).
    bool compute_hint = false;
    // Vertex shader en dos programas (VertexA + VertexB de Maxwell): dónde empieza la cabecera SPH del segundo dentro
    // del código (de la sección de control, +0x754); 0 = un solo programa. Es lo que emite el glslc del SDK 8 (código de
    // GPU 1.15: Catherine: Full Body): el primero (SPH con tipo 0, en 0x30) calcula la posición y el segundo (tipo 1) lee
    // el resto de atributos y escribe los genéricos. La GPU los corre seguidos; aquí se traducen los dos y se unen.
    uint32_t vertex_b_offset = 0;
    // Eden quita las barreras de grupo (BAR) dentro de control de flujo condicional; con esto se dejan (correcto si el
    // flujo es uniforme en el grupo, como un bucle con el mismo número de vueltas para todos).
    bool keep_conditional_barriers = false;
    // Sin keep_conditional_barriers: se dejan las barreras condicionales que se demuestra que todo el grupo alcanza a la
    // vez (condiciones hechas solo de constantes, uniforms, el id del grupo y contadores de bucle: UniformBarrierPass de
    // Eden) y solo se quitan las demás. El radix sort del GPU sort de Unreal Engine 5 (los índices de partículas de
    // Niagara) lleva 19 en bucles de vueltas fijas: sin ellas la memoria compartida queda en carrera y cada invocación
    // lee lo que dejó el dispatch anterior; salía bien mientras nada cambiaba y mal el frame en que cambiaba un contador
    // (todos los fuegos de la primera calle desaparecían un frame cada segundo). Solo en compute.
    bool uniform_barriers = true;
    uint32_t workgroup[3] = {1, 1, 1};
    // Bindless de los uniform buffers del juego: arrays con índice dinámico contados hasta el final del cbuf (64 KB), con
    // la máscara y el sampler fijo del handle, y movidos al set 1. Sin esto (<datos>/sin_bindless_arrays al traducir), como
    // antes. nonuniform_indexing: el dispositivo tiene shaderSampledImageArrayNonUniformIndexing (cada píxel lee su
    // decal o su sonda: el índice no es uniforme en el draw).
    bool bindless_arrays = true;
    // NVN2: texture handles the shader loads from memory sample the texture pool through an array of this many descriptors
    // (Eden's HostTranslateInfo::texture_pool_handles; the resource has cbuf_index kTexturePoolBank and the element is the
    // texture ID). 0: such shaders aren't translated, as before.
    uint32_t texture_pool_handles = 4096;
    bool nonuniform_indexing = false;
    uint32_t shared_memory = 0, local_memory = 0;
    // Geometry: genéricos que escribe la etapa anterior (solo esos se declaran como entrada: el Adreno
    // admite 128 componentes y declarar los 32 + la posición se pasa) y topología de entrada
    // (InputTopology de Eden: puntos 0, líneas 1, líneas con adyacencia 2, triángulos 3, con adyacencia 4).
    uint64_t previous_stores = ~0ull;
    int input_topology = 0;
    // Geometry que elige la capa (gl_Layer) pintando por tandas (el controlador del Adreno 650 se cae al crear un
    // framebuffer de más de 16 capas; ver Executor::layer_chunks): la capa que escribe pasa a ser relativa a la primera
    // de la tanda (layer_chunk_base) y las que caen fuera de sus layer_chunk_size capas van a la siguiente, que es de
    // descarte. -1: la capa tal cual.
    int layer_chunk_base = -1;
    uint32_t layer_chunk_size = 15;
    // Además de mandarlas a la capa de descarte, las primitivas de fuera de la tanda se recortan enteras: delante de cada
    // EmitVertex se escribe gl_ClipDistance[0] (1 dentro, -1 fuera). Lo que caía en la capa de descarte se rasterizaba
    // y se sombreaba igual (cada instancia de la niebla de Xenoblade 3, cinco veces: una en su corte y cuatro para
    // nada); recortado no llega al pixel shader. La capa no cambia: si el recorte no hiciera nada, queda como sin él.
    // No se aplica (Translated::layer_cull a false, y el SPIR-V es el de sin recorte) si el shader ya escribe distancias
    // de recorte o si a algún EmitVertex no se le puede poner la condición de su capa (ver nvn_shader.cpp).
    bool layer_chunk_cull = false;
    // Un texelFetch con tipo 1D en la instrucción lee una textura 1D y no un buffer (ver NvnEnvironment::Fetch1DIsBuffer).
    bool fetch_1d_is_texture = false;
    // Subgrupos del dispositivo (VkPhysicalDeviceSubgroupProperties): tamaño, etapas (bits de
    // VkShaderStageFlagBits) y operaciones (VkSubgroupFeatureFlagBits). Sin nada, no se usan.
    uint32_t subgroup_size = 32, subgroup_stages = 0, subgroup_operations = 0;  // NVN NEAR_IS_MINUS_W: z de [-w,w] a [0,w] (Vulkan)
    uint32_t compute_subgroup_size = 0;  // the size compute pipelines require, if any
    // OpGroupNonUniformShuffle con índice dinámico roto en el driver propietario de Qualcomm: Eden lo emula con un
    // OpGroupNonUniformBroadcast por carril y selects (has_broken_spirv_subgroup_shuffle, que Eden pone para
    // VK_DRIVER_ID_QUALCOMM_PROPRIETARY). En MH Rise solo lo usan dos compute de reparto con atómicos por warp
    // (f9dd15e2e79505d8 y 6c483f3226c7c07b: ballot, atomicAdd del primer carril y su base repartida con shuffle).
    bool broken_subgroup_shuffle = false;
    // OpUnreachable tras un salto indirecto (BRX: ningún destino coincide) mal optimizado en el driver de Qualcomm: el
    // skinning de la cara del cazador (793657b4) tomaba el caso que pone los pesos a cero (1/0 → NaN, la cabeza no se
    // ve). Se emite OpReturn: nunca se ejecuta y no le da al compilador nada que suponer.
    bool broken_unreachable = false;
    // 0.26z29: OpVectorExtractDynamic on a subgroup mask or ballot (uvec4) indexed by gl_SubgroupInvocationID / 32 is
    // refused by Qualcomm's proprietary compiler (vkCreateComputePipelines: VK_ERROR_UNKNOWN). Eden's
    // has_broken_spirv_subgroup_mask_vector_extract_dynamic picks the word with four selects instead. Found with
    // tools/vkcheck on an Adreno 730 (driver 512.615): 22 of MH Stories 3's 117 compute shaders were refused, and the
    // smallest one compiled as soon as that index was a constant; nothing else it was tried with changed anything.
    bool broken_mask_extract = false;
    // 0.26z24: the device has shaderInt64. A shader whose global memory accesses can't be tied to a storage buffer
    // ("Storage buffer failed to track") is then translated again with 64-bit integers, so those accesses go through
    // Eden's search of the bound storage buffers instead of reading 0 and dropping writes (MH Stories 3: loops on those
    // zeros hung the GPU on entering the world, VK_ERROR_DEVICE_LOST).
    bool int64 = false;
    // Memoria compartida que solo es privada de cada invocación (el compilador de NVN derrama registros ahí, en
    // tid·28 + k en el skinning de la cara) a la memoria local (Private): con esos stores a Workgroup dentro de los casos
    // de un switch, el driver de Qualcomm dejaba los pesos a cero (NaN en todo el grupo). Solo si se demuestra que las
    // ventanas de las invocaciones no se solapan (nvn_shader.cpp, shared_to_local). <datos>/sin_compartida_privada: como antes.
    bool shared_to_local = true;
    // Mali (ARM's driver): sin/cos of a big angle (a time in seconds times a speed, after some minutes of play) come out
    // wrong, and GOD EATER 3's glittering floors then blow up into huge glows. precise_trig takes each angle down to
    // [-pi, pi] first, in fp32 (x - 2pi * round(x / 2pi), the 2pi in two parts). finite_colors: a pixel shader's
    // colours with NaN as 0 and no bigger than 65504 (the most an RGBA16F target holds), so one bad pixel can't spread
    // through the bloom. Both on Mali unless <data>/no_mali_trig, <data>/no_mali_finite (at translation).
    bool precise_trig = false;
    bool finite_colors = false;
    // Etapas (bit 1 << Stage) cuyo SPIR-V se pasa por el optimizador de SPIRV-Tools (spirv_opt.cpp: el -O de spirv-opt
    // sin tocar la interfaz ni los bindings) antes de devolverlo. El driver de Qualcomm compila mal el flujo con banderas
    // que deja Eden al estructurar los gotos (un BRX deshecho: el skinning de la cara del cazador, 793657b4, tomaba el
    // caso de los pesos a cero) y con -O se arregla. Si no valida o el optimizador falla, queda el de Eden
    // (Translated::spirv_opt). 0: nada (shadertool sin SPIRV_OPT).
    uint32_t optimize_stages = 0;
    // c1: las constantes que el compilador dejó tras el código (sección de control 0x700..0x704). Son parte
    // del programa, así que se conocen al traducir: Eden lee de ahí las tablas de salto de BRX/JMX
    // (un switch del shader). Sin ellas todas las entradas valían 0 y los casos no se traducían.
    const uint8_t* constants = nullptr;
    uint32_t constants_size = 0;
    // Operación lógica OR emulada (el dispositivo no tiene la feature logicOp: el Adreno 650). Bit k: el render target de
    // color k (entero) se escribe con OR. El pixel shader lee lo que ya tiene con un texelFetch entero en su píxel de una
    // textura más (Resource con cbuf_index kLogicOrBank y cbuf_offset k: el ejecutor le enlaza la copia "sombra" del
    // adjunto, la de antes del draw) y escribe previo | nuevo en cada componente. Xenoblade la pide en el RG32UI de las
    // máscaras de sondas IBL (ml::DrShdLgtGlobalIBL::renderLinkList). 0: nada (la traducción de siempre).
    uint32_t logic_or_targets = 0;
    // Render targets de color enteros del draw (bit k: el k): su salida del pixel shader se declara uvec4
    // (unsigned_color_targets) o ivec4 (signed_color_targets) y se escribe con los bits del registro tal cual (OpBitcast),
    // lo que hace Eden con RuntimeInfo::color_output_types en un dispositivo de verdad. Sin esto todas son vec4 y, en un
    // adjunto UINT/SINT, Vulkan no define lo que queda escrito (el tipo de la salida tiene que coincidir con el formato
    // numérico del adjunto). Xenoblade escribe así el RG32UI de las listas de sondas IBL y el R8UI del stencil a media
    // resolución (e300cd99). Lo pone program.cpp (integer_variant) con lo que tiene enlazado el draw. 0: vec4 (como antes).
    uint32_t unsigned_color_targets = 0, signed_color_targets = 0;
    // Alpha test fijo de NVN (nvnColorStateSetAlphaTest + nvnCommandBufferSetAlphaRef): NVNalphaFunc (1 NEVER … 8 ALWAYS;
    // 0: no hay) y la referencia. Solo pixel shaders: al acabar, descarta el fragmento si el alpha del render target 0 no
    // pasa la comparación (RuntimeInfo::alpha_test_func de Eden, AlphaTest en emit_spirv_special.cpp). Lo pone
    // program.cpp (alpha_test_variant) con el estado del draw. La hierba de hoja ancha de MH Stories 2 recorta así la mata.
    uint32_t alpha_test_func = 0;
    float alpha_test_ref = 0;
    // Vertex shader: transform feedback emulado aunque tenga control de flujo o escriba la posición (la variante de captura
    // que pide el ejecutor con una captura activa; ver add_xfb_capture). false: solo los de captura evidentes.
    bool xfb_capture_always = false;
    // Geometry shader: transform feedback de lo que emite (add_xfb_capture_gs). Cada EmitVertex del stream 0 reserva un
    // hueco con un atómico en el contador (kXfbCountBank) y escribe ahí las componentes genéricas que el shader tenga
    // puestas, seguidas y en el orden de los atributos (como el del vertex shader). Las partículas de Xenoblade 3 se
    // simulan así: un GS (no de paso) que mata las que acaban (no las emite) y crea las nuevas desde un punto.
    bool xfb_gs_capture = false;
    // Vertex shader: atributos enteros del draw (bit k: el genérico k), con el tipo de su formato. uint/sint: entrada
    // uvec4/ivec4 y los bits tal cual al registro (OpBitcast), que es lo que da Maxwell con un formato _UINT/_SINT;
    // uscaled/sscaled (los *32_UI2F/_I2F de NVN, que van como UINT/SINT): entrada entera convertida a float en el shader.
    // Vulkan pide que el tipo de la entrada coincida con el formato numérico del atributo; Eden las declara todas vec4 y
    // con un formato entero lo que llega es indefinido: el Adreno da los bits, pero MoltenVK convierte (3 → 3.0f) y los
    // índices de huesos del skinning de Xenoblade 3 (RGBA8UI) salían basura: personajes invisibles en las GPU de Apple. Lo pone
    // program.cpp (vertex_input_variant) con los formatos del draw. 0: vec4 (como antes).
    uint32_t uint_vertex_inputs = 0, sint_vertex_inputs = 0, uscaled_vertex_inputs = 0, sscaled_vertex_inputs = 0;
    // Texturas e imágenes que se declaran enteras (usampler/uimage) por la dirección de su handle (banco, offset), además
    // de las que deduce integer_textures del propio código: las que el draw tiene enlazadas con una vista entera (stencil
    // de un depth-stencil, R8UI…). Leer una vista entera con un sampler float es indefinido en Vulkan y en el Adreno da 0
    // (commit 9aa6cb0). Vacío: como siempre.
    std::vector<std::pair<uint32_t, uint32_t>> integer_handles;
    // Pixel shader: texturas (por la dirección de su handle) que son un adjunto de color del pase que el draw está
    // escribiendo y que el shader lee en su propio píxel (mezcla programable de NVN: el juego pone una barrera
    // ORDER_FRAGMENTS_TILED antes). Se declaran input attachment con ese índice y cada muestreo es un subpassLoad: el
    // ejecutor las enlaza al pase (misma subpasada, con autodependencia) en vez de cortar el pase y copiarlas.
    struct InputAttachment {
        uint32_t cbuf_index, cbuf_offset, attachment;
    };
    std::vector<InputAttachment> input_attachment_handles;
    // Imágenes (SULD/SUST/SUATOM) con formato entero en la instrucción o con atómicos: declaradas uimage. Sin esto
    // (<datos>/sin_imagenes_enteras al traducir) un R32UI se declaraba OpTypeImage %float … R32ui (no válido en Vulkan:
    // VUID-StandaloneSpirv-Image-04965) y los atómicos ni se traducían.
    bool integer_images = true;
    // Switch 2 (NVN2): the stage's NVN2 control section (magic 0x98761234, version 0xc9, 0xd8 bytes). The code is then
    // Ampere (sm_86) machine code: 128-bit instructions with no scheduling words, after a 0x80-byte SPH in the graphics
    // stages and from the first byte in compute. It's lowered into Maxwell code (Eden-NS2's frontend/ampere) that Eden's
    // Maxwell frontend translates as any other: see translate. nullptr: a Switch 1 (NVN) shader.
    const uint8_t* nvn2_control = nullptr;
};

// NVN2 control section (Switch 2): magic and version at +0, the instructions' length (SPH included) at +0x38, the c1
// constant segment between +0x40 and +0x44 (offsets in the code area), the stage at +0x56 (0 vertex, 1 pixel, 5 compute,
// 6 task, 7 mesh), the compute thread group at +0x58 (three u32) and shared memory at +0x64.
constexpr uint32_t kNvn2ControlVersion = 0xc9;
constexpr uint32_t kNvn2ControlSize = 0xd8;
// The first word of a program header (SPH): type 1 (VTG) or 2 (pixel), version 4, and the shader type that goes with it
// (bits 10..13: 1..4 vertex, tessellation and geometry; 5 pixel). The type and version alone also match some first
// instructions of compute code (P3R: 00067882, a UMOV, whose shader type would be 14).
inline bool looks_like_sph(uint32_t word) {
    const uint32_t type = word & 0x1f, version = (word >> 5) & 0x1f, kind = (word >> 10) & 0xf;
    return version == 4 && ((type == 1 && kind >= 1 && kind <= 4) || (type == 2 && kind == 5));
}
// Whether a code area is the one an NVN2 control section describes: a graphics stage starts with the SPH of its kind
// (vertex 1, pixel 2), compute without one, and the program ends where the control section says (+0x38, the length
// with the SPH): the last instruction before that which isn't a NOP is the closing BRA to itself. True for every
// shader of P3R's dumps whose code was its own (316) and false for every one that wasn't (another shader's code,
// zeros). Tessellation stages are only checked for not being empty.
inline bool nvn2_code_matches(const uint8_t* code, size_t size, const uint8_t* control) {
    const uint8_t stage = control[0x56];
    uint32_t length = 0, first = 0;
    std::memcpy(&length, control + 0x38, 4);
    if (size < 16) return false;
    std::memcpy(&first, code, 4);
    const uint32_t header = stage == 5 ? 0 : 0x80;
    // The SPH's type and shader kind for the stage: vertex 1/1, pixel 2/5, geometry 1/4.
    const uint32_t kind = (first >> 10) & 0xf;
    if (stage == 5 ? looks_like_sph(first)
                   : stage <= 2 && (!looks_like_sph(first) || (first & 0x1f) != (stage == 1 ? 2u : 1u) ||
                                    kind != (stage == 0 ? 1u : stage == 1 ? 5u : 4u)))
        return false;
    if (stage > 2 && stage != 5) return length <= size && length > header;
    if (length > size || length <= header || (length - header) % 16) return false;
    for (uint32_t at = length - 16; at >= header; at -= 16) {
        uint32_t w[4];
        std::memcpy(w, code + at, 16);
        const uint32_t opcode = w[0] & 0xfff;
        if (opcode == 0x918) {  // NOP
            if (at == header) return false;
            continue;
        }
        return opcode == 0x947 && w[1] == 0xfffffff0u;
    }
    return false;
}
// NVN2 compute: address and size of uniform buffer i (from 5 on; 0..4 are the banks c3..c7) at c0[this + 16·i].
constexpr uint32_t kNvn2ComputeUniformTable = 0x10;
// NVN2 compute's driver constants in c0, laid out per shader from its control section (as PRAGMATA's in Asterwake,
// dmsh_build.py / InstEmitAmpere.cs AMapC0): push block 0 at 0x10 (+0xa9: its words), push block 1 after it (+0xaa),
// then the uniform entries (+0xb1 of them, 16 bytes each: the bindless constant buffer handle of uniform slot j, the
// hardware's layout), the storage entries (+0xb2: address and size), the texture handles (+0xb3, 8 bytes each).
struct Nvn2ComputeC0 {
    bool valid = false;
    uint32_t pb = 0x10, ub = 0x10, sb = 0x10, hb = 0x10;
    uint32_t ubos = 0, ssbos = 0, textures = 0;  // textures: the combined handles at hb
    uint32_t separate_textures = 0, separate_samplers = 0;  // after them, in that order (then the images)
};
Nvn2ComputeC0 nvn2_compute_c0(const uint8_t* control);
// NVN2 push constants: the graphics blocks (0 shared, 1 + stage index each stage's own) are banks 24 + block; compute's
// two blocks sit in c0 (Nvn2ComputeC0). 0x100 bytes a block.
constexpr uint32_t kNvn2PushBank = 24, kNvn2PushBlock = 0x100, kNvn2GraphicsPushBlocks = 6;
bool is_nvn2_control(const void* control);

// Banco ficticio de las texturas que añade logic_or_targets (los de Maxwell van de 0 a 17).
constexpr uint32_t kLogicOrBank = 0x100;

constexpr uint32_t kNvnHeaderSize = 0x30;
constexpr uint32_t kNvnCodeMagic = 0x12345678;         // gráficos: cabecera + SPH en 0x30, código en 0x80
constexpr uint32_t kNvnComputeCodeMagic = 0x12345679;  // compute: sin SPH, código donde diga el control

// code apunta a la cabecera NVN; max_size acota las lecturas (hasta el final del memory pool).
bool translate(const uint8_t* code, size_t max_size, const Options& options, Translated& out);

const char* stage_name(Stage s);

// Pasa un módulo por el optimizador (spirv_opt.cpp). Si no se puede (no valida, falla un pase, el resultado no valida o
// cambia la interfaz o los recursos) devuelve false con el motivo en error y deja spirv como estaba.
bool optimize_spirv(std::vector<uint32_t>& spirv, std::string& error);

// Cada etapa numera sus recursos desde su propia base (todas comparten el set 0 del pipeline).
constexpr uint32_t kBindingsPerStage = 64;
uint32_t binding_base(Stage s);

}  // namespace nvnshader
