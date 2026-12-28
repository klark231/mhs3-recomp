// SPDX-License-Identifier: GPL-3.0-or-later
// nvnProgram*: el motor usa un programa por etapa. Cada etapa trae su código (dirección de GPU =
// de CPU, dentro de un memory pool) y su sección de control. Al fijar los shaders se traducen a
// SPIR-V con el recompilador de Eden (runtime/recompiler) y se crea el VkShaderModule.
// Los que fallan se vuelcan a <datos>/shaders/ para estudiarlos con tools/shadertool.
// Las traducciones se guardan en nvn::spirv_cache (memoria y <datos>/spirv.bin): el mismo código con las mismas opciones
// no se vuelve a traducir, ni en esta partida ni en las siguientes con el mismo traductor.

#include <pthread.h>
#include <sys/resource.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "nnsdk/runtime.h"
#include "nnsdk/nvn/commands.h"
#include "nnsdk/nvn/nvn.h"
#include "nnsdk/nvn/flags.h"
#include "nnsdk/nvn/hud.h"
#include "nnsdk/nvn/objects.h"
#include "nnsdk/nvn/spirv_cache.h"
#include "nvn_shader.h"
#include "nvn_traductor_huella.h"  // NVN_TRADUCTOR_HUELLA (la genera runtime/recompiler/CMakeLists.txt)

namespace {

struct ShaderData {
    uint64_t code;        // dirección del código
    const void* control;  // sección de control
};

nvn::Objects<nvn::Program> g_programs;
std::atomic<int> g_translated{0}, g_failed{0};
// DEPURACIÓN: huellas distintas traducidas. Si son muchas menos que las traducciones, el juego crea varios programas con
// el mismo código y cada uno se traduce (2,5-4 ms en NvnSubmit) y lleva sus propias pipelines (ver translate_stage).
std::mutex g_prints_mutex;
std::unordered_set<uint64_t> g_prints;
std::atomic<int64_t> g_translate_us{0};
std::atomic<int> g_cache_hits{0};
std::atomic<int64_t> g_cache_us{0};
std::atomic<int> g_opt_done{0}, g_opt_failed{0};  // traducciones pasadas por spirv-opt y las que no pudo
std::atomic<int64_t> g_opt_us{0};
// El hilo de la precarga (prefetch_loop): sus fallos no se cuentan ni se vuelcan (el código pudo cambiar o liberarse entre
// SetShaders y la traducción; el ejecutor lo vuelve a intentar al enlazarlo).
thread_local bool t_prefetch = false;
// Traducción aplazada (ensure_translated): con t_defer, translate_stage no traduce un compute de la lista de aplazables
// que no esté en la caché de SPIR-V; lo dice en t_deferred y lo hace un hilo aparte (deferred_loop).
thread_local bool t_defer = false, t_deferred = false;
thread_local bool t_defer_graphics = false;  // ...y también las etapas gráficas (sus draws van a pases recurrentes)
bool deferrable(uint64_t print);
void record_shader(const nvn::ProgramStage& stage, size_t bound, uint64_t print);  // (the shader pack, below)
void start_warmup();

// Cambia si cambia lo que entra en la clave de la caché (translation_key) o cómo se usa lo traducido.
// 2: Options::optimize_stages (spirv-opt).
constexpr uint32_t kKeyVersion = 33;  // 31: guarded UISETP/USEL, MATCH.ANY, SURED.U64, ULOP3 predicate, FSET uniform B, SHF with constant C, whole code for BRX shaders, global-memory buffers skipped when undeclared; 30: UIMAD with an immediate addend (0x4a4), 3D SULD.P; 29: TXQ with a level register, TLD.LL on 2D arrays (patch txq-tld-ll); 0.26z24: raw global memory without Int64 (uvec2 addresses) instead of zeros  // 27: predicated REDUX; 26: TLD4/TEX/TLD .F16 results through a register handle, TLD.LZ with an offset, SURED, FRND.F16, F2I from a high half, I2F to F16, F16 packs no longer swapped; 25: NVN2 compute handle tables: combined (0xb3), separate textures (0xb4), separate samplers (0xb5), Translated::nvn2_c0[10]; 24: compute texture count from 0xb4; 23: Switch 2 S32 shared atomics and warp min/max (REDUX.S32), 1D surface stores; 22: NVN2 bindless constant buffers (cx[URh]: global loads at the handle; storage buffers bound from a handle, Resource::is_handle), compute c0 laid out per shader (Translated::nvn2_c0), push constant banks 24..29 (constant_buffer_used[32]); 21: the Switch 2 control section (0xd8 bytes) in the key, as the translator reads it (shaders broken only after a restart); 20: Switch 2 compute reads its uniform buffer 13 table as c16 (IndirectConstantBank: pointers and texture/image handles tracked), USHF/UPRMT/TXQ.B/guarded ULOP3 lowering; 19: Switch 2 code copied at nvnProgramSetShaders (what was cached under a print was another shader); 18: GS de paso marcado (Translated::geometry_passthrough) y variante de captura de transform feedback (Xenoblade 3); 17: vertex shader en dos programas, VertexA + VertexB (glslc del SDK 8, Catherine: Full Body); 15: barreras condicionales en flujo uniforme, dentro (UniformBarrierPass; eden-zzzzzzzzz-barreras-uniformes.patch); 13: los image buffers llevan is_written e is_integer (texel buffers en el ejecutor); 12: Unreal Engine 5 (imágenes atómicas enteras, PRMT, IMUL32I, handles en memoria local; eden-zzzzzzz-unreal-engine-5.patch); 11: 11: la consulta de tamaño (TXQ) usa el descriptor de quien muestrea la misma textura (eden-zzzzzz-txq-comparte-descriptor.patch); 10: QuadBroadcast/QuadSwap sin subgrupos en la etapa = valor propio (eden-zzzzz-quad-sin-subgrupos.patch); 9: FSWZADD 0xD7 con operando U32 y sus usos sin QuadBroadcast por carril de gl_FragCoord (Castlevania); 3: gl_FragDepth sin convertir de DepthMode; 4: texturas enteras (Xenoblade); 5: transform feedback emulado; 6: derivadas gruesas (QuadBroadcast de FSWZADD 0xD7) como OpDPdx/yCoarse; 7: sin VariablePointersStorageBuffer en shaders sin storage buffers (eden-zzz-cas-solo-con-ssbo.patch); 8: F2I con abs en el bit 49 y neg en el 45 (eden-zzzz-f2i-abs-neg.patch)

// <datos>/spirv.bin: se empieza a leer con el primer programa del juego, bastante antes de su primer draw.
// <datos>/sin_cache_spirv al arrancar: sin fichero (y, en vivo, sin buscar ni guardar: se traduce todo como antes).
void open_spirv_cache() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (NVN_FLAG("sin_cache_spirv")) return;
        const char* data = getenv("NIER_DATA");
        nvn::spirv_cache::global().open(std::string(data ? data : "/sdcard/NieR") + "/spirv.bin", NVN_TRADUCTOR_HUELLA);
        start_warmup();
    });
}

// Copia hasta size bytes sin caerse si la memoria se acaba antes (devuelve lo copiado).
size_t safe_copy(void* dst, const void* src, size_t size) {
    iovec local{dst, size}, remote{const_cast<void*>(src), size};
    ssize_t n = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    return n > 0 ? static_cast<size_t>(n) : 0;
}

void dump_code(uint64_t code, const std::string& name) {
    const char* data = getenv("NIER_DATA");
    std::string dir = std::string(data ? data : "/sdcard/NieR") + "/shaders";
    mkdir(dir.c_str(), 0775);
    std::vector<uint8_t> buf(64 * 1024);
    size_t n = safe_copy(buf.data(), reinterpret_cast<const void*>(code), buf.size());
    if (FILE* f = fopen((dir + "/" + name + ".code").c_str(), "wb")) {
        fwrite(buf.data(), 1, n, f);
        fclose(f);
    }
}

// Switch 2 shaders, kept for working on the translator away from the phone: each one the game binds, once, as
// <data>/switch2_shaders/<print>.ctl (its NVN2 control section, 0xd8 bytes) and <print>.code (the code area: SPH,
// instructions and c1). The bug report carries the folder. At most 4096 shaders and 96 MB; <data>/no_nvn2_dump: none.
void dump_nvn2(uint64_t print, const void* control, uint64_t code, size_t bound) {
    static std::mutex m;
    static std::unordered_set<uint64_t> done;
    static size_t bytes = 0;
    static bool off = NVN_FLAG("no_nvn2_dump");
    if (off || !print || !control) return;
    const auto* c = static_cast<const uint8_t*>(control);
    uint32_t end = 0;
    memcpy(&end, c + 0x44, 4);  // the code area's length
    const size_t n = std::min<size_t>(end, bound);
    if (!n || n > 0x200000) return;
    std::lock_guard lock(m);
    if (done.size() >= 4096 || bytes + n > (96u << 20) || !done.insert(print).second) return;
    const char* data = getenv("NIER_DATA");
    const std::string dir = std::string(data ? data : "/sdcard/NieR") + "/switch2_shaders";
    mkdir(dir.c_str(), 0775);
    char name[40];
    snprintf(name, sizeof name, "/%016llx", static_cast<unsigned long long>(print));
    std::vector<uint8_t> buf(n);
    if (safe_copy(buf.data(), reinterpret_cast<const void*>(code), n) != n) return;
    struct stat st;
    if (stat((dir + name + ".code").c_str(), &st) == 0) return;  // from an earlier run
    if (FILE* f = fopen((dir + name + ".ctl").c_str(), "wb")) {
        fwrite(c, 1, nvnshader::kNvn2ControlSize, f);
        fclose(f);
    }
    if (FILE* f = fopen((dir + name + ".code").c_str(), "wb")) {
        fwrite(buf.data(), 1, n, f);
        fclose(f);
    }
    bytes += n;
}

// Hasta dónde se puede leer código: el final del memory pool que lo contiene.
size_t code_bound(uint64_t address) {
    size_t bound = 0;
    nvn::g_memory_pools.find_if([&](const void*, const nvn::MemoryPool& p) {
        auto start = reinterpret_cast<uint64_t>(p.storage);
        if (address < start || address >= start + p.size) return false;
        bound = start + p.size - address;
        return true;
    });
    return bound;
}

// Dónde acaba el código: donde empiezan sus constantes, code + control[0x700]. También sin constantes (c1 vacía: en la
// sección de control 0x700 == 0x704, ensure_translated no le pone constants): en MH Rise son el 39 % de los shaders
// volcados (266 de 680, casi todos los vertex y muchos compute), que antes no tenían huella (0) ni clave de la caché de
// SPIR-V y se volvían a traducir siempre, en cada programa repetido y en cada partida (segunda partida con la caché, 4-11:
// 824 de 1700 etapas no salieron de ella). Lo que el traductor lee acaba ahí: con todo lo de detrás cambiado al azar, los
// 680 shaders volcados salen iguales (comprobado en el Mac con el traductor de este commit). 0 si no se sabe (sin sección
// de control).
// Vertex shader en dos programas (VertexA + VertexB; nvnshader::Options::vertex_b_offset): la sección de control de un
// vertex shader (+0x714 == 0) lista sus programas en +0x748 {cabecera SPH, tamaño, registros} y +0x754 (el segundo). Con
// uno solo el segundo va a ceros. Así salen los 1234 vertex shader de Catherine: Full Body (glslc del SDK 8): +0x700 es
// el final del primer trozo de código y +0x704 el del segundo; no llevan constantes (c1).
// Devuelve dónde empieza la cabecera del segundo programa, o 0.
uint32_t vertex_b_offset(const void* control) {
    if (!control) return 0;
    const auto* c = static_cast<const uint8_t*>(control);
    uint32_t stage, first, second, second_size, total;
    memcpy(&stage, c + 0x714, 4);
    memcpy(&first, c + 0x748, 4);
    memcpy(&second, c + 0x754, 4);
    memcpy(&second_size, c + 0x758, 4);
    memcpy(&total, c + 0x704, 4);
    const bool dual = stage == 0 && first == nvnshader::kNvnHeaderSize && second > first && second_size &&
                      second + second_size <= total && total <= 0x100000;
    return dual ? second : 0;
}

size_t code_length(const nvn::ProgramStage& stage) {
    if (stage.control && vertex_b_offset(stage.control)) {  // los dos programas: hasta el final del segundo
        uint32_t total = 0;
        memcpy(&total, static_cast<const uint8_t*>(stage.control) + 0x704, 4);
        return total;
    }
    if (stage.constants > stage.code) return static_cast<size_t>(stage.constants - stage.code);
    if (!stage.control) return 0;
    uint32_t begin = 0;
    memcpy(&begin, static_cast<const uint8_t*>(stage.control) + 0x700, 4);
    return begin <= 0x100000 ? begin : 0;
}

// Huella del código de un shader (FNV-1a hasta donde empiezan sus constantes): identifica el programa entre partidas.
// bound: hasta dónde se puede leer (code_bound).
uint64_t code_print(const nvn::ProgramStage& stage, size_t bound) {
    const size_t n = code_length(stage);
    if (!n || n > bound) return 0;
    const auto* p = reinterpret_cast<const uint8_t*>(stage.code);
    uint64_t h = 0xcbf29ce484222325ULL;
    for (size_t k = 0; k < n; k++) h = (h ^ p[k]) * 0x100000001b3ULL;
    return h;
}

// ¿Está la huella en <datos>/<file>? Una huella hexadecimal por línea, o "*": todas. Cada lista se lee una vez.
bool listed_in(const char* file, uint64_t print) {
    static std::mutex m;
    static std::unordered_map<std::string, std::vector<uint64_t>> lists;
    std::lock_guard lock(m);
    auto [it, fresh] = lists.try_emplace(file);
    if (fresh) {
        const char* data = getenv("NIER_DATA");
        if (FILE* f = fopen((std::string(data ? data : ".") + "/" + file).c_str(), "r")) {
            char line[64];
            while (fgets(line, sizeof line, f)) it->second.push_back(line[0] == '*' ? ~0ULL : strtoull(line, nullptr, 16));
            fclose(f);
        }
    }
    for (uint64_t x : it->second)
        if (x == print || x == ~0ULL) return true;
    return false;
}

// Compute con switch que se traducen con sus tablas de c1 a pesar de todo: los de <datos>/con_c1.
bool c1_allowed(uint64_t print) { return listed_in("con_c1", print); }

// Etapas cuyo SPIR-V pasa por el optimizador de SPIRV-Tools (nvnshader::Options::optimize_stages; recompiler/spirv_opt.cpp:
// el -O de spirv-opt sin tocar la interfaz ni los bindings). El driver de Qualcomm compila mal el flujo con banderas que
// deja Eden al deshacer un BRX (el skinning de la cara del cazador, 793657b4, tomaba el caso de los pesos a cero) y con
// -O sale bien. Los compute; con <datos>/spirv_opt_todas, todas las etapas. <datos>/sin_spirv_opt: ninguna, como antes.
// Se miran una vez, con el primer shader (al arrancar): van en la clave de la caché, así que cambiarlos solo retraduce.
uint32_t spirv_opt_stages() {
    static const uint32_t stages = [] {
        uint32_t s = 1u << static_cast<uint32_t>(nvnshader::Stage::Compute);
        if (NVN_FLAG("sin_spirv_opt")) s = 0;
        else if (NVN_FLAG("spirv_opt_todas")) s = 0x3F;
        NVN_LOG("spirv-opt: %s\n", !s ? "apagado (sin_spirv_opt)" : s == 0x3F ? "todas las etapas (spirv_opt_todas)" : "compute");
        return s;
    }();
    return stages;
}

// Lo que hizo spirv-opt con una traducción recién hecha (las de la caché no lo dicen): cuenta, y una línea por huella.
void note_spirv_opt(uint64_t print, const nvnshader::Translated& t) {
    if (!t.spirv_opt) return;
    (t.spirv_opt > 0 ? g_opt_done : g_opt_failed)++;
    g_opt_us += t.spirv_opt_us;
    static std::mutex m;
    static std::unordered_set<uint64_t> seen;
    {
        std::lock_guard lock(m);
        if (!seen.insert(print).second) return;
    }
    if (t.spirv_opt > 0)
        NVN_LOG("shader %016llx (%s): spirv-opt, %u → %zu palabras en %.1f ms\n", static_cast<unsigned long long>(print),
                nvnshader::stage_name(t.stage), t.spirv_opt_from, t.spirv.size(), t.spirv_opt_us / 1000.0);
    else
        NVN_LOG("shader %016llx (%s): spirv-opt no pudo (%s, %.1f ms); queda el SPIR-V de Eden\n",
                static_cast<unsigned long long>(print), nvnshader::stage_name(t.stage), t.spirv_opt_error.c_str(),
                t.spirv_opt_us / 1000.0);
}

// Compute cuyas barreras "en flujo condicional" están en bucles uniformes (el mismo número de vueltas en todo el grupo,
// sin returns antes: Eden las marca solo por estar dentro del bucle): dejarlas es lo correcto, y sin ellas la memoria
// compartida queda en carrera entre los waves de 64 del Adreno. Se dejan siempre, sin <datos>/con_barrera (que sigue
// valiendo para otras huellas). La traducción sin ellas se guarda en ProgramStage::stripped_module: cada una tiene su
// interruptor en vivo para volver a ella, y <datos>/sin_barrera_uniforme las vuelve todas.
// - 4be66a3c6a29b5be: la exposición automática (grupo de 1024, dispatch 1 1 1 tras el histograma 7 4 1 del 60x33).
//   Suma prefija Hillis-Steele de los 1024 bins en memoria compartida (paso 1, 2, 4… 512: leer el vecino, barrera,
//   escribir, barrera; la salida del bucle solo depende del paso), primer bin B con acumulado > total·c3[6], medida =
//   c3[2]·c3[3]^((B − 0,5)/1024) media con las 8 anteriores (s2: exposición + 8 medidas) y exposición = 1/media. Sin las
//   dos barreras del bucle los 16 waves suman a destiempo: en Kamura de día B salía ~704 (medida 0,827, exposición 1,21)
//   cuando el 91 % del 60x33 está bajo c3[2] = 0,15 (B = 0, exposición 6,67). El tonemap usa s0·ubo1[0] (EV de la escena
//   en el ubo1 del vertex shader: 0,574 en Kamura), así que salía 0,69 en vez de 3,83: unas 5,5 veces más oscuro. El
//   título no lo nota (rango [1, 1]: exposición 1) y la selección de personaje tampoco (no mide: usa la última
//   exposición, con EV 4).
// - acb571ff14d6945f: reducciones en árbol de 8 pasos (grupo de 256, min/max de floats en memoria compartida, una
//   barrera por vuelta, dos bucles con contador de 7 a 0). Mismo defecto; qué calcula aún sin confirmar.
struct UniformBarrierShader {
    uint64_t print;
    const char* name;  // para el log
};
constexpr UniformBarrierShader kUniformBarrierShaders[] = {
    {0x4be66a3c6a29b5beull, "exposición automática (sin_barrera_exposicion)"},
    {0xacb571ff14d6945full, "reducción de 256 (sin_barrera_reduccion)"},
};

int uniform_barrier_entry(uint64_t print) {
    for (size_t k = 0; k < std::size(kUniformBarrierShaders); k++)
        if (kUniformBarrierShaders[k].print == print) return static_cast<int>(k);
    return -1;
}

// Clave de la caché: todo lo que decide la traducción. El código hasta sus constantes (lo que hay tras ellas no es del
// programa), las constantes que se le dan (c1), las opciones (las del dispositivo y los interruptores incluidos) y las
// listas y variables de depuración que la cambian. Sin sección de control no se sabe dónde acaba el código: sin clave.
bool translation_key(const nvn::ProgramStage& stage, size_t bound, const nvnshader::Options& o, bool keep_barriers,
                     nvn::spirv_cache::Key& key) {
    const size_t n = code_length(stage);
    if (!n || n > bound) return false;
    nvn::spirv_cache::Hasher h;
    h.u32(kKeyVersion);
    h.u64(n);
    h.bytes(reinterpret_cast<const void*>(stage.code), n);
    h.u32(o.spirv_version);
    h.u32(o.texture_bound_buffer);
    h.u32(o.convert_depth_mode);
    h.u32(o.compute_code_offset);
    h.u32(o.compute_hint);
    h.u32(o.vertex_b_offset);
    for (uint32_t w : o.workgroup) h.u32(w);
    h.u32(o.shared_memory);
    h.u32(o.local_memory);
    h.u32(o.bindless_arrays);
    h.u32(o.nonuniform_indexing);
    h.u64(o.previous_stores);
    h.u32(static_cast<uint32_t>(o.input_topology));
    // layer_chunk_cull en el bit 30: sin él la clave es la de siempre (lo ya guardado sigue valiendo).
    h.u32(static_cast<uint32_t>(o.layer_chunk_base + 1) | o.layer_chunk_size << 16 | (o.layer_chunk_cull ? 1u << 30 : 0u) |
          (o.fetch_1d_is_texture ? 1u << 31 : 0u));
    h.u32(o.subgroup_size);
    h.u32(o.compute_subgroup_size);
    h.u32(o.subgroup_stages);
    h.u32(o.subgroup_operations);
    h.u32(o.broken_subgroup_shuffle);
    h.u32(o.broken_unreachable);
    if (o.broken_mask_extract) h.u32(0x6d61736bu);  // only when on: other drivers keep their cache
    h.u32(o.shared_to_local);
    if (o.precise_trig || o.finite_colors) h.u32(0x7716u | (o.precise_trig ? 1u : 0u) << 16 | (o.finite_colors ? 1u : 0u) << 17);
    h.u32(o.uniform_barriers);
    h.u32(o.optimize_stages);
    if (o.int64) h.u32(0x49363436u);  // 0.26z24: only when on (otherwise the keys stay the same)
    // Switch 2: the translator reads the control section too (stage, attribute and constant layout), so two stages with the
    // same code and constants but another section shared one entry, and a later start could get the other one's translation.
    // (Content only: the section holds no addresses.)
    if (o.nvn2_control) h.bytes(o.nvn2_control, nvnshader::kNvn2ControlSize);
    h.u32(o.constants ? o.constants_size : ~0u);
    if (o.constants) h.bytes(o.constants, o.constants_size);
    h.u32(keep_barriers);
    const char* no_discard = getenv("NIER_SIN_DESCARTE");
    h.u32(no_discard && *no_discard);
    // La variante de logic_or_variant (OR emulado): solo si la hay, así las claves de siempre no cambian (la caché sigue).
    if (o.logic_or_targets) h.u32(0x4c4f5200u | o.logic_or_targets);
    if (o.xfb_capture_always) h.u32(0x58464241u);  // la variante de captura (xfb_variant): solo si lo es
    if (o.xfb_gs_capture) h.u32(0x58474300u);       // la del geometry shader (xfb_gs_variant)
    // La de entradas de vértice enteras (vertex_input_variant): solo si lo es.
    if (o.uint_vertex_inputs || o.sint_vertex_inputs || o.uscaled_vertex_inputs || o.sscaled_vertex_inputs) {
        h.u32(0x56494e00u);
        h.u32(o.uint_vertex_inputs);
        h.u32(o.sint_vertex_inputs);
        h.u32(o.uscaled_vertex_inputs);
        h.u32(o.sscaled_vertex_inputs);
    }
    // La variante entera (integer_variant) y <datos>/sin_imagenes_enteras: solo si las hay (las claves de siempre igual).
    if (o.unsigned_color_targets || o.signed_color_targets || !o.integer_handles.empty()) {
        h.u32(0x494e5400u);
        h.u32(o.unsigned_color_targets);
        h.u32(o.signed_color_targets);
        h.u32(static_cast<uint32_t>(o.integer_handles.size()));
        for (const auto& [bank, offset] : o.integer_handles) h.u32(bank), h.u32(offset);
    }
    if (!o.integer_images) h.u32(0x494d4700u);
    // La de alpha test (alpha_test_variant): solo si lo es.
    if (o.alpha_test_func) {
        uint32_t ref;
        memcpy(&ref, &o.alpha_test_ref, sizeof ref);
        h.u32(0x414c5400u | o.alpha_test_func);
        h.u32(ref);
    }
    // La de adjuntos leídos en su píxel (feedback_variant): solo si los hay.
    if (!o.input_attachment_handles.empty()) {
        h.u32(0x53554250u);
        h.u32(static_cast<uint32_t>(o.input_attachment_handles.size()));
        for (const auto& a : o.input_attachment_handles) h.u32(a.cbuf_index), h.u32(a.cbuf_offset), h.u32(a.attachment);
    }
    key = h.key();
    return true;
}

// bound: hasta dónde se puede leer el código; 0, el final de su memory pool (la precarga traduce una copia suya).
bool translate_stage(nvn::ProgramStage& out, uint64_t previous_stores = ~0ull, int input_topology = 0, size_t bound = 0) {
    if (previous_stores == ~0ull) previous_stores = out.previous_stores;  // las variantes de una generics_variant
    if (!bound) bound = out.code_size ? out.code_size : code_bound(out.code);
    if (!bound) {
        if (!t_prefetch) NVN_LOG("shader en 0x%llx fuera de cualquier memory pool\n", static_cast<unsigned long long>(out.code));
        return false;
    }
    auto start = std::chrono::steady_clock::now();
    nvnshader::Options options;
    options.convert_depth_mode = nvn::g_depth_mode == 0;
    bool nvn2_not_graphics = false;  // ensure_translated's deferral: an NVN2 compute (or mesh...) stage
    if (out.control) {  // compute: inicio del código (+0x708), workgroup (+0x748) y memoria compartida (+0x754)
        const auto* control = static_cast<const uint8_t*>(out.control);
        memcpy(&options.compute_code_offset, control + 0x708, 4);
        memcpy(options.workgroup, control + 0x748, 12);
        memcpy(&options.shared_memory, control + 0x754, 4);
        for (uint32_t& w : options.workgroup) w = std::max(w, 1u);
        uint32_t stage = 0;
        memcpy(&stage, control + 0x714, 4);
        options.compute_hint = stage == 5;
        if (nvnshader::is_nvn2_control(control)) {
            options.nvn2_control = control;  // Switch 2: Ampere code
            // NVN2 keeps the stage at +0x56 (5 compute; 0..2 vertex, pixel, geometry), not at +0x714: read there, every
            // Switch 2 compute counted as graphics and was deferred to the background thread with the draws of recurring
            // passes, and its dispatches were skipped until it was ready. A one-time dispatch was lost for good: P3R's
            // area lighting builds (volumetric lightmap, at each load: green, white or magenta light until the next load,
            // different from load to load) and MH Stories 3's GPU-driven passes. Found through the P3R-Android port's
            // notes (ducvd89: "Wait for lighting shaders"). Anything not vertex, pixel or geometry is not deferred.
            // (Not options.compute_hint: that one is in the cache key and the translator's own test.)
            nvn2_not_graphics = control[0x56] > 2;
        }
        options.vertex_b_offset = vertex_b_offset(control);
        if (options.vertex_b_offset) {  // en un vertex shader esos campos son sus programas, no el workgroup
            for (uint32_t& w : options.workgroup) w = 1;
            options.shared_memory = 0;
        }
    }
    // c1 (constantes tras el código): Eden lee de ahí las tablas de salto de los BRX (switch del shader). En los shaders
    // gráficos sí: sin ellas los casos no se traducen y el valor del switch queda con basura (la piel mojada de 2B y 9S,
    // con el azul a 13000-64512 y un halo de bloom enorme). En compute no: el único con switch que hemos visto (huella
    // 3e672e96e2eb85c5, un evaluador de curvas de 12 casos) con sus casos colgaba la GPU (en la demo del título, al
    // cargar las Ruinas, en combate) y sus resultados salían magenta (menú, salpicaduras, objetos resaltados). Sin
    // tablas cae siempre en el mismo camino, como hasta ahora. <datos>/con_c1 añade huellas (o "*": todos).
    uint32_t magic = 0;
    memcpy(&magic, reinterpret_cast<const void*>(out.code), 4);
    // Los compute de MH Rise no llevan la cabecera y sí usan sus tablas de c1: el skinning de los personajes es un compute
    // con switch y sin tablas los cuerpos desaparecen (solo quedaba el pelo). La excepción de NieR no aplica a ellos.
    const bool compute = magic == nvnshader::kNvnComputeCodeMagic;
    const uint64_t print = code_print(out, bound);
    out.print = print;
    {
        std::lock_guard lock(g_prints_mutex);
        g_prints.insert(print);
    }
    if (!t_prefetch) record_shader(out, bound, print);
    if (options.nvn2_control) dump_nvn2(print, options.nvn2_control, out.code, bound);
    // DEPURACIÓN: <datos>/volcar_huellas (una huella por línea, al arrancar): su código a <datos>/shaders/huella_<huella>
    // al traducirse, sin esperar a una traza (para shadertool: los geometry shaders no llegan a dibujar con MoltenVK).
    if (listed_in("volcar_huellas", print)) {
        char name[48];
        snprintf(name, sizeof name, "huella_%016llx", static_cast<unsigned long long>(print));
        dump_code(out.code, name);
        if (out.control) dump_code(reinterpret_cast<uint64_t>(out.control), std::string(name) + "_ctrl");
    }
    if (out.constants && (!compute || c1_allowed(print))) {
        options.constants = reinterpret_cast<const uint8_t*>(out.constants);
        options.constants_size = out.constants_size;
    }
    options.previous_stores = previous_stores;
    options.input_topology = input_topology;
    options.layer_chunk_base = out.layer_chunk_base;
    options.layer_chunk_cull = out.layer_chunk_cull;
    options.logic_or_targets = out.logic_or_targets;  // logic_or_variant (0 en las etapas del juego)
    options.unsigned_color_targets = out.unsigned_color_targets;  // integer_variant (0 y vacío en las del juego)
    options.signed_color_targets = out.signed_color_targets;
    options.integer_handles = out.integer_handles;
    options.input_attachment_handles = out.input_attachments;  // feedback_variant (vacío en las del juego)
    options.alpha_test_func = out.alpha_test_func;  // alpha_test_variant (0 en las del juego)
    options.alpha_test_ref = out.alpha_test_ref;
    options.xfb_capture_always = out.xfb_capture_always;  // xfb_variant (false en las del juego)
    options.xfb_gs_capture = out.xfb_gs_capture;          // xfb_gs_variant (false en las del juego)
    options.uint_vertex_inputs = out.uint_vertex_inputs;  // vertex_input_variant (0 en las del juego)
    options.sint_vertex_inputs = out.sint_vertex_inputs;
    options.uscaled_vertex_inputs = out.uscaled_vertex_inputs;
    options.sscaled_vertex_inputs = out.sscaled_vertex_inputs;
    // Imágenes con formato entero en la instrucción o con atómicos, declaradas uimage (nvnshader::Options::integer_images):
    // el R32UI de las sondas IBL se declaraba float y los 35 pixel shaders con imageAtomicOr de shd_lgt.wishp no validaban.
    // <datos>/sin_imagenes_enteras al traducir (al arrancar): como antes.
    options.integer_images = !NVN_FLAG("sin_imagenes_enteras");
    if (nvn::VkContext* c = nvn::vk()) {
        options.subgroup_size = c->subgroup.subgroupSize;
        options.compute_subgroup_size = c->compute_subgroup;
        options.subgroup_stages = c->subgroup.supportedStages;
        options.subgroup_operations = c->subgroup.supportedOperations;
        // Subgroups smaller than the Switch's warp of 32 (Mali Valhall/5th gen: 16; from MH Rise's port): Eden only
        // knows equal or bigger ones, and a vote or ballot of the game's would see half a warp. On ARM's driver in MH
        // Rise that lit scenes by their glowing parts only (the light lists came out empty): what MH Stories 2 shows on
        // MediaTek phones. There, no subgroup operations in shaders: Eden emulates the votes as if each invocation were
        // its own warp. Quad operations are the exception (a quad is 4 invocations on any GPU): the game's own
        // derivatives still work (tools/patches/eden_quad_butterfly.py). PanVK (Mesa) handles 16 fine, so it keeps
        // them. In MH Stories 2 the dark scenes on MediaTek turned out to be the BC textures (bcn.h), and the device's
        // subgroups are faster, so this is opt-in: <data>/mali_subgroups at translation (Settings → Debug);
        // <data>/no_quad_derivatives: no quads either. A new set of translations (the options are in the cache key).
        static const bool panvk = [c] {
            VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            p2.pNext = &driver;
            if (vkGetPhysicalDeviceProperties2) vkGetPhysicalDeviceProperties2(c->gpu, &p2);
            return driver.driverID == VK_DRIVER_ID_MESA_PANVK;
        }();
        if (options.subgroup_size < 32 && !panvk && NVN_FLAG("mali_subgroups")) {
            static bool logged = false;
            if (!logged) {
                logged = true;
                NVN_LOG("subgroups of %u (under the warp of 32): no subgroup operations in shaders%s\n",
                        options.subgroup_size, NVN_FLAG("no_quad_derivatives") ? "" : " but quad swaps");
            }
            constexpr uint32_t kBasic = 0x1, kQuad = 0x80;
            options.subgroup_operations &= NVN_FLAG("no_quad_derivatives") ? 0u : (kBasic | kQuad);
        }
        // Como Eden con el driver propietario de Qualcomm (vendorID 0x5143): shuffle con índice dinámico emulado.
        // <datos>/sin_shuffle_qualcomm al traducir (al arrancar): el OpGroupNonUniformShuffle de siempre.
        options.broken_subgroup_shuffle = c->props.vendorID == 0x5143 && !NVN_FLAG("sin_shuffle_qualcomm");
        // 0.26z29: Qualcomm's own driver (not Turnip, which has the same vendor ID) refuses a dynamic index into a
        // subgroup mask or ballot vector (nvnshader::Options::broken_mask_extract). <data>/sin_extract_qualcomm at
        // translation: the plain OpVectorExtractDynamic.
        static const bool qualcomm_driver = [c] {
            VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            p2.pNext = &driver;
            if (vkGetPhysicalDeviceProperties2) vkGetPhysicalDeviceProperties2(c->gpu, &p2);
            // Without the query (Vulkan 1.0 drivers), by vendor: Turnip always answers it.
            return driver.driverID ? driver.driverID == VK_DRIVER_ID_QUALCOMM_PROPRIETARY : c->props.vendorID == 0x5143;
        }();
        options.broken_mask_extract = qualcomm_driver && !NVN_FLAG("sin_extract_qualcomm");
        // <datos>/sin_return_qualcomm al traducir (al arrancar): el OpUnreachable de siempre.
        // En las Mali (vendorID 0x13B5: el driver de ARM y PanVK) también, como en MH Rise: nunca se ejecuta, y sus
        // compiladores son los que menos se han probado. <datos>/no_return_mali: el OpUnreachable de siempre en ellas.
        options.broken_unreachable = (c->props.vendorID == 0x5143 && !NVN_FLAG("sin_return_qualcomm")) ||
                                     (c->props.vendorID == 0x13B5 && !NVN_FLAG("no_return_mali"));
        // Mali (ARM's driver; not PanVK): sin/cos of big angles taken to [-pi, pi] first, and pixel colours kept finite
        // (nvnshader::Options::precise_trig / finite_colors: GOD EATER 3's floors glowing after some minutes on MediaTek).
        // <data>/no_mali_trig, <data>/no_mali_finite at translation: as before. In the cache key: a new set of translations.
        const bool arm = c->props.vendorID == 0x13B5 && !panvk;
        options.precise_trig = (arm || NVN_FLAG("precise_trig")) && !NVN_FLAG("no_mali_trig");
        // Finite colours on every GPU in Persona 3 Reload: NaN or Inf pixels in its HDR scene (the Adreno too) went through the
        // bloom and the temporal AA into a white screen, gone with the extreme preset (no bloom, no temporal AA).
        // <data>/no_finite_colors (or the old no_mali_finite) at translation: as before (Mali only).
        options.finite_colors = !NVN_FLAG("no_finite_colors") && !NVN_FLAG("no_mali_finite");
        static bool trig_logged = false;
        if (!trig_logged && (options.precise_trig || options.finite_colors)) {
            trig_logged = true;
            NVN_LOG("shaders: sin/cos with their angles brought into range%s, pixel colours kept finite%s\n",
                    options.precise_trig ? "" : " (off)", options.finite_colors ? "" : " (off)");
        }
        // <datos>/sin_no_uniforme al traducir: sin la decoración NonUniform (si el driver se lleva mal con ella).
        options.nonuniform_indexing = c->nonuniform_sampled && !NVN_FLAG("sin_no_uniforme");
        // Raw global memory (not tied to a storage buffer) now works without Int64 too (the translator compares uvec2
        // addresses); <data>/con_int64 at translation: those shaders translated with 64-bit integers instead, on a GPU
        // that has them (nvnshader::Options::int64).
        options.int64 = c->int64 && NVN_FLAG("con_int64");
    }
    // Bindless de los uniform buffers del juego (arrays hasta el final del cbuf, máscara y sampler fijo del handle; ver
    // nvnshader::Options). <datos>/sin_bindless_arrays al traducir (al arrancar): como antes; los arrays que ya hacía Eden
    // siguen en el set 1. <datos>/sin_bindless apaga la resolución en vivo.
    options.bindless_arrays = !NVN_FLAG("sin_bindless_arrays");
    // Memoria compartida privada de cada invocación (spill del compilador de NVN) a memoria local: el skinning de la cara
    // (793657b4f1e65631) salía NaN en el Adreno con esos stores a Workgroup en los casos de su switch.
    // <datos>/sin_compartida_privada al traducir (al arrancar): se queda en Workgroup, como antes.
    options.shared_to_local = !NVN_FLAG("sin_compartida_privada");
    // Barreras de grupo en bucles e ifs uniformes: se dejan (nvnshader::Options::uniform_barriers). <datos>/
    // sin_barreras_uniformes al traducir (al arrancar): como antes, todas las condicionales fuera.
    options.uniform_barriers = !NVN_FLAG("sin_barreras_uniformes");
    // spirv-opt (spirv_opt_stages). <datos>/sin_spirv_opt_huellas: sin él para esas huellas (una por línea), para aislar
    // un shader que salga mal.
    options.optimize_stages = spirv_opt_stages();
    if (options.optimize_stages && listed_in("sin_spirv_opt_huellas", print)) options.optimize_stages = 0;
    // Barreras de grupo dentro de un if o un bucle: Eden las quita (una barrera que no todos alcanzan cuelga la GPU),
    // pero sin ellas la memoria compartida queda en carrera. Se dejan en las de kUniformBarrierShaders (bucles uniformes)
    // y en las de <datos>/con_barrera (huellas o "*"). De las primeras también se guarda la traducción sin ellas
    // (stripped), para sus interruptores en vivo (use_stripped_module); en la caché, con su propia clave (keep = false).
    const int barrier_entry = uniform_barrier_entry(print);
    const bool keep = barrier_entry >= 0 || listed_in("con_barrera", print);
    out.uniform_barrier_entry = static_cast<int8_t>(barrier_entry);
    open_spirv_cache();
    nvn::spirv_cache::Key key, stripped_key;
    const bool cacheable = !NVN_FLAG("sin_cache_spirv") && translation_key(out, bound, options, keep, key);
    // La clave de la traducción sin barreras: la que se guarda de las de la lista y la que queda si con ellas no se puede.
    const bool stripped_cacheable = cacheable && keep && translation_key(out, bound, options, false, stripped_key);
    const bool cached = cacheable && nvn::spirv_cache::global().find(key, out.shader);
    if (cached) out.cache_key = key;  // el precalentado de pipelines la apunta
    if (!cached && t_defer && cacheable &&  // en segundo plano (ensure_translated)
        ((compute || options.compute_hint || nvn2_not_graphics) ? deferrable(print) : t_defer_graphics)) {
        t_deferred = true;
        return false;
    }
    nvnshader::Translated stripped;
    bool have_stripped = false, barriers_kept = cached;
    bool ok = cached;
    if (!cached) {
        ok = nvnshader::translate(reinterpret_cast<const uint8_t*>(out.code), bound, options, out.shader);
        // Con qué clave queda out.shader en la caché: la de keep, salvo que con las barreras no se haya podido traducir
        // (entonces es la de sin ellas, y la de keep se vuelve a intentar en la partida siguiente).
        const nvn::spirv_cache::Key* final_key = cacheable ? &key : nullptr;
        if (ok && out.shader.shared_to_local)
            NVN_LOG("shader %016llx (%s): memoria compartida privada de cada invocación a memoria local (%d accesos)\n",
                    static_cast<unsigned long long>(print), nvnshader::stage_name(out.shader.stage), out.shader.shared_to_local);
        if (ok && out.shader.uniform_barriers)
            NVN_LOG("shader %016llx (%s): %d barreras en flujo condicional uniforme, se dejan\n",
                    static_cast<unsigned long long>(print), nvnshader::stage_name(out.shader.stage), out.shader.uniform_barriers);
        if (ok && out.shader.conditional_barriers) {
            NVN_LOG("shader %016llx (%s): %d barreras en flujo condicional, %s%s%s\n", static_cast<unsigned long long>(print),
                    nvnshader::stage_name(out.shader.stage), out.shader.conditional_barriers, keep ? "se dejan" : "quitadas",
                    barrier_entry >= 0 ? ", bucle uniforme conocido: " : "",
                    barrier_entry >= 0 ? kUniformBarrierShaders[barrier_entry].name : "");
            char name[40];
            snprintf(name, sizeof name, "barrera_%016llx", static_cast<unsigned long long>(print));
            dump_code(out.code, name);
            if (out.control) dump_code(reinterpret_cast<uint64_t>(out.control), std::string(name) + "_ctrl");
            if (keep) {
                options.keep_conditional_barriers = true;
                nvnshader::Translated kept;
                // Las barreras no cambian los recursos (el mismo layout vale para las dos). Si con ellas no se puede
                // traducir, se queda la de siempre (antes el fallo dejaba el shader sin traducir).
                if (nvnshader::translate(reinterpret_cast<const uint8_t*>(out.code), bound, options, kept) &&
                    kept.resources.size() == out.shader.resources.size()) {
                    if (barrier_entry >= 0) {
                        stripped = std::move(out.shader);
                        have_stripped = true;
                        if (stripped_cacheable) nvn::spirv_cache::global().insert(stripped_key, stripped);
                    }
                    out.shader = std::move(kept);
                    barriers_kept = true;
                } else {
                    NVN_LOG("shader %016llx: con las barreras no se pudo traducir (%s); se quedan quitadas\n",
                            static_cast<unsigned long long>(print), kept.error.c_str());
                    final_key = stripped_cacheable ? &stripped_key : nullptr;
                }
            }
        } else if (ok) {
            barriers_kept = true;  // no tenía: con o sin keep es la misma
        }
        if (ok && final_key) {
            nvn::spirv_cache::global().insert(*final_key, out.shader);
            out.cache_key = *final_key;
        }
        if (ok && out.shader.global_memory_int64)
            NVN_LOG("shader %016llx (%s): memoria global sin buffer conocido, traducido con enteros de 64 bits\n",
                    static_cast<unsigned long long>(print), nvnshader::stage_name(out.shader.stage));
        if (ok) note_spirv_opt(print, out.shader);
    }
    // Reemplazo: <datos>/spirv_reemplazo/<huella>.spv, el mismo SPIR-V (mismos recursos y bindings) pasado por spirv-opt
    // fuera. El driver de Qualcomm compila mal el flujo con banderas que deja Eden al deshacer un BRX en el skinning de la
    // cara del cazador (793657b4): toma el caso que pone los pesos a cero (1/0 → NaN y la cabeza no se dibuja); con el
    // switch reconstruido por spirv-opt -O sale bien (el intérprete da lo mismo bit a bit que el original). Es el mismo
    // shader para cualquier cara. Ahora lo hace spirv_opt_stages en la Flip con todos los compute (sale el mismo módulo);
    // si hay fichero, gana el fichero. <datos>/sin_reemplazo_spirv al arrancar: el traducido de siempre.
    const bool variant = out.logic_or_targets || out.unsigned_color_targets || out.signed_color_targets ||
                         !out.integer_handles.empty() || !out.input_attachments.empty() || out.xfb_capture_always || out.xfb_gs_capture || out.uint_vertex_inputs ||
                         out.sint_vertex_inputs || out.uscaled_vertex_inputs || out.sscaled_vertex_inputs;
    if (ok && !NVN_FLAG("sin_reemplazo_spirv") && !variant) {  // el reemplazo es de la etapa del juego
        const char* data = getenv("NIER_DATA");
        char file[96];
        snprintf(file, sizeof file, "/spirv_reemplazo/%016llx.spv", static_cast<unsigned long long>(print));
        if (FILE* f = fopen((std::string(data ? data : ".") + file).c_str(), "rb")) {
            std::vector<uint32_t> words;
            uint32_t w;
            while (fread(&w, 4, 1, f) == 1) words.push_back(w);
            fclose(f);
            if (words.size() > 5 && words[0] == 0x07230203u) {
                out.shader.spirv = std::move(words);
                NVN_LOG("shader %016llx (%s): SPIR-V reemplazado por <datos>%s (%zu palabras)\n", static_cast<unsigned long long>(print),
                        nvnshader::stage_name(out.shader.stage), file, out.shader.spirv.size());
            }
        }
    }
    if (cached && barrier_entry >= 0) {  // de la caché: la sin barreras, de la suya o traducida ahora (una vez por partida)
        have_stripped = stripped_cacheable && nvn::spirv_cache::global().find(stripped_key, stripped);
        if (!have_stripped) {
            nvnshader::Options plain = options;
            plain.keep_conditional_barriers = false;
            have_stripped = nvnshader::translate(reinterpret_cast<const uint8_t*>(out.code), bound, plain, stripped) &&
                            stripped.resources.size() == out.shader.resources.size();
            if (have_stripped && stripped_cacheable) nvn::spirv_cache::global().insert(stripped_key, stripped);
        }
    }
    if (ok && barrier_entry >= 0)
        NVN_LOG("shader %016llx: %s, %s%s\n", static_cast<unsigned long long>(print), kUniformBarrierShaders[barrier_entry].name,
                barriers_kept ? "con las barreras de sus bucles" : "SIN las barreras de sus bucles (no se pudo con ellas)",
                barriers_kept && !have_stripped ? " (sin la traducción de antes para su interruptor)" : "");
    const int64_t us =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
    if (cached) {
        g_cache_hits++;
        g_cache_us += us;
    } else {
        g_translate_us += us;
        nvn::DropStats& d = nvn::g_drop_stats;
        (t_prefetch ? d.prefetched : d.translated_live).fetch_add(1, std::memory_order_relaxed);
        (t_prefetch ? d.prefetch_ns : d.translated_live_ns).fetch_add(static_cast<uint64_t>(us) * 1000, std::memory_order_relaxed);
    }
    if (!ok && t_prefetch) return false;
    if (!ok) {
        int n = g_failed++;
        NVN_LOG("shader %d no se pudo traducir: %s\n", n, out.shader.error.c_str());
        if (n < 32) {
            dump_code(out.code, "fallo" + std::to_string(n));
            if (out.control) dump_code(reinterpret_cast<uint64_t>(out.control), "fallo" + std::to_string(n) + "_ctrl");
        }
        return false;
    }
    if (listed_in("volcar_huellas", print)) {  // DEPURACIÓN: el código de esas huellas, para shadertool
        char name[40];
        snprintf(name, sizeof name, "huella_%016llx", static_cast<unsigned long long>(print));
        dump_code(out.code, name);
        if (out.control) dump_code(reinterpret_cast<uint64_t>(out.control), std::string(name) + "_ctrl");
        NVN_LOG("shader %016llx (%s) volcado\n", static_cast<unsigned long long>(print), nvnshader::stage_name(out.shader.stage));
    }
    if (out.shader.has_brx) {  // para ampliar la lista de c1_allowed sin adivinar
        NVN_LOG("shader %016llx (%s) con switch: tablas de c1 %s\n", static_cast<unsigned long long>(print),
                nvnshader::stage_name(out.shader.stage), options.constants ? "sí" : "no");
        if (NVN_FLAG("volcar_brx")) {  // DEPURACIÓN: su código y su sección de control, para estudiarlo con shadertool
            char name[40];
            snprintf(name, sizeof name, "brx_%016llx", static_cast<unsigned long long>(print));
            dump_code(out.code, name);
            if (out.control) dump_code(reinterpret_cast<uint64_t>(out.control), std::string(name) + "_ctrl");
        }
    }
    nvn::VkContext* c = nvn::vk();
    VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = out.shader.spirv.size() * sizeof(uint32_t);
    info.pCode = out.shader.spirv.data();
    if (VkResult r = vkCreateShaderModule(c->device, &info, nullptr, &out.module); r != VK_SUCCESS) {
        NVN_LOG("vkCreateShaderModule: %s\n", nvn::vk_result_name(r));
        return false;
    }
    out.spirv_id = nvn::spirv_identity(out.shader);
    if (have_stripped) {  // la sin las barreras de sus bucles, para el interruptor en vivo
        VkShaderModuleCreateInfo si{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        si.codeSize = stripped.spirv.size() * sizeof(uint32_t);
        si.pCode = stripped.spirv.data();
        if (vkCreateShaderModule(c->device, &si, nullptr, &out.stripped_module) != VK_SUCCESS) out.stripped_module = VK_NULL_HANDLE;
    }
    int n = ++g_translated;
    if (n % 100 == 0) {
        size_t distinct = 0;
        {
            std::lock_guard lock(g_prints_mutex);
            distinct = g_prints.size();
        }
        NVN_LOG("%d shaders traducidos (%lld ms en total, %zu huellas distintas), %d fallidos; %d de la caché de SPIR-V "
                "(%lld ms); spirv-opt: %d, %d que no pudo (%lld ms)\n",
                n, static_cast<long long>(g_translate_us / 1000), distinct, g_failed.load(), g_cache_hits.load(),
                static_cast<long long>(g_cache_us / 1000), g_opt_done.load(), g_opt_failed.load(),
                static_cast<long long>(g_opt_us / 1000));
    }
    return true;
}

}  // namespace

nvn::Program* nvn::find_program(const void* program) { return g_programs.get(program); }

namespace {

// Las constantes del propio shader (su c1), tras el código: code + control[0x700] hasta code + control[0x704].
void set_stage_constants(nvn::ProgramStage& stage) {
    if (!stage.control) return;
    const auto* control = static_cast<const uint8_t*>(stage.control);
    uint32_t begin, end;
    memcpy(&begin, control + 0x700, 4);
    memcpy(&end, control + 0x704, 4);
    if (vertex_b_offset(control)) return;  // entre +0x700 y +0x704 está el segundo programa, no constantes
    if (end > begin && end - begin <= 0x10000) {
        stage.constants = stage.code + begin;
        stage.constants_size = end - begin;
    }
}

// --- Precarga ---
// Cada etapa se traducía la primera vez que se enlazaba, en NvnSubmit con el frame parado: 2,5-4 ms por shader y, los
// compute (pasan por spirv-opt), hasta segundos: los dos de ~197000 palabras de un combate del 5-11 (01ad9d0bbb9cbfc2 y
// 22bdcda404f16a3f) costaron 2,5 y 2,7 s, el juego congelado. El juego fija los shaders al cargar lo que va a usar
// (monstruo, efectos), bastante antes de dibujar con ellos: un hilo de prioridad baja los traduce entonces, a la caché de
// SPIR-V (de ahí los saca ensure_translated en una fracción de ms), y de los compute crea también la pipeline (la toma
// warm_take). Si el ejecutor llega antes, traduce él como siempre. Solo los compute: son los caros (spirv-opt) y los
// gráficos (2,5-4 ms) no valen lo que cuestan; el juego fija ~6000 shaders de los que usa ~650, y traducirlos todos llenó
// la caché de SPIR-V (128 MB, en RAM) y, con dos hilos con spirv-opt de compute de 200000 palabras a la vez (cientos de MB
// cada uno), el lowmemorykiller cerró el juego en plena partida (5-11). Un hilo en los núcleos pequeños, lo último que se
// fijó primero, y nada si quedan menos de 1,5 GB libres en el sistema. Se empieza 50 ms después de SetShaders como pronto
// (el juego podría acabar de escribir el código justo después; si aun así cambia, la huella es otra y no estorba).
// APAGADA por defecto (<datos>/precarga_shaders, en vivo, la enciende): aun solo con los compute, en 25 minutos llenó
// spirv.bin hasta su tope (128 MB) y dobló pipelines.bin (35 → 72 MB, las pipelines que calienta); al guardarlos la SD
// se saturaba (69 % de espera de E/S) y el juego, que lee sus datos de la misma SD, iba a 1 fps en el tablón de misiones
// (5-11). Las pipelines gráficas en segundo plano (executor.cpp) son las que quitan los tirones del combate.
struct PrefetchJob {
    uint64_t code;
    const void* control;
    std::chrono::steady_clock::time_point at;
    int tries = 0;
};

// Lo que se traduce en la precarga: una copia del código (hasta el final de sus constantes y 4 KB más, sin pasar del
// memory pool) y de la sección de control, para que el juego no la cambie a medias. El 5-11 el primer arranque con la
// precarga cayó en un abort de Sirit a los 5 s: una cabecera de tess-control (MH Rise no tiene) que el juego aún estaba
// escribiendo. Ahora se copia dos veces con 20 ms entre medias y solo se traduce si sale igual, y de los gráficos solo los
// tipos de MH Rise (vertex, geometry y pixel); los compute no llevan cabecera (su tipo va en el control, +0x714 == 5).
struct Snapshot {
    std::vector<uint8_t> code, control;
};
constexpr size_t kControlBytes = 0x760;  // lo que se lee de ella (hasta +0x754)

bool take_snapshot(uint64_t code, const void* control, Snapshot& out) {
    if (!code || !control) return false;
    const size_t bound = code_bound(code);
    uint32_t begin = 0, end = 0;
    memcpy(&begin, static_cast<const uint8_t*>(control) + 0x700, 4);
    memcpy(&end, static_cast<const uint8_t*>(control) + 0x704, 4);
    if (!begin || begin > 0x100000 || end > begin + 0x10000) return false;
    const size_t n = std::min<size_t>(std::max(begin, end) + 0x1000, bound);
    if (n < begin) return false;
    const auto* c = reinterpret_cast<const uint8_t*>(code);
    out.code.assign(c, c + n);
    out.control.assign(static_cast<const uint8_t*>(control), static_cast<const uint8_t*>(control) + kControlBytes);
    return true;
}

bool compute_snapshot(const Snapshot& s) {
    uint32_t magic = 0, stage = 0;
    memcpy(&magic, s.code.data(), 4);
    memcpy(&stage, s.control.data() + 0x714, 4);
    return magic == nvnshader::kNvnComputeCodeMagic || (magic != nvnshader::kNvnCodeMagic && stage == 5);
}

long available_mb() {
    long kb = -1;
    if (FILE* f = fopen("/proc/meminfo", "r")) {
        char line[128];
        while (fgets(line, sizeof line, f))
            if (sscanf(line, "MemAvailable: %ld kB", &kb) == 1) break;
        fclose(f);
    }
    return kb < 0 ? 1 << 20 : kb / 1024;
}

// --- Shader pack (Settings → Performance → Memory and shaders; from MH Rise) ---
// <data>/mhs3_shaders.pack: the game's shaders, each with its control section, in MH Rise's pack format ("RSPK", version
// 1, the count, then per shader its print, stage, code size, the 0x880-byte control section and the code). Every shader
// the game uses goes in it the first time this runtime sees it (record_shader); tools/ge3_shader_pack.py makes one with
// all of them from the game's own package (nativeNXx64/sa/NX_64/root.arc: ~20 000 vertex and pixel shaders, no compute), and the settings import one (merged in) or export it with the caches. A warm-up thread
// translates what's in it into the SPIR-V cache in the background, so a new build (whose translator starts spirv.bin
// over) or a new phone doesn't freeze the first time each effect shows up. The prints it has done go in
// <data>/spirv_warm.done (started over with an empty cache). One thread on the slow cores, at the lowest priority, a
// minute after the start, with a pause between shaders and none while the system has less than 1.5 GB free (2 GB for the
// biggest). <data>/no_shader_warmup (live) pauses it; <data>/no_shader_record stops the recording.
constexpr uint32_t kPackControl = 0x880;
constexpr char kPackName[] = "/mhs3_shaders.pack";
// Every shader of the game, made by the app from the game files (ShaderPackBuilder.java): read after kPackName, never
// written here
constexpr char kGamePackName[] = "/mhs3_shaders_game.pack";

std::string data_dir() {
    const char* data = getenv("NIER_DATA");
    return data ? data : "/sdcard/NieR";
}

struct PackShader {
    uint64_t print, offset;  // offset: its control section in the pack
    uint32_t stage, size;
    uint32_t file = 0;  // warmup_loop: 0 mhs3_shaders.pack, 1 mhs3_shaders_game.pack
};

// The pack's shaders (empty if it isn't one this runtime reads)
bool read_pack(FILE* pack, std::vector<PackShader>& out, uint32_t* count_out) {
    char magic[4] = {};
    uint32_t version = 0, count = 0;
    if (fseeko(pack, 0, SEEK_SET) != 0 || fread(magic, 4, 1, pack) != 1 || memcmp(magic, "RSPK", 4) != 0 ||
        fread(&version, 4, 1, pack) != 1 || fread(&count, 4, 1, pack) != 1 || version != 1)
        return false;
    uint64_t at = 12;
    for (uint32_t k = 0; k < count; k++) {
        PackShader s{};
        if (fseeko(pack, static_cast<off_t>(at), SEEK_SET) != 0 || fread(&s.print, 8, 1, pack) != 1 ||
            fread(&s.stage, 4, 1, pack) != 1 || fread(&s.size, 4, 1, pack) != 1)
            break;
        s.offset = at + 16;
        at = s.offset + kPackControl + s.size;
        out.push_back(s);
    }
    if (count_out) *count_out = static_cast<uint32_t>(out.size());
    return true;
}

std::mutex g_pack_mutex;
std::mutex g_pack_file_mutex;  // the file: the writer and the warm-up's read
std::condition_variable g_pack_cv;
std::unordered_set<uint64_t> g_pack_prints;    // what's in the pack, or on its way there
std::deque<std::vector<uint8_t>> g_pack_queue;  // entries to append (pack_writer)
bool g_pack_read = false, g_pack_writer = false;

// Appends the queued entries, off the submitting thread. The pack's size and count are checked each time: if the
// settings replaced the file meanwhile (an import), its own count is the one that goes up.
void pack_writer() {
    pthread_setname_np(pthread_self(), "ShaderPack");
    nvn::pin_background_thread();
    const std::string path = data_dir() + kPackName;
    std::unique_lock lock(g_pack_mutex);
    for (;;) {
        g_pack_cv.wait(lock, [] { return !g_pack_queue.empty(); });
        std::vector<uint8_t> entry = std::move(g_pack_queue.front());
        g_pack_queue.pop_front();
        lock.unlock();  // (the submitting thread doesn't wait for the storage)
        std::lock_guard file_lock(g_pack_file_mutex);
        struct Relock {
            std::unique_lock<std::mutex>& l;
            ~Relock() { l.lock(); }
        } relock{lock};
        FILE* f = fopen(path.c_str(), "r+b");
        uint32_t count = 0;
        if (f) {
            char magic[4] = {};
            uint32_t version = 0;
            if (fread(magic, 4, 1, f) != 1 || memcmp(magic, "RSPK", 4) != 0 || fread(&version, 4, 1, f) != 1 ||
                version != 1 || fread(&count, 4, 1, f) != 1) {  // (not a pack: left alone)
                fclose(f);
                continue;
            }
        } else {
            f = fopen(path.c_str(), "w+b");
            if (!f) continue;
            const uint32_t head[2] = {1, 0};
            fwrite("RSPK", 4, 1, f);
            fwrite(head, 8, 1, f);
        }
        fseeko(f, 0, SEEK_END);
        const bool ok = fwrite(entry.data(), entry.size(), 1, f) == 1;
        if (ok) {
            count++;
            fseeko(f, 8, SEEK_SET);
            fwrite(&count, 4, 1, f);
        }
        fclose(f);
        static int logged = 0;
        uint64_t print;
        memcpy(&print, entry.data(), 8);
        if (ok && logged++ < 20)
            NVN_LOG("shader pack: shader %016llx added (%zu bytes; %u in the pack)\n", static_cast<unsigned long long>(print),
                    entry.size() - 16 - kPackControl, count);
    }
}

void record_shader(const nvn::ProgramStage& stage, size_t bound, uint64_t print) {
    if (!print || !stage.control || NVN_FLAG("no_shader_record")) return;
    std::lock_guard lock(g_pack_mutex);
    if (!g_pack_read) {
        g_pack_read = true;
        if (FILE* f = fopen((data_dir() + kPackName).c_str(), "rb")) {
            std::vector<PackShader> in;
            if (read_pack(f, in, nullptr))
                for (const PackShader& p : in) g_pack_prints.insert(p.print);
            fclose(f);
        }
    }
    if (!g_pack_prints.insert(print).second) return;
    // The code and its constants: up to the end of both (+0x700 where its constants begin, +0x704 where they end)
    const auto* control = static_cast<const uint8_t*>(stage.control);
    uint32_t begin = 0, end = 0;
    memcpy(&begin, control + 0x700, 4);
    memcpy(&end, control + 0x704, 4);
    const size_t size = std::min<size_t>(std::max(begin, end), bound);
    if (!size || size > 0x110000) return;
    std::vector<uint8_t> entry(16 + kPackControl + size, 0);
    uint32_t kind = 5;  // the stage, as the control section says it (0 vertex, 1 pixel, 4 geometry, 5 compute)
    memcpy(&kind, control + 0x714, 4);
    if (kind > 5) return;
    const uint32_t size32 = static_cast<uint32_t>(size);
    memcpy(entry.data(), &print, 8);
    memcpy(entry.data() + 8, &kind, 4);
    memcpy(entry.data() + 12, &size32, 4);
    safe_copy(entry.data() + 16, control, kPackControl);
    if (safe_copy(entry.data() + 16 + kPackControl, reinterpret_cast<const void*>(stage.code), size) != size) return;
    g_pack_queue.push_back(std::move(entry));
    if (!g_pack_writer) {
        g_pack_writer = true;
        std::thread(pack_writer).detach();  // lives as long as the process
    }
    g_pack_cv.notify_one();
}

// Settings → Shader pack → Shader preparation:
//  - Background (default): one thread on the slow cores at the lowest priority, a minute after the start, a pause between
//    shaders, only with 1.5 GB free (2 GB for the biggest).
//  - Fast (<data>/shader_warmup_fast): 5 s after the start (the title screen, before playing), 2-4 threads at low priority
//    on any core, no pauses, while there's 1 GB free; it pauses below that and goes on when there's room again. What it
//    makes are translations to spirv.bin, not pipelines: no GPU memory (each module made to check it is destroyed at once)
//    and, since spirv.bin is only an index in memory (spirv_cache.h), almost no RAM either.
//  - Off (<data>/no_shader_warmup, live): paused.
// The overlay's SHADERS line shows how far it is (PREP done/total).
void warmup_loop(std::string dir) {
    pthread_setname_np(pthread_self(), "ShaderWarmup");
    const bool fast = NVN_FLAG("shader_warmup_fast");
    setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 19);
    nvn::pin_background_thread();
    t_prefetch = true;  // (failures are not counted or dumped, and nothing is recorded)
    std::this_thread::sleep_for(std::chrono::seconds(fast ? 5 : 60));  // after the start, which loads plenty of its own
    // The player's pack (what the game has used, first), then the game's whole one; each shader once
    const std::string paths[2] = {dir + kPackName, dir + kGamePackName};
    std::vector<PackShader> all;
    {
        std::unordered_set<uint64_t> seen;
        for (uint32_t file = 0; file < 2; file++) {
            std::vector<PackShader> part;
            std::unique_lock lock(g_pack_file_mutex, std::defer_lock);  // (the writer appends to the first one)
            if (file == 0) lock.lock();
            FILE* pack = fopen(paths[file].c_str(), "rb");
            if (!pack) continue;
            const bool ok = read_pack(pack, part, nullptr);
            fclose(pack);
            if (!ok) {
                NVN_LOG("shader warm-up: %s isn't a pack this runtime reads\n", paths[file].c_str());
                continue;
            }
            for (PackShader& p : part)
                if (seen.insert(p.print).second) {
                    p.file = file;
                    all.push_back(p);
                }
        }
        if (all.empty()) return;
    }
    // What earlier sessions did. An empty cache (first time, or another translator emptied it) starts the list over.
    const std::string done_path = dir + "/spirv_warm.done";
    std::unordered_set<uint64_t> done;
    nvn::spirv_cache::global().wait_loaded(std::chrono::seconds(30));
    if (nvn::spirv_cache::global().stats().loaded == 0) {
        unlink(done_path.c_str());
    } else if (FILE* f = fopen(done_path.c_str(), "rb")) {
        uint64_t p;
        while (fread(&p, 8, 1, f) == 1) done.insert(p);
        fclose(f);
    }
    // The computes first (the costly ones, spirv-opt), the biggest first; then the graphics stages in the pack's order (as
    // the game first used them, in a pack the runtime made: a pack built from the game files is appended to it, so the
    // shaders this player has seen come before the rest). MH Stories 2's own package has no computes.
    std::vector<PackShader> todo;
    for (const PackShader& s : all)
        if (!done.count(s.print)) todo.push_back(s);
    if (todo.empty()) return;
    std::stable_sort(todo.begin(), todo.end(), [](const PackShader& a, const PackShader& b) {
        if ((a.stage == 5) != (b.stage == 5)) return a.stage == 5;
        return a.stage == 5 && a.size > b.size;
    });
    const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
    const unsigned threads = fast ? std::clamp(cores / 2, 2u, 4u) : 1u;
    NVN_LOG("shader warm-up (%s, %u thread%s): %zu shaders to build from the shader packs (%zu done before)\n",
            fast ? "fast" : "background", threads, threads == 1 ? "" : "s", todo.size(), done.size());
    FILE* done_file = fopen(done_path.c_str(), "ab");
    const auto start = std::chrono::steady_clock::now();
    std::atomic<size_t> next{0}, finished{0}, failed{0};
    std::atomic<bool> stop{false};
    std::mutex done_mutex;
    const uint64_t cap = nvn::spirv_cache::kMaxFileBytes - (32ull << 20);  // room for what the game translates itself
    nvn::hud::warmup_progress(0, static_cast<int>(todo.size()));
    auto work = [&](unsigned index) {
        if (index) {
            pthread_setname_np(pthread_self(), "ShaderWarmup");
            t_prefetch = true;
        }
        // Fast: low priority but not the lowest, and any core; background: the lowest, on the slow cores (set above)
        if (fast) setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 10);
        else if (index) nvn::pin_background_thread();
        FILE* packs[2] = {fopen(paths[0].c_str(), "rb"), fopen(paths[1].c_str(), "rb")};
        std::vector<uint8_t> control(kPackControl), code;
        for (;;) {
            const size_t k = next.fetch_add(1);
            if (k >= todo.size() || stop.load()) break;
            const PackShader& s = todo[k];
            const long need = fast ? 1024 : (s.size > 128 * 1024 ? 2048 : 1536);
            while (NVN_FLAG("no_shader_warmup") || available_mb() < need)
                std::this_thread::sleep_for(std::chrono::seconds(fast ? 2 : 5));
            if (nvn::spirv_cache::global().stats().file_bytes > cap) {
                if (!stop.exchange(true))
                    NVN_LOG("shader warm-up: spirv.bin is at %llu MB, stopped (%zu of %zu built)\n",
                            static_cast<unsigned long long>(cap >> 20), finished.load(), todo.size());
                break;
            }
            code.assign(s.size + 0x1000, 0);  // (and the 4 KB past the end a snapshot of the game's memory has)
            FILE* pack = packs[s.file];
            if (!pack || fseeko(pack, static_cast<off_t>(s.offset), SEEK_SET) != 0 ||
                fread(control.data(), kPackControl, 1, pack) != 1 || (s.size && fread(code.data(), s.size, 1, pack) != 1))
            {  // (a file changed under it: that shader is left for another time)
                failed++;
                nvn::hud::warmup_progress(static_cast<int>(finished.fetch_add(1) + 1), static_cast<int>(todo.size()));
                continue;
            }
            nvn::ProgramStage stage;
            stage.code = reinterpret_cast<uint64_t>(code.data());
            stage.control = control.data();
            set_stage_constants(stage);
            const bool ok = translate_stage(stage, ~0ull, 0, code.size()) && stage.print == s.print;
            if (const nvn::VkContext* c = nvn::vk()) {
                if (stage.module) vkDestroyShaderModule(c->device, stage.module, nullptr);
                if (stage.stripped_module) vkDestroyShaderModule(c->device, stage.stripped_module, nullptr);
            }
            if (!ok) failed++;
            const size_t n = finished.fetch_add(1) + 1;
            {
                std::lock_guard lock(done_mutex);
                if (done_file) {
                    fwrite(&s.print, 8, 1, done_file);
                    fflush(done_file);
                }
            }
            nvn::hud::warmup_progress(static_cast<int>(n), static_cast<int>(todo.size()));
            if (n % 200 == 0 || n == todo.size())
                NVN_LOG("shader warm-up: %zu/%zu (%zu failed), %.0f s, spirv.bin %llu MB\n", n, todo.size(), failed.load(),
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(),
                        static_cast<unsigned long long>(nvn::spirv_cache::global().stats().file_bytes >> 20));
            if (!fast) std::this_thread::sleep_for(std::chrono::milliseconds(s.stage == 5 ? 50 : 10));
        }
        for (FILE* f : packs)
            if (f) fclose(f);
    };
    std::vector<std::thread> helpers;
    for (unsigned i = 1; i < threads; i++) helpers.emplace_back(work, i);
    work(0);
    for (std::thread& t : helpers) t.join();
    if (done_file) fclose(done_file);
    nvn::hud::warmup_progress(-1, 0);  // done: the overlay goes back to the pipelines being built
}

// Builds before 0.10 read Switch 2 code after the game had written the next shader over it (keep_nvn2_code): what they
// recorded is another shader's code under a print. Thrown away once: the shader pack (the warm-up would translate it
// and the driver build it), its done list and the switch2_shaders dumps. <data>/switch2_code.v3 marks it done (v3:
// again for 0.14, which gave some compute stages the next shader's code; see keep_nvn2_code).
void drop_stale_switch2_records(const std::string& dir) {
    const std::string mark = dir + "/switch2_code.v3";
    if (access(mark.c_str(), F_OK) == 0) return;
    unlink((dir + kPackName).c_str());
    unlink((dir + "/spirv_warm.done").c_str());
    for (const char* folder : {"/switch2_shaders", "/nvn2_shaders"}) {
        if (DIR* d = opendir((dir + folder).c_str())) {
            while (dirent* e = readdir(d))
                if (e->d_name[0] != '.') unlink((dir + folder + "/" + e->d_name).c_str());
            closedir(d);
        }
    }
    if (FILE* f = fopen(mark.c_str(), "w")) fclose(f);
    NVN_LOG("Switch 2: shader pack and shader dumps of earlier builds deleted (their code was another shader's)\n");
}

void start_warmup() {
    const std::string dir = data_dir();
    drop_stale_switch2_records(dir);
    if (NVN_FLAG("sin_cache_spirv")) return;
    if (access((dir + kPackName).c_str(), R_OK) != 0 && access((dir + kGamePackName).c_str(), R_OK) != 0) return;
    std::thread(warmup_loop, dir).detach();  // lives as long as the process
}

bool known_stage(const Snapshot& s) {
    uint32_t magic = 0, stage = 0;
    memcpy(&magic, s.code.data(), 4);
    memcpy(&stage, s.control.data() + 0x714, 4);
    if (magic == nvnshader::kNvnComputeCodeMagic) return true;
    if (magic != nvnshader::kNvnCodeMagic) return stage == 5;  // compute de MH Rise, sin cabecera
    if (s.code.size() < nvnshader::kNvnHeaderSize + 4) return false;
    uint32_t common0 = 0;
    memcpy(&common0, s.code.data() + nvnshader::kNvnHeaderSize, 4);
    const uint32_t type = common0 >> 10 & 0xF;  // SPH: 0 VertexA, 1 vertex, 2/3 teselación, 4 geometry, 5 pixel
    return type == 1 || type == 4 || type == 5 || (type == 0 && vertex_b_offset(s.control.data()));
}
std::mutex g_prefetch_mutex;
std::condition_variable g_prefetch_cv;
std::deque<PrefetchJob> g_prefetch_queue;
std::unordered_set<uint64_t> g_prefetch_seen;  // código y sección de control ya encolados (2200 etapas, ~500 códigos)

void prefetch_loop() {
    pthread_setname_np(pthread_self(), "PrecargaShaders");
    setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 10);  // por debajo de los hilos del juego
    nvn::pin_background_thread();  // núcleos pequeños (el que lo crea puede ser un hilo crítico)
    t_prefetch = true;
    for (;;) {
        PrefetchJob job;
        {
            std::unique_lock lock(g_prefetch_mutex);
            g_prefetch_cv.wait(lock, [] { return !g_prefetch_queue.empty(); });
            job = g_prefetch_queue.back();
            g_prefetch_queue.pop_back();
        }
        std::this_thread::sleep_until(job.at + std::chrono::milliseconds(50));
        if (!NVN_FLAG("precarga_shaders")) continue;
        Snapshot first, second;
        if (!take_snapshot(job.code, job.control, first) || !known_stage(first) || !compute_snapshot(first)) continue;
        if (available_mb() < 1536) {  // el sistema va justo: más tarde
            std::this_thread::sleep_for(std::chrono::seconds(2));
            job.at = std::chrono::steady_clock::now();
            std::lock_guard lock(g_prefetch_mutex);
            g_prefetch_queue.push_front(job);
            continue;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (!take_snapshot(job.code, job.control, second) || first.code != second.code || first.control != second.control) {
            if (++job.tries < 4) {  // aún cambia: más tarde (al fondo de la cola, que se atiende por el final)
                job.at = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
                std::lock_guard lock(g_prefetch_mutex);
                g_prefetch_queue.push_front(job);
            }
            continue;
        }
        nvn::ProgramStage stage;
        stage.code = reinterpret_cast<uint64_t>(second.code.data());
        stage.control = second.control.data();
        set_stage_constants(stage);
        if (translate_stage(stage, ~0ull, 0, second.code.size()) && stage.shader.stage == nvnshader::Stage::Compute)
            nvn::prefetch_compute_pipeline(stage);
        const VkDevice device = nvn::vk()->device;
        if (stage.module) vkDestroyShaderModule(device, stage.module, nullptr);
        if (stage.stripped_module) vkDestroyShaderModule(device, stage.stripped_module, nullptr);
    }
}

void prefetch(uint64_t code, const void* control) {
    if (!code || !NVN_FLAG("precarga_shaders")) return;
    static std::once_flag started;
    std::call_once(started, [] {
        std::thread(prefetch_loop).detach();  // vive lo que el proceso
    });
    const uint64_t id = code ^ (reinterpret_cast<uint64_t>(control) * 0x9E3779B97F4A7C15ull);
    {
        std::lock_guard lock(g_prefetch_mutex);
        if (g_prefetch_seen.size() > 100000) g_prefetch_seen.clear();
        if (!g_prefetch_seen.insert(id).second) return;
        g_prefetch_queue.push_back({code, control, std::chrono::steady_clock::now()});
    }
    g_prefetch_cv.notify_one();
}

// --- La sección de control se copia al fijar los shaders ---
// NVN consume la sección de control dentro de nvnProgramSetShaders, y el juego puede soltar la suya nada más volver.
// Unity lo hace. Su creador de programas (main+0x94ede8: reserva el objeto de 0x270 bytes y llama a su constructor,
// main+0x98b484) recibe el blob de la variante de su llamador (x3: un dynamic_array<UInt8>, datos en +0 y tamaño en
// +0x10). La sección de control de cada etapa está en blob + 0x60 + offset[i] (main+0x98b6fc: add x24, x24, x20). Si
// esa dirección no es múltiplo de 8 (main+0x98b700: tst x24, #0x7) hace una copia alineada que guarda en el programa
// (main+0x98b55c..0x98b5a0, en this+0x48+8·etapa; la libera su destructor, main+0x98be78); si lo es, le pasa a NVN el
// puntero AL BLOB tal cual (main+0x98b70c: str x24, [sp, #0x30]; main+0x98b69c lo mete en el NVNshaderData;
// main+0x98b784: nvnProgramSetShaders). Nunca la copia para que dure: el blob es memoria del llamador, y al primer
// BindProgram (snapshot_program) puede ser ya otra cosa; antes de esa copia lo era casi siempre.
// Evidencia en la consola:
// - Los volcados de las 11:58 (work/pares): el código, idéntico al del romfs; de 9, ninguna sección de control es la
//   suya (8 ni empiezan por 0x98761234).
// - Ya con la copia al enlazar siguen saliendo huellas que no son de ningún shader y sí el FNV-1a de un PREFIJO de uno
//   (tools/shader_audit.py las tiene todas): af63f54c86021707 es el del byte 0x78 solo (control+0x700 leído como 1),
//   08f12207b58d9ea3 el de "78 56" (como 2), 0000000000000000 (como 0 o como más de 1 MB). expl_puerta.log (20:37),
//   draw 37055: pixel 8b287aa5176ca7a7 = los primeros 0x400 bytes de e9c94fc350a8c718 (FO/Tape, cuyas constantes van
//   de 0x800 a 0x900): se dibujó con el c1 sacado de en medio de sus instrucciones.
// - "shader 0 no se pudo traducir: Invalid insn 0x0" (exp_sin_solapar, exp_sincrono, expl_puerta): el código se copia
//   hasta control+0x700 + 4 KB, y con un +0x700 de 1 se queda corto.
// Con la longitud mal la etapa pierde sus constantes (c1: las leen 1728 de los 2223 códigos del juego) o usa otras, y
// va a la caché de SPIR-V con otra clave.
// Se copian por contenido los kControlBytes que se leen (todo está en +0x700..+0x754): sin lo de detrás (un hash de
// cada shader en +0x7d0) los 2223 códigos del juego dan 1355 secciones distintas, 2,5 MB si se llegaran a usar todas.
// <datos>/sin_copia_control: como antes (el puntero del juego).
// Switch 2 (NVN2, version 0xc9): the section is 0xd8 bytes with its fields elsewhere. The copy keeps it whole at +0 (where
// translate_stage finds it for the translator, nvnshader::Options::nvn2_control) and also carries its fields where an
// NVN section has them, so everything else reads it as it reads a Switch 1 shader's: +0x700 / +0x704 the c1 constant
// segment (NVN2 +0x40 / +0x44: offsets in the code area, where the instructions end and the code area ends), +0x714 the
// stage (+0x56: 0 vertex, 1 pixel, 5 compute), and for compute the thread group at +0x748 (+0x58) and shared memory at
// +0x754 (+0x64). The rest stays zero: nothing of the game's memory after the section goes into the copy.
bool nvn2_to_nvn_layout(const void* control, std::array<uint8_t, kControlBytes>& copy) {
    copy.fill(0);
    if (safe_copy(copy.data(), control, nvnshader::kNvn2ControlSize) != nvnshader::kNvn2ControlSize ||
        !nvnshader::is_nvn2_control(copy.data()))
        return false;
    uint8_t* c = copy.data();
    memcpy(c + 0x700, c + 0x40, 4);
    memcpy(c + 0x704, c + 0x44, 4);
    const uint32_t stage = c[0x56];
    memcpy(c + 0x714, &stage, 4);
    if (stage == 5) {
        memcpy(c + 0x748, c + 0x58, 12);
        memcpy(c + 0x754, c + 0x64, 4);
    }
    return true;
}

// NVN2 consumes a stage's code in nvnProgramSetShaders, as NVN does its control section: Persona 3 Reload (Unreal's
// NVN2 RHI) writes every shader to the same staging memory (one address, pool +0x19b00), sets it and writes the next
// one over it. Logged at both moments (0.9): at SetShaders each stage held its own code; by its first use all of them
// held the last shader written. The code area (control +0x44 bytes) is copied there, once per content, and the stage
// points at the copy, which stays for the whole run (variants read it too). snapshot_program leaves NVN2 stages alone.
// <data>/sin_copia_codigo_nvn2: the game's memory, as NVN's code.
//
// Not always (0.13 dumps, 17 of 303): the staging held another shader at SetShaders (a pixel shader's code under a vertex
// control, zeros). nvn2_code_fits checks what is there against the control (nvn2_code_matches: the program header's
// kind for the stage, compute without one, and the end of the program where the control says); a stage that does not
// fit is left pending and copied when the game flushes that memory (nvn2_code_flushed) or after the next program is
// set, if by then its code is there: code that fits and that no other stage was given already (the next shader's,
// written over the same memory, is someone else's). Logged either way. 0.14 took a compute shader whose first
// instruction looks like a program header's type and version (00067882) for another stage's code and copied the next
// shader in its place.
static bool nvn2_code_fits(const uint8_t* code, size_t size, const void* control) {
    return nvnshader::nvn2_code_matches(code, size, static_cast<const uint8_t*>(control));
}

namespace {
struct PendingNvn2Code {
    void* program;
    uint64_t generation;
    size_t index;
    uint64_t address;
    uint32_t length;
    std::chrono::steady_clock::time_point since;
};
std::mutex g_nvn2_pending_mutex;
std::vector<PendingNvn2Code> g_nvn2_pending;

// The kept copies of Switch 2 code, one per content. With insert false, only whether that content is kept already.
const std::vector<uint8_t>* nvn2_kept_bytes(std::vector<uint8_t>&& code, bool insert) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (uint8_t b : code) h = (h ^ b) * 0x100000001b3ULL;
    static std::mutex m;
    static std::unordered_multimap<uint64_t, std::unique_ptr<std::vector<uint8_t>>> kept;
    std::lock_guard lock(m);
    const auto [first, last] = kept.equal_range(h);
    for (auto it = first; it != last; ++it)
        if (*it->second == code) return it->second.get();
    if (!insert) return nullptr;
    return kept.emplace(h, std::make_unique<std::vector<uint8_t>>(std::move(code)))->second.get();
}
const std::vector<uint8_t>* keep_nvn2_bytes(std::vector<uint8_t>&& code) { return nvn2_kept_bytes(std::move(code), true); }

uint32_t nvn2_code_length(const nvn::ProgramStage& stage) {
    uint32_t length = 0;
    memcpy(&length, static_cast<const uint8_t*>(stage.control) + 0x44, 4);
    return length && length <= 0x200000 ? length : 0;
}

// Pending stages whose memory may hold their code now: copied if it fits. With the mutex held.
void retry_pending_nvn2_code(uint64_t address, uint64_t size, const char* when) {
    for (auto it = g_nvn2_pending.begin(); it != g_nvn2_pending.end();) {
        if (size && (it->address + it->length <= address || it->address >= address + size)) {
            ++it;
            continue;
        }
        nvn::Program* p = g_programs.get(it->program);
        if (!p || p->generation != it->generation || it->index >= p->stages.size() || p->stages[it->index].tried) {
            it = g_nvn2_pending.erase(it);  // set again, finalized or already translated from the game's memory
            continue;
        }
        nvn::ProgramStage& stage = p->stages[it->index];
        std::vector<uint8_t> code(it->length);
        if (safe_copy(code.data(), reinterpret_cast<const void*>(it->address), it->length) != it->length ||
            !nvn2_code_fits(code.data(), code.size(), stage.control) ||
            nvn2_kept_bytes(std::vector<uint8_t>(code), false)) {  // fits, but another stage's (or not there yet)
            ++it;
            continue;
        }
        const std::vector<uint8_t>* copy = keep_nvn2_bytes(std::move(code));
        stage.code = reinterpret_cast<uint64_t>(copy->data());
        stage.code_size = copy->size();
        static std::atomic<int> logged{0};
        if (nvn::first_times(logged, 16))
            NVN_LOG("NVN2: the code of stage %zu of program %p is in %#llx now (%s): copied\n", it->index, it->program,
                    static_cast<unsigned long long>(it->address), when);
        it = g_nvn2_pending.erase(it);
    }
}
}  // namespace

// A stage's code not where nvnProgramSetShaders says (0.18 logs: some vertex shaders' never turns up there, not even
// later): the memory around it (64 KB before, 256 KB after) is searched for the code its control describes, at 0x100
// steps; code another stage was given doesn't count. Logged with its offset either way, so the next logs say where it is.
const std::vector<uint8_t>* find_nvn2_code_nearby(uint64_t address, uint32_t length, const void* control, int64_t* found_at) {
    constexpr uint64_t kBefore = 0x10000, kAfter = 0x40000;
    if (!length || address < kBefore) return nullptr;
    std::vector<uint8_t> window(kBefore + kAfter + length);
    // in pieces: a page that can't be read ends that side's search
    size_t got_before = kBefore;  // where the readable part before the address starts in window
    for (uint64_t at = kBefore; at > 0; at -= 0x1000) {
        if (safe_copy(window.data() + at - 0x1000, reinterpret_cast<const void*>(address - kBefore + at - 0x1000), 0x1000) !=
            0x1000)
            break;
        got_before = at - 0x1000;
    }
    const size_t after = safe_copy(window.data() + kBefore, reinterpret_cast<const void*>(address), kAfter + length);
    const uint8_t* ctl = static_cast<const uint8_t*>(control);
    for (int64_t off = -static_cast<int64_t>(kBefore); off < static_cast<int64_t>(kAfter); off += 0x100) {
        if (!off) continue;
        const size_t base = static_cast<size_t>(static_cast<int64_t>(kBefore) + off);
        if (base < got_before || base + length > kBefore + after) {
            if (off > 0) break;
            continue;
        }
        if (!nvnshader::nvn2_code_matches(window.data() + base, length, ctl)) continue;
        std::vector<uint8_t> code(window.begin() + base, window.begin() + base + length);
        if (nvn2_kept_bytes(std::vector<uint8_t>(code), false)) continue;  // another stage's
        *found_at = off;
        return keep_nvn2_bytes(std::move(code));
    }
    return nullptr;
}

// Returns false when the stage is left pending (its memory held something else).
bool keep_nvn2_code(nvn::ProgramStage& stage, int count, const ShaderData* stages, int k, uint64_t caller) {
    if (!stage.code || stage.code_size || !nvnshader::is_nvn2_control(stage.control) ||
        NVN_FLAG("sin_copia_codigo_nvn2"))
        return true;
    const uint32_t length = nvn2_code_length(stage);
    if (!length) return true;
    std::vector<uint8_t> code(length);
    if (safe_copy(code.data(), reinterpret_cast<const void*>(stage.code), length) != length) return true;
    if (!nvn2_code_fits(code.data(), code.size(), stage.control)) {
        // The code the control describes often turns up there moments later. A pixel shader's does while this call
        // waits (0.2-0.6 ms in the 0.16 logs); a vertex shader's never does: the game writes it after the call returns,
        // on this same thread (main+0x4022c5c), so it is left to nvn2_code_poller and the next calls. Wait up to 3 ms;
        // code another stage was given doesn't count.
        // <data>/sin_espera_codigo_nvn2: no wait.
        const auto start = std::chrono::steady_clock::now();
        bool arrived = false;
        if (!NVN_FLAG("sin_espera_codigo_nvn2")) {
            while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(3)) {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
                if (safe_copy(code.data(), reinterpret_cast<const void*>(stage.code), length) != length) break;
                if (nvn2_code_fits(code.data(), code.size(), stage.control) &&
                    !nvn2_kept_bytes(std::vector<uint8_t>(code), false)) {
                    arrived = true;
                    break;
                }
            }
        }
        const double waited = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        static std::atomic<int> waits_logged{0};
        if (nvn::first_times(waits_logged, 32)) {
            // The game's call site, as main+offset (libnnsdk has no loader symbols: nnsdk::host's main, as mem.cpp does).
            const auto& h = nnsdk::host();
            const auto base = reinterpret_cast<uint64_t>(h.main_base);
            const bool in_main = caller >= base && caller < base + h.main_size;
            NVN_LOG("NVN2: código de la etapa %d (control de etapa %u, %u bytes, hilo %ld, llamada desde %s0x%llx) %s tras "
                    "%.2f ms\n",
                    k, static_cast<const uint8_t*>(stage.control)[0x56], length, static_cast<long>(gettid()),
                    in_main ? "main+" : "", static_cast<unsigned long long>(in_main ? caller - base : caller),
                    arrived ? "llegó" : "no llegó", waited);
        }
        if (arrived) {
            const std::vector<uint8_t>* copy = keep_nvn2_bytes(std::move(code));
            stage.code = reinterpret_cast<uint64_t>(copy->data());
            stage.code_size = copy->size();
            return true;
        }
        int64_t found_at = 0;
        if (const std::vector<uint8_t>* near = find_nvn2_code_nearby(stage.code, length, stage.control, &found_at)) {
            static std::atomic<int> near_logged{0};
            if (nvn::first_times(near_logged, 32))
                NVN_LOG("NVN2: código de la etapa %d (control de etapa %u, %u bytes) encontrado a %+lld bytes de %#llx\n", k,
                        static_cast<const uint8_t*>(stage.control)[0x56], length, static_cast<long long>(found_at),
                        static_cast<unsigned long long>(stage.code));
            stage.code = reinterpret_cast<uint64_t>(near->data());
            stage.code_size = near->size();
            return true;
        } else {
            static std::atomic<int> none_logged{0};
            if (nvn::first_times(none_logged, 32))
                NVN_LOG("NVN2: código de la etapa %d (%u bytes) tampoco está a -64 KB/+256 KB de %#llx\n", k, length,
                        static_cast<unsigned long long>(stage.code));
        }
        static std::atomic<int> logged{0};
        if (nvn::first_times(logged, 24)) {
            std::string others;
            char b[96];
            for (int j = 0; j < count; j++) {
                uint32_t word = 0;
                safe_copy(&word, reinterpret_cast<const void*>(stages[j].code), 4);
                snprintf(b, sizeof b, " [%d] %#llx empieza por %08x", j, static_cast<unsigned long long>(stages[j].code),
                         word);
                others += b;
            }
            uint32_t sph = 0;
            memcpy(&sph, code.data(), 4);
            NVN_LOG("NVN2: nvnProgramSetShaders, etapa %d (control de etapa %u, %u bytes, hilo %ld): el código en %#llx "
                    "no es el suyo (empieza por %08x); queda pendiente. Etapas:%s\n",
                    k, static_cast<const uint8_t*>(stage.control)[0x56], length, static_cast<long>(gettid()),
                    static_cast<unsigned long long>(stage.code), sph, others.c_str());
        }
        return false;
    }
    const std::vector<uint8_t>* copy = keep_nvn2_bytes(std::move(code));
    stage.code = reinterpret_cast<uint64_t>(copy->data());
    stage.code_size = copy->size();
    return true;
}

// The game writes a vertex shader's code just after nvnProgramSetShaders returns, and the next shader goes over it soon
// after: a thread re-reads the pending stages every 0.25 ms while there are any, so the copy is taken in between. A
// stage still pending after 250 ms is left to the next calls and to its first use (ensure_translated).
std::condition_variable g_nvn2_poll_cv;
void nvn2_code_poller() {
    std::unique_lock lock(g_nvn2_pending_mutex);
    for (;;) {
        g_nvn2_poll_cv.wait(lock, [] { return !g_nvn2_pending.empty(); });
        retry_pending_nvn2_code(0, 0, "al sondear");
        const auto now = std::chrono::steady_clock::now();
        bool young = false;
        for (const PendingNvn2Code& p : g_nvn2_pending) young |= now - p.since < std::chrono::milliseconds(250);
        lock.unlock();
        std::this_thread::sleep_for(std::chrono::microseconds(250));
        lock.lock();
        if (!young) g_nvn2_poll_cv.wait_for(lock, std::chrono::milliseconds(20));  // only old ones: now and then
    }
}

void nvn2_code_flushed_here(uint64_t address, uint64_t size) {
    std::lock_guard lock(g_nvn2_pending_mutex);
    if (!g_nvn2_pending.empty()) retry_pending_nvn2_code(address, size, "al vaciar la caché");
}

const void* keep_control(const void* control) {
    if (!control || NVN_FLAG("sin_copia_control")) return control;
    using Copy = std::array<uint8_t, kControlBytes>;
    Copy copy;
    uint32_t magic = 0;
    uint8_t head[8] = {};
    const bool nvn2 = safe_copy(head, control, sizeof head) == sizeof head && nvnshader::is_nvn2_control(head);
    if (nvn2) {
        if (nvn2_to_nvn_layout(control, copy)) magic = 0x98761234u;
    } else if (safe_copy(copy.data(), control, copy.size()) == copy.size()) {
        memcpy(&magic, copy.data(), 4);
    }
    if (magic != 0x98761234u) {  // no es una sección de control (o no se puede leer entera): como antes
        static std::atomic<int> logged{0};
        if (nvn::first_times(logged, 8))
            NVN_LOG("nvnProgramSetShaders: en %p no hay una sección de control (empieza por 0x%08x); se deja el puntero\n",
                    control, magic);
        return control;
    }
    uint64_t h = 0xcbf29ce484222325ULL;
    for (uint8_t b : copy) h = (h ^ b) * 0x100000001b3ULL;
    static std::mutex m;
    static std::unordered_multimap<uint64_t, std::unique_ptr<Copy>> kept;  // nunca se liberan: las variantes apuntan a ellas
    std::lock_guard lock(m);
    const auto [first, last] = kept.equal_range(h);
    for (auto it = first; it != last; ++it)
        if (*it->second == copy) return it->second->data();
    return kept.emplace(h, std::make_unique<Copy>(copy))->second->data();
}

// Al primer BindProgram de una etapa: ¿sigue en su sitio la sección de control que dio el juego? Cuenta las que ya no
// (las que antes se leían mal) y lo dice en el log, con la huella buena para ponerle nombre (tools/shader_audit.py).
void note_stale_control(const nvn::ProgramStage& s) {
    if (!s.game_control || s.game_control == s.control) return;
    if (nvnshader::is_nvn2_control(s.control)) return;  // the copy is laid out otherwise (nvn2_to_nvn_layout)
    static std::atomic<int> checked{0}, stale{0};
    uint8_t now[kControlBytes] = {};
    const bool readable = safe_copy(now, s.game_control, sizeof now) == sizeof now;
    const int n = ++checked;
    if (readable && !memcmp(now, s.control, sizeof now)) return;
    const int bad = ++stale;
    if (bad > 8 && (bad & (bad - 1))) return;  // las 8 primeras y luego 16, 32, 64…
    uint32_t begin_now = 0, begin = 0;
    memcpy(&begin_now, now + 0x700, 4);
    memcpy(&begin, static_cast<const uint8_t*>(s.control) + 0x700, 4);
    nvn::ProgramStage probe;
    probe.code = s.code;
    probe.control = s.control;
    NVN_LOG("sección de control ya reutilizada por el juego al enlazar el programa: shader %016llx, en su sitio hay ahora "
            "+0x700 = 0x%x (%s; el suyo es 0x%x). Van %d de %d etapas enlazadas; se usa la copia de nvnProgramSetShaders\n",
            static_cast<unsigned long long>(code_print(probe, code_bound(s.code))), begin_now,
            readable ? "legible" : "ya ni se puede leer", begin, bad, n);
}

}  // namespace

// Al grabar un BindProgram (en el hilo del juego, con el código ya escrito y antes de que el juego pueda reutilizar su
// memoria), una copia del código, sus constantes y la sección de control de cada etapa aún sin copiar ni traducir. Las
// copias no se liberan: las variantes (estáticas) apuntan a ellas y son pocas decenas de MB en toda una partida.
void nvn::snapshot_program(Program& program) {
    static std::mutex m;
    static std::deque<Snapshot> kept;
    std::lock_guard lock(m);
    for (ProgramStage& s : program.stages) {
        if (s.code_size || s.tried || !s.code || !s.control) continue;
        if (nvnshader::is_nvn2_control(s.control)) continue;  // copied at nvnProgramSetShaders (keep_nvn2_code)
        note_stale_control(s);
        Snapshot snap;
        if (!take_snapshot(s.code, s.control, snap)) continue;
        kept.push_back(std::move(snap));
        Snapshot& k = kept.back();
        s.code = reinterpret_cast<uint64_t>(k.code.data());
        s.control = k.control.data();
        s.code_size = k.code.size();
    }
}

// Compute aplazables: las simulaciones de Niagara (Unreal Engine 5), que corren en cada frame. La primera vez que sale un
// efecto el juego crea su shader justo antes de usarlo, y traducirlo (spirv-opt, ~90 ms) y que el driver compile su
// pipeline (30-85 ms) se hacía en NvnSubmit con el frame parado: en el primer combate de Final Fantasy Resonance, con las
// cachés en frío, 4-21 pipelines y 8-42 traducciones por cada 10 s, frames de 400-670 ms cada vez que atacaba un enemigo.
// La precarga de SetShaders no llega a tiempo. Ahora, si el compute está en <datos>/computes_aplazables (huellas, una por
// línea: las saca tools/aplazables.py de la auditoría de shaders) y no está en la caché de SPIR-V, NvnSubmit no lo
// traduce: lo hace uno de dos hilos con una copia del código, deja la pipeline en la caché del driver, y mientras tanto
// la etapa no se enlaza (sus dispatch no se hacen: el efecto empieza unos frames tarde la primera vez). Solo esas: un
// compute que corre una sola vez no se puede saltar. Sin el fichero, o con <datos>/sin_aplazar (en vivo), como antes.
namespace {
struct DeferredJob {
    uint64_t id = 0;
    Snapshot code;
};
std::mutex g_deferred_mutex;
std::condition_variable g_deferred_cv;
std::deque<DeferredJob> g_deferred_queue;
std::unordered_set<uint64_t> g_deferred_pending;  // encoladas o traduciéndose (por huella del código)
// Las que el hilo ya acabó, bien o mal: no se vuelven a aplazar. Si su traducción no quedó en la caché (falló, o la caché
// está llena), la siguiente vez se hace en NvnSubmit como siempre; sin esto se encolarían una y otra vez y la etapa no se
// enlazaría nunca.
std::unordered_set<uint64_t> g_deferred_finished;
std::atomic<uint64_t> g_deferred_done{0}, g_deferred_ns{0}, g_deferred_graphics{0};

const std::unordered_set<uint64_t>& deferrable_prints() {
    static const std::unordered_set<uint64_t> prints = [] {
        std::unordered_set<uint64_t> out;
        const char* data = getenv("NIER_DATA");
        if (FILE* f = fopen((std::string(data ? data : ".") + "/computes_aplazables").c_str(), "r")) {
            char line[64];
            while (fgets(line, sizeof line, f))
                if (const uint64_t v = strtoull(line, nullptr, 16)) out.insert(v);
            fclose(f);
        }
        NVN_LOG("compute aplazables: %zu huellas%s\n", out.size(), out.empty() ? " (sin <datos>/computes_aplazables: nada se aplaza)" : "");
        return out;
    }();
    return prints;
}

void deferred_loop(int index) {
    pthread_setname_np(pthread_self(), index ? "ShadersFondo1" : "ShadersFondo0");
    setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 5);  // por debajo de los hilos del juego, sin fijar núcleos
    t_prefetch = true;
    for (;;) {
        DeferredJob job;
        {
            std::unique_lock lock(g_deferred_mutex);
            g_deferred_cv.wait(lock, [] { return !g_deferred_queue.empty(); });
            job = std::move(g_deferred_queue.front());
            g_deferred_queue.pop_front();
        }
        const auto t0 = std::chrono::steady_clock::now();
        {
            nvn::ProgramStage stage;
            stage.code = reinterpret_cast<uint64_t>(job.code.code.data());
            stage.control = job.code.control.data();
            set_stage_constants(stage);
            if (translate_stage(stage, ~0ull, 0, job.code.code.size())) {
                // La pipeline de un compute, a la caché del driver; las gráficas las crea luego su propio hilo (executor.cpp).
                if (stage.shader.stage == nvnshader::Stage::Compute) nvn::prefetch_compute_pipeline(stage);
                else g_deferred_graphics.fetch_add(1, std::memory_order_relaxed);
            }
            const VkDevice device = nvn::vk()->device;
            if (stage.module) vkDestroyShaderModule(device, stage.module, nullptr);
            if (stage.stripped_module) vkDestroyShaderModule(device, stage.stripped_module, nullptr);
        }
        g_deferred_ns.fetch_add(
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()),
            std::memory_order_relaxed);
        const uint64_t done = g_deferred_done.fetch_add(1, std::memory_order_relaxed) + 1;
        size_t left = 0;
        {
            std::lock_guard lock(g_deferred_mutex);
            g_deferred_pending.erase(job.id);
            if (g_deferred_finished.size() > 200000) g_deferred_finished.clear();
            g_deferred_finished.insert(job.id);
            left = g_deferred_pending.size();
        }
        if (done <= 10 || done % 100 == 0 || (!left && done % 10 == 0))
            NVN_LOG("shaders aplazados: %llu traducidos en segundo plano (%llu gráficos; %.0f ms de media), quedan %zu\n",
                    static_cast<unsigned long long>(done),
                    static_cast<unsigned long long>(g_deferred_graphics.load(std::memory_order_relaxed)),
                    g_deferred_ns.load(std::memory_order_relaxed) / 1e6 / static_cast<double>(done), left);
    }
}
bool deferrable(uint64_t print) { return deferrable_prints().count(print) != 0; }
}  // namespace

// Las etapas gráficas, igual (defer_graphics, <datos>/sin_aplazar_graficos lo quita): traducir cada shader nuevo son
// 14-25 ms en NvnSubmit, 28-70 por cada 10 s del combate en frío. El ejecutor solo lo pide cuando los targets enlazados se
// pintan cada frame, y no enlaza ninguna etapa del programa mientras falte alguna (sus draws no se dibujan).
bool nvn::ensure_translated(ProgramStage& stage, bool defer_graphics) {
    // Switch 2: a stage whose code isn't there yet (pending in keep_nvn2_code) isn't translated from what is: its draws
    // wait (skipped) while the poller looks for it, up to kNvn2CodeUses first uses. <data>/sin_espera_codigo_nvn2: no wait.
    if (!stage.tried && !stage.code_size && stage.code && stage.control &&
        nvnshader::is_nvn2_control(stage.control) && stage.nvn2_code_waits < kNvn2CodeUses &&
        !NVN_FLAG("sin_espera_codigo_nvn2")) {
        // With the poller's mutex: it may be giving the stage its copy right now (code and code_size together).
        std::lock_guard lock(g_nvn2_pending_mutex);
        if (!stage.code_size) {
            const uint32_t length = nvn2_code_length(stage);
            std::vector<uint8_t> code(length);
            if (!length || safe_copy(code.data(), reinterpret_cast<const void*>(stage.code), length) != length ||
                !nvnshader::nvn2_code_matches(code.data(), code.size(), static_cast<const uint8_t*>(stage.control))) {
                if (++stage.nvn2_code_waits == kNvn2CodeUses)
                    NVN_LOG("NVN2: el código de una etapa no apareció en %d usos: se traduce lo que hay\n", kNvn2CodeUses);
                return false;
            }
            const std::vector<uint8_t>* copy = keep_nvn2_bytes(std::move(code));  // there now: ours from here on
            stage.code = reinterpret_cast<uint64_t>(copy->data());
            stage.code_size = copy->size();
        }
    }
    if (!stage.tried) {
        set_stage_constants(stage);
        defer_graphics = defer_graphics && !NVN_FLAG("sin_aplazar_graficos");
        const bool defer = (defer_graphics || !deferrable_prints().empty()) && !NVN_FLAG("sin_aplazar");
        // Cada shader aplazado se conoce por su huella (el contenido del código), no por dónde está: el juego reutiliza
        // direcciones al crear programas. translate_stage la deja en stage.print también cuando aplaza.
        if (defer && stage.print) {  // ya se intentó: ¿sigue en el hilo? (sin volver a calcular la clave en cada bind)
            std::lock_guard lock(g_deferred_mutex);
            if (g_deferred_pending.count(stage.print)) return false;  // la etapa no se enlaza todavía
        }
        t_defer = defer, t_defer_graphics = defer && defer_graphics, t_deferred = false;
        translate_stage(stage);
        t_defer = t_defer_graphics = false;
        if (t_deferred) {  // no está en la caché y se puede aplazar
            const uint64_t id = stage.print;
            bool queued = false, finished = false;
            {
                std::lock_guard lock(g_deferred_mutex);
                finished = g_deferred_finished.count(id) != 0;
                queued = !finished && g_deferred_pending.count(id) != 0;  // lo pidió otro programa con el mismo shader
            }
            if (queued) return false;
            if (!finished && id) {  // copia del código (el programa puede destruirse) y a la cola
                DeferredJob job;
                job.id = id;
                uint32_t begin = 0, end = 0;
                if (stage.control) {
                    memcpy(&begin, static_cast<const uint8_t*>(stage.control) + 0x700, 4);
                    memcpy(&end, static_cast<const uint8_t*>(stage.control) + 0x704, 4);
                }
                // (take_snapshot busca el código en los memory pools del juego; el del programa es ya una copia nuestra)
                const size_t bound = stage.code_size ? stage.code_size : code_bound(stage.code);
                const size_t n = std::min<size_t>(size_t{std::max(begin, end)} + 0x1000, bound);
                if (begin && begin <= 0x100000 && end <= begin + 0x10000 && n >= begin) {
                    const auto* c = reinterpret_cast<const uint8_t*>(stage.code);
                    job.code.code.assign(c, c + n);
                    job.code.control.assign(static_cast<const uint8_t*>(stage.control),
                                            static_cast<const uint8_t*>(stage.control) + kControlBytes);
                    static std::once_flag started;
                    std::call_once(started, [] {
                        for (int k = 0; k < 2; k++) std::thread(deferred_loop, k).detach();  // viven lo que el proceso
                    });
                    {
                        std::lock_guard lock(g_deferred_mutex);
                        g_deferred_pending.insert(id);
                        g_deferred_queue.push_back(std::move(job));
                    }
                    g_deferred_cv.notify_one();
                    return false;
                }
            }
            // Ya pasó por el hilo y no quedó en la caché (falló, o la caché está llena), o no se pudo copiar: aquí.
            translate_stage(stage);
        }
        stage.tried = true;
    }
    return stage.module != VK_NULL_HANDLE;
}

bool nvn::use_stripped_module(const ProgramStage& stage) {
    if (!stage.stripped_module) return false;
    if (NVN_FLAG("sin_barrera_uniforme")) return true;
    switch (stage.uniform_barrier_entry) {  // el orden de kUniformBarrierShaders
        case 0: return NVN_FLAG("sin_barrera_exposicion");
        case 1: return NVN_FLAG("sin_barrera_reduccion");
        default: return false;
    }
}

nvn::ProgramStage::Variant nvn::geometry_variant(ProgramStage& stage, uint64_t previous_stores, int input_topology,
                                                 int layer_chunk_base, bool layer_chunk_cull) {
    const uint64_t key = previous_stores << 3 ^ static_cast<uint64_t>(input_topology) ^
                         static_cast<uint64_t>(layer_chunk_base + 1) * 0x9E3779B97F4A7C15ull ^
                         (layer_chunk_cull ? 0xC2B2AE3D27D4EB4Full : 0);
    if (auto it = stage.variants.find(key); it != stage.variants.end()) return it->second;
    ProgramStage variant;
    variant.code = stage.code;
    variant.code_size = stage.code_size;
    variant.control = stage.control;
    variant.constants = stage.constants;
    variant.constants_size = stage.constants_size;
    variant.logic_or_targets = stage.logic_or_targets;  // la de los genéricos de una variante con OR emulado, también
    variant.unsigned_color_targets = stage.unsigned_color_targets;  // y de una entera
    variant.signed_color_targets = stage.signed_color_targets;
    variant.integer_handles = stage.integer_handles;
    variant.input_attachments = stage.input_attachments;  // y de una de adjuntos leídos en su píxel
    variant.xfb_gs_capture = stage.xfb_gs_capture;  // y la del GS con captura
    variant.layer_chunk_base = layer_chunk_base;
    variant.layer_chunk_cull = layer_chunk_cull;
    ProgramStage::Variant v;
    if (translate_stage(variant, previous_stores, input_topology)) {
        v.module = variant.module;
        v.spirv_id = variant.spirv_id;
        v.cache_key = variant.cache_key;
        v.layer_cull = variant.shader.layer_cull;
        // DEPURACIÓN (Disco Elysium, letras): el layout sale de los recursos de la etapa original; si la variante declara
        // otros (bindings corridos, otro tipo), el Adreno no enlaza ("Bind group info mismatches").
        const auto& a = stage.shader.resources;
        const auto& b = variant.shader.resources;
        bool same = a.size() == b.size();
        for (size_t k = 0; same && k < a.size(); k++)
            same = a[k].kind == b[k].kind && a[k].binding == b[k].binding && a[k].cbuf_index == b[k].cbuf_index &&
                   a[k].cbuf_offset == b[k].cbuf_offset && a[k].texture_type == b[k].texture_type &&
                   a[k].count == b[k].count && a[k].is_depth == b[k].is_depth && a[k].is_integer == b[k].is_integer;
        // Los bindings de la variante se renumeran a los de la original (sus recursos son un subconjunto: el optimizador
        // quita los UBO que solo usaban los genéricos que ahora se leen a cero, y los demás se corrían), en el SPIR-V y en
        // la lista. Así vale el layout de la original. Sin eso, en Disco Elysium no se dibujaba el texto del menú (el pixel
        // de TextMeshPro sobre la ventana no enlazaba).
        if (!same && v.module) {
            std::unordered_map<uint32_t, uint32_t> remap;
            bool ok = true;
            for (const auto& r : b) {
                const auto it = std::find_if(a.begin(), a.end(), [&](const nvnshader::Resource& o) {
                    return o.kind == r.kind && o.set == r.set && o.cbuf_index == r.cbuf_index &&
                           o.cbuf_offset == r.cbuf_offset && o.texture_type == r.texture_type && o.count == r.count &&
                           o.is_depth == r.is_depth;
                });
                if (it == a.end() || r.set != 0) {
                    ok = ok && r.set != 0 && it != a.end() && it->binding == r.binding;
                    continue;
                }
                remap[r.binding] = it->binding;
            }
            std::vector<uint32_t>& spv = variant.shader.spirv;
            if (ok && spv.size() > 5) {
                std::unordered_set<uint32_t> other_sets;  // ids con DescriptorSet distinto de 0: no se tocan
                for (size_t i = 5; i < spv.size();) {
                    const uint32_t count = spv[i] >> 16, op = spv[i] & 0xFFFF;
                    if (!count) break;
                    if (op == 71 && count >= 4 && spv[i + 2] == 34 && spv[i + 3] != 0) other_sets.insert(spv[i + 1]);
                    i += count;
                }
                for (size_t i = 5; i < spv.size();) {
                    const uint32_t count = spv[i] >> 16, op = spv[i] & 0xFFFF;
                    if (!count) break;
                    if (op == 71 && count >= 4 && spv[i + 2] == 33 && !other_sets.count(spv[i + 1]))
                        if (auto m = remap.find(spv[i + 3]); m != remap.end()) spv[i + 3] = m->second;
                    i += count;
                }
                for (auto& r : variant.shader.resources)
                    if (auto m = remap.find(r.binding); r.set == 0 && m != remap.end()) r.binding = m->second;
                VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                info.codeSize = spv.size() * sizeof(uint32_t);
                info.pCode = spv.data();
                VkShaderModule fixed = VK_NULL_HANDLE;
                if (vkCreateShaderModule(nvn::vk()->device, &info, nullptr, &fixed) == VK_SUCCESS) {
                    vkDestroyShaderModule(nvn::vk()->device, v.module, nullptr);
                    v.module = fixed;
                    v.spirv_id = nvn::spirv_identity(variant.shader);
                    v.cache_key = {};  // su SPIR-V de la caché es el de antes de renumerar: fuera del precalentado
                    same = true;
                    static int fixed_logged = 0;
                    if (nvn::first_times(fixed_logged, 12))
                        NVN_LOG("variante de %016llx: %zu bindings renumerados a los de la original\n",
                                static_cast<unsigned long long>(stage.print), remap.size());
                }
            }
        }
        static int logged = 0;
        if (!same && nvn::first_times(logged, 12)) {
            auto list = [](const std::vector<nvnshader::Resource>& rs) {
                std::string s;
                char buf[96];
                for (const auto& r : rs) {
                    snprintf(buf, sizeof buf, " [%u:k%d c%u+0x%x t%u n%u%s%s]", r.binding, static_cast<int>(r.kind),
                             r.cbuf_index, r.cbuf_offset, r.texture_type, r.count, r.is_depth ? " d" : "",
                             r.is_integer ? " i" : "");
                    s += buf;
                }
                return s;
            };
            NVN_LOG("variante de %016llx con otros recursos:\n  original%s\n  variante%s\n",
                    static_cast<unsigned long long>(stage.print), list(a).c_str(), list(b).c_str());
        }
    }
    return stage.variants[key] = v;
}

const nvn::ProgramStage* nvn::logic_or_variant(const ProgramStage& stage, uint32_t targets) {
    // Por la huella del código (o su dirección si no la tiene): la misma etapa la comparten varios programas del juego.
    static std::mutex mutex;
    static std::map<std::pair<uint64_t, uint32_t>, std::unique_ptr<ProgramStage>> variants;
    std::lock_guard lock(mutex);
    std::unique_ptr<ProgramStage>& slot =
        variants[{(stage.print ? stage.print : stage.code) ^ (~stage.previous_stores * 0x9E3779B97F4A7C15ull), targets}];
    if (!slot) {
        slot = std::make_unique<ProgramStage>();
        ProgramStage& v = *slot;
        v.code = stage.code;
        v.code_size = stage.code_size;
        v.control = stage.control;
        v.constants = stage.constants;
        v.constants_size = stage.constants_size;
        v.previous_stores = stage.previous_stores;
        v.logic_or_targets = targets;
        v.tried = true;
        const bool ok = translate_stage(v);
        NVN_LOG("pixel %016llx: variante con la operación lógica OR emulada en los render targets 0x%x: %s (%zu recursos, "
                "%zu los del juego)\n", static_cast<unsigned long long>(stage.print), targets,
                ok ? "traducida" : v.shader.error.c_str(), v.shader.resources.size(), stage.shader.resources.size());
    }
    return slot->module ? slot.get() : nullptr;
}

const nvn::ProgramStage* nvn::generics_variant(const ProgramStage& stage, uint64_t previous_stores, const ProgramStage* vs) {
    static std::mutex mutex;
    static std::map<std::pair<uint64_t, uint64_t>, std::unique_ptr<ProgramStage>> variants;
    std::lock_guard lock(mutex);
    std::unique_ptr<ProgramStage>& slot = variants[{stage.print ? stage.print : stage.code, previous_stores}];
    if (!slot) {
        slot = std::make_unique<ProgramStage>();
        ProgramStage& v = *slot;
        v.code = stage.code;
        v.code_size = stage.code_size;
        v.control = stage.control;
        v.constants = stage.constants;
        v.constants_size = stage.constants_size;
        v.previous_stores = previous_stores;
        v.tried = true;
        const bool ok = translate_stage(v, previous_stores);
        static int logged = 0;
        if (nvn::first_times(logged, 24))
            NVN_LOG("pixel %016llx: variante con los genéricos 0x%llx (lee 0x%llx; vertex %016llx): %s, %zu recursos (la del "
                    "juego %zu)\n",
                    static_cast<unsigned long long>(stage.print), static_cast<unsigned long long>(previous_stores),
                    static_cast<unsigned long long>(stage.shader.input_generics),
                    static_cast<unsigned long long>(vs ? vs->print : 0), ok ? "traducida" : v.shader.error.c_str(),
                    v.shader.resources.size(), stage.shader.resources.size());
        if (vs && NVN_FLAG("volcar_genericos")) {  // DEPURACIÓN: el par, para estudiarlo con shadertool
            char name[64];
            snprintf(name, sizeof name, "par_%016llx_ps", static_cast<unsigned long long>(stage.print));
            dump_code(stage.code, name);
            if (stage.control) dump_code(reinterpret_cast<uint64_t>(stage.control), std::string(name) + "_ctrl");
            snprintf(name, sizeof name, "par_%016llx_vs_%016llx", static_cast<unsigned long long>(stage.print),
                     static_cast<unsigned long long>(vs->print));
            dump_code(vs->code, name);
            if (vs->control) dump_code(reinterpret_cast<uint64_t>(vs->control), std::string(name) + "_ctrl");
        }
    }
    return slot->module ? slot.get() : nullptr;
}

const nvn::ProgramStage* nvn::xfb_variant(const ProgramStage& stage) {
    static std::mutex mutex;
    static std::map<uint64_t, std::unique_ptr<ProgramStage>> variants;
    std::lock_guard lock(mutex);
    std::unique_ptr<ProgramStage>& slot = variants[stage.print ? stage.print : stage.code];
    if (!slot) {
        slot = std::make_unique<ProgramStage>();
        ProgramStage& v = *slot;
        v.code = stage.code;
        v.code_size = stage.code_size;
        v.control = stage.control;
        v.constants = stage.constants;
        v.constants_size = stage.constants_size;
        v.previous_stores = stage.previous_stores;
        v.xfb_capture_always = true;
        v.tried = true;
        const bool ok = translate_stage(v);
        bool has_xfb = false;
        for (const nvnshader::Resource& r : v.shader.resources)
            has_xfb |= r.kind == nvnshader::Resource::StorageBuffer && r.cbuf_index == nvnshader::kXfbBank && r.texture_type;
        NVN_LOG("vertex %016llx: variante de captura (transform feedback): %s\n", static_cast<unsigned long long>(stage.print),
                !ok ? v.shader.error.c_str() : has_xfb ? "traducida" : "sin genéricos que capturar");
        if (ok && !has_xfb && v.module) {
            vkDestroyShaderModule(nvn::vk()->device, v.module, nullptr);
            v.module = VK_NULL_HANDLE;
        }
    }
    return slot->module ? slot.get() : nullptr;
}

const nvn::ProgramStage* nvn::xfb_gs_variant(const ProgramStage& stage) {
    static std::mutex mutex;
    static std::map<uint64_t, std::unique_ptr<ProgramStage>> variants;
    std::lock_guard lock(mutex);
    std::unique_ptr<ProgramStage>& slot = variants[stage.print ? stage.print : stage.code];
    if (!slot) {
        slot = std::make_unique<ProgramStage>();
        ProgramStage& v = *slot;
        v.code = stage.code;
        v.code_size = stage.code_size;
        v.control = stage.control;
        v.constants = stage.constants;
        v.constants_size = stage.constants_size;
        v.previous_stores = stage.previous_stores;
        v.xfb_gs_capture = true;
        v.tried = true;
        const bool ok = translate_stage(v);
        uint32_t stride = 0;
        bool counter = false;
        for (const nvnshader::Resource& r : v.shader.resources) {
            if (r.kind != nvnshader::Resource::StorageBuffer) continue;
            if (r.cbuf_index == nvnshader::kXfbBank) stride = r.texture_type;
            counter |= r.cbuf_index == nvnshader::kXfbCountBank;
        }
        NVN_LOG("geometry %016llx: variante de captura (transform feedback, cuenta en la GPU): %s, %u bytes por vértice\n",
                static_cast<unsigned long long>(stage.print), !ok ? v.shader.error.c_str() : stride && counter ? "traducida" : "sin captura",
                stride);
        // Su código, para shadertool (XFB_GS=1): no se puede probar con MoltenVK (sin geometry shaders).
        char name[48];
        snprintf(name, sizeof name, "xfb_gs_%016llx", static_cast<unsigned long long>(stage.print));
        dump_code(stage.code, name);
        if (stage.control) dump_code(reinterpret_cast<uint64_t>(stage.control), std::string(name) + "_ctrl");
        if (ok && !(stride && counter) && v.module) {
            vkDestroyShaderModule(nvn::vk()->device, v.module, nullptr);
            v.module = VK_NULL_HANDLE;
        }
    }
    return slot->module ? slot.get() : nullptr;
}

const nvn::ProgramStage* nvn::vertex_input_variant(const ProgramStage& stage, uint32_t uint_inputs, uint32_t sint_inputs,
                                                   uint32_t uscaled_inputs, uint32_t sscaled_inputs) {
    using Key = std::tuple<uint64_t, bool, uint32_t, uint32_t, uint32_t, uint32_t>;
    static std::mutex mutex;
    static std::map<Key, std::unique_ptr<ProgramStage>> variants;
    std::lock_guard lock(mutex);
    std::unique_ptr<ProgramStage>& slot = variants[{stage.print ? stage.print : stage.code, stage.xfb_capture_always,
                                                    uint_inputs, sint_inputs, uscaled_inputs, sscaled_inputs}];
    if (!slot) {
        slot = std::make_unique<ProgramStage>();
        ProgramStage& v = *slot;
        v.code = stage.code;
        v.code_size = stage.code_size;
        v.control = stage.control;
        v.constants = stage.constants;
        v.constants_size = stage.constants_size;
        v.previous_stores = stage.previous_stores;
        v.xfb_capture_always = stage.xfb_capture_always;
        v.uint_vertex_inputs = uint_inputs;
        v.sint_vertex_inputs = sint_inputs;
        v.uscaled_vertex_inputs = uscaled_inputs;
        v.sscaled_vertex_inputs = sscaled_inputs;
        v.tried = true;
        const bool ok = translate_stage(v);
        bool same = ok && v.shader.resources.size() == stage.shader.resources.size();
        for (size_t i = 0; same && i < v.shader.resources.size(); i++) {
            const nvnshader::Resource &a = v.shader.resources[i], &b = stage.shader.resources[i];
            same = a.kind == b.kind && a.binding == b.binding && a.set == b.set && a.cbuf_index == b.cbuf_index &&
                   a.cbuf_offset == b.cbuf_offset && a.count == b.count;
        }
        NVN_LOG("vertex %016llx: variante de entradas enteras (uint 0x%x int 0x%x uscaled 0x%x sscaled 0x%x%s): %s\n",
                static_cast<unsigned long long>(stage.print), uint_inputs, sint_inputs, uscaled_inputs, sscaled_inputs,
                stage.xfb_capture_always ? ", sobre la de captura" : "",
                !ok ? v.shader.error.c_str() : same ? "traducida" : "otros recursos: no se usa");
        if (ok && !same && v.module) {
            vkDestroyShaderModule(nvn::vk()->device, v.module, nullptr);
            v.module = VK_NULL_HANDLE;
        }
    }
    return slot->module ? slot.get() : nullptr;
}

const nvn::ProgramStage* nvn::feedback_variant(const ProgramStage& stage,
                                               const std::vector<nvnshader::Options::InputAttachment>& attachments) {
    // Por la huella del código (o su dirección), las variantes de partida (genéricos, OR, entera) y la lista.
    static std::mutex mutex;
    static std::map<std::string, std::unique_ptr<ProgramStage>> variants;
    std::string key(reinterpret_cast<const char*>(&stage.spirv_id), sizeof stage.spirv_id);
    const uint64_t base = stage.print ? stage.print : stage.code;
    key.append(reinterpret_cast<const char*>(&base), sizeof base);
    for (const auto& a : attachments) key.append(reinterpret_cast<const char*>(&a), sizeof a);
    std::lock_guard lock(mutex);
    std::unique_ptr<ProgramStage>& slot = variants[key];
    if (!slot) {
        slot = std::make_unique<ProgramStage>();
        ProgramStage& v = *slot;
        v.code = stage.code;
        v.code_size = stage.code_size;
        v.control = stage.control;
        v.constants = stage.constants;
        v.constants_size = stage.constants_size;
        v.previous_stores = stage.previous_stores;
        v.logic_or_targets = stage.logic_or_targets;
        v.unsigned_color_targets = stage.unsigned_color_targets;
        v.signed_color_targets = stage.signed_color_targets;
        v.integer_handles = stage.integer_handles;
        v.alpha_test_func = stage.alpha_test_func;
        v.alpha_test_ref = stage.alpha_test_ref;
        v.input_attachments = attachments;
        v.tried = true;
        const bool ok = translate_stage(v);
        // El ejecutor enlaza con los recursos de la etapa de partida: los mismos, con esas texturas como input attachment.
        bool same = ok && v.shader.resources.size() == stage.shader.resources.size();
        size_t declared = 0;
        for (size_t i = 0; same && i < v.shader.resources.size(); i++) {
            const nvnshader::Resource &a = v.shader.resources[i], &b = stage.shader.resources[i];
            same = a.kind == b.kind && a.binding == b.binding && a.set == b.set && a.cbuf_index == b.cbuf_index &&
                   a.cbuf_offset == b.cbuf_offset && a.count == b.count;
            declared += a.input_attachment >= 0;
        }
        same = same && declared == attachments.size();
        static int logged = 0;
        if (nvn::first_times(logged, 80) || !ok || !same)
            NVN_LOG("pixel %016llx: variante de adjuntos leídos en su píxel (%zu texturas): %s\n",
                    static_cast<unsigned long long>(stage.print), attachments.size(),
                    !ok ? v.shader.error.c_str() : same ? "traducida" : "otros recursos: no se usa");
        if (ok && !same && v.module) {
            vkDestroyShaderModule(nvn::vk()->device, v.module, nullptr);
            v.module = VK_NULL_HANDLE;
        }
    }
    return slot->module ? slot.get() : nullptr;
}

const nvn::ProgramStage* nvn::integer_variant(const ProgramStage& stage, uint32_t uint_targets, uint32_t sint_targets,
                                              uint64_t textures) {
    // Por la huella del código (o su dirección), el OR de la etapa de partida y las claves.
    using Key = std::tuple<uint64_t, uint32_t, uint32_t, uint32_t, uint64_t>;
    static std::mutex mutex;
    static std::map<Key, std::unique_ptr<ProgramStage>> variants;
    std::lock_guard lock(mutex);
    std::unique_ptr<ProgramStage>& slot =
        variants[{(stage.print ? stage.print : stage.code) ^ (~stage.previous_stores * 0x9E3779B97F4A7C15ull),
                  stage.logic_or_targets, uint_targets, sint_targets, textures}];
    if (!slot) {
        slot = std::make_unique<ProgramStage>();
        ProgramStage& v = *slot;
        v.code = stage.code;
        v.code_size = stage.code_size;
        v.control = stage.control;
        v.constants = stage.constants;
        v.constants_size = stage.constants_size;
        v.previous_stores = stage.previous_stores;
        v.logic_or_targets = stage.logic_or_targets;
        v.unsigned_color_targets = uint_targets;
        v.signed_color_targets = sint_targets;
        v.input_attachments = stage.input_attachments;
        for (size_t i = 0; i < stage.shader.resources.size() && i < 64; i++)
            if (textures >> i & 1)
                v.integer_handles.push_back({stage.shader.resources[i].cbuf_index, stage.shader.resources[i].cbuf_offset});
        v.tried = true;
        const bool ok = translate_stage(v);
        // El ejecutor enlaza con los recursos de la etapa de partida: tienen que ser los mismos (solo cambia is_integer).
        bool same = ok && v.shader.resources.size() == stage.shader.resources.size();
        for (size_t i = 0; same && i < v.shader.resources.size(); i++) {
            const nvnshader::Resource &a = v.shader.resources[i], &b = stage.shader.resources[i];
            same = a.kind == b.kind && a.binding == b.binding && a.set == b.set && a.cbuf_index == b.cbuf_index &&
                   a.cbuf_offset == b.cbuf_offset && a.count == b.count;
        }
        NVN_LOG("pixel %016llx: variante entera (salidas uint 0x%x int 0x%x, texturas 0x%llx%s): %s\n",
                static_cast<unsigned long long>(stage.print), uint_targets, sint_targets, static_cast<unsigned long long>(textures),
                stage.logic_or_targets ? ", sobre la del OR" : "",
                !ok ? v.shader.error.c_str() : same ? "traducida" : "otros recursos: no se usa");
        if (ok && !same && v.module) {
            vkDestroyShaderModule(nvn::vk()->device, v.module, nullptr);
            v.module = VK_NULL_HANDLE;
        }
    }
    return slot->module ? slot.get() : nullptr;
}

const nvn::ProgramStage* nvn::alpha_test_variant(const ProgramStage& stage, uint32_t func, float ref) {
    // Por la traducción de partida (spirv_id: genéricos, OR, entera ya puestas), la huella, la función y la referencia.
    uint32_t ref_bits;
    memcpy(&ref_bits, &ref, sizeof ref_bits);
    using Key = std::tuple<uint64_t, uint64_t, uint32_t, uint32_t>;
    static std::mutex mutex;
    static std::map<Key, std::unique_ptr<ProgramStage>> variants;
    std::lock_guard lock(mutex);
    std::unique_ptr<ProgramStage>& slot =
        variants[{stage.spirv_id, stage.print ? stage.print : stage.code, func, ref_bits}];
    if (!slot) {
        slot = std::make_unique<ProgramStage>();
        ProgramStage& v = *slot;
        v.code = stage.code;
        v.code_size = stage.code_size;
        v.control = stage.control;
        v.constants = stage.constants;
        v.constants_size = stage.constants_size;
        v.previous_stores = stage.previous_stores;
        v.logic_or_targets = stage.logic_or_targets;
        v.unsigned_color_targets = stage.unsigned_color_targets;
        v.signed_color_targets = stage.signed_color_targets;
        v.integer_handles = stage.integer_handles;
        v.input_attachments = stage.input_attachments;
        v.alpha_test_func = func;
        v.alpha_test_ref = ref;
        v.tried = true;
        const bool ok = translate_stage(v);
        // El ejecutor enlaza con los recursos de la etapa de partida: tienen que ser los mismos (solo cambia el final).
        bool same = ok && v.shader.resources.size() == stage.shader.resources.size();
        for (size_t i = 0; same && i < v.shader.resources.size(); i++) {
            const nvnshader::Resource &a = v.shader.resources[i], &b = stage.shader.resources[i];
            same = a.kind == b.kind && a.binding == b.binding && a.set == b.set && a.cbuf_index == b.cbuf_index &&
                   a.cbuf_offset == b.cbuf_offset && a.count == b.count;
        }
        NVN_LOG("pixel %016llx: variante con alpha test (función %u, referencia %g): %s\n",
                static_cast<unsigned long long>(stage.print), func, ref,
                !ok ? v.shader.error.c_str() : same ? "traducida" : "otros recursos: no se usa");
        if (ok && !same && v.module) {
            vkDestroyShaderModule(nvn::vk()->device, v.module, nullptr);
            v.module = VK_NULL_HANDLE;
        }
    }
    return slot->module ? slot.get() : nullptr;
}

// 8 bytes por paso y mezcla final (como hash_bytes del ejecutor): ~10 µs para el SPIR-V de un pixel shader de MH Rise.
uint64_t nvn::spirv_identity(const nvnshader::Translated& t) {
    uint64_t h = 0x84222325cbf29ce4ULL;
    auto mix = [&h](uint64_t w) {
        h = (h ^ w) * 0x9E3779B97F4A7C15ULL;
        h ^= h >> 29;
    };
    mix(static_cast<uint64_t>(t.stage) | uint64_t{t.has_bindless_set} << 8 | uint64_t{t.spirv.size()} << 16);
    const uint32_t* w = t.spirv.data();
    size_t k = 0;
    for (; k + 2 <= t.spirv.size(); k += 2) mix(uint64_t{w[k]} | uint64_t{w[k + 1]} << 32);
    if (k < t.spirv.size()) mix(w[k]);
    mix(t.input_generics);
    mix(t.output_generics);
    mix(t.resources.size());
    for (const nvnshader::Resource& r : t.resources)
        mix(uint64_t{static_cast<uint32_t>(r.kind)} | uint64_t{r.set} << 8 | uint64_t{r.binding} << 16 | uint64_t{r.count} << 40);
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return h ? h : 1;  // 0 es "sin traducir"
}

bool nvn::shader_cache_ready(int timeout_ms) {
    if (NVN_FLAG("sin_cache_spirv")) return false;
    open_spirv_cache();
    return nvn::spirv_cache::global().wait_loaded(std::chrono::milliseconds(timeout_ms));
}

bool nvn::cached_translation(const spirv_cache::Key& key, nvnshader::Translated& out) {
    return nvn::spirv_cache::global().find(key, out);
}

void nvn::dump_stage_code(const ProgramStage& stage, const std::string& name) {
    dump_code(stage.code, name);
    if (stage.control) dump_code(reinterpret_cast<uint64_t>(stage.control), name + "_ctrl");
}

extern "C" {

// El juego puede finalizar un programa con comandos que lo usan aún sin reproducir (Xenoblade DE, Valle de la Espada:
// BindProgram de un programa ya destruido leído por scan_pass -> fallo de segmentación en 'tried', offset 0x2c), y un
// pipeline nuevo de un draw pendiente necesitaría sus módulos. Como las texturas (nvnTextureFinalize): el objeto se saca
// de la tabla y se conserva, módulos incluidos (pocos programas se finalizan: al cambiar de escena).
static void keep_program(void* program, std::unique_ptr<nvn::Program> p, const char* why) {
    if (!p) return;
    static std::mutex m;
    static std::vector<std::unique_ptr<nvn::Program>> finalized;
    std::lock_guard lock(m);
    finalized.push_back(std::move(p));
    static int logged = 0;
    if (nvn::first_times(logged, 4))
        NVN_LOG("programa %p %s por el juego: se conserva por si queda grabado (%zu conservados)\n", program, why,
                finalized.size());
}
nvn::Boolean nvnProgramInitialize(void* program, void*) {
    open_spirv_cache();
    // Inicializado otra vez sin finalizarlo: el de antes no se borra (g_programs.create lo destruía, con los BindProgram
    // ya grabados apuntándole). Unity no lo hace (main+0x98b728 y main+0x98bd1c inicializan objetos nuevos y
    // main+0x98bf70 los finaliza), pero la cola no puede quedarse con un puntero a memoria liberada si algún juego sí.
    keep_program(program, g_programs.take(program), "reinicializado");
    g_programs.create(program);
    return 1;
}
void nvnProgramFinalize(void* program) { keep_program(program, g_programs.take(program), "finalizado"); }

static nvn::Boolean set_shaders(void* program, int count, const ShaderData* stages, uint64_t caller);
nvn::Boolean nvnProgramSetShaders(void* program, int count, const ShaderData* stages) {
    return set_shaders(program, count, stages, reinterpret_cast<uint64_t>(__builtin_return_address(0)));
}
static nvn::Boolean set_shaders(void* program, int count, const ShaderData* stages, uint64_t caller) {
    nvn::Program* p = g_programs.get(program);
    if (!p) return 0;
    for (nvn::ProgramStage& s : p->stages) {
        if (s.module) vkDestroyShaderModule(nvn::vk()->device, s.module, nullptr);
        if (s.stripped_module) vkDestroyShaderModule(nvn::vk()->device, s.stripped_module, nullptr);
    }
    p->stages.clear();
    p->stages.resize(count);
    // Del código solo se apunta la dirección: el juego puede terminar de escribirlo después (NVN lo lee
    // al dibujar), así que la etapa es del executor la primera vez que se enlaza; la precarga la deja traducida antes.
    // La sección de control se copia ya (keep_control): es ahora cuando NVN la lee, y después puede no estar.
    std::vector<size_t> pending;
    for (int k = 0; k < count; k++) {
        p->stages[k].code = stages[k].code;
        p->stages[k].game_control = stages[k].control;
        p->stages[k].control = keep_control(stages[k].control);
        if (!keep_nvn2_code(p->stages[k], count, stages, k, caller)) pending.push_back(k);  // NVN2: the code is only there now
    }
    for (int k = 0; k < count; k++)  // traducidas antes del primer draw
        if (std::find(pending.begin(), pending.end(), static_cast<size_t>(k)) == pending.end())
            prefetch(p->stages[k].code, p->stages[k].control);
    // Única en toda la ejecución: un Program nuevo puede reutilizar la memoria de otro ya finalizado, y las
    // cachés del ejecutor (pipelines, layouts, sets) van por (ProgramStage*, generación).
    static std::atomic<uint64_t> serial{0};
    p->generation = ++serial;
    {
        // NVN2: stages left pending by an earlier call, after this one kept its own code (what is in the staging memory
        // now is this call's, and is refused for them as someone else's).
        std::lock_guard lock(g_nvn2_pending_mutex);
        if (!g_nvn2_pending.empty()) retry_pending_nvn2_code(0, 0, "tras el siguiente nvnProgramSetShaders");
        if (pending.empty()) return 1;
        if (g_nvn2_pending.size() > 256) g_nvn2_pending.erase(g_nvn2_pending.begin(), g_nvn2_pending.begin() + 128);
        for (size_t k : pending)
            g_nvn2_pending.push_back({program, p->generation, k, p->stages[k].code, nvn2_code_length(p->stages[k]),
                                      std::chrono::steady_clock::now()});
        static std::once_flag poller;
        std::call_once(poller, [] { std::thread(nvn2_code_poller).detach(); });
    }
    g_nvn2_poll_cv.notify_one();
    return 1;
}
// Etiquetas para herramientas de depuración de GPU: sin VK_EXT_debug_utils en el Adreno no hay quien las lea.
void nvnProgramSetDebugLabel(void*, const char*) {}

// NVNshaderDataExt: lo de NVNshaderData y un puntero a datos de depuración (24 bytes; como lo lee el port de MHGU), que
// aquí no se usan: las mismas etapas que SetShaders.
struct ShaderDataExt {
    uint64_t code;
    const void* control;
    const void* debug;
};
static_assert(sizeof(ShaderDataExt) == 24);
nvn::Boolean nvnProgramSetShadersExt(void* program, int count, const ShaderDataExt* stages) {
    std::vector<ShaderData> plain(count > 0 && stages ? count : 0);
    for (size_t k = 0; k < plain.size(); k++) plain[k] = {stages[k].code, stages[k].control};
    return set_shaders(program, static_cast<int>(plain.size()), plain.data(),
                       reinterpret_cast<uint64_t>(__builtin_return_address(0)));
}

// Subrutinas de GLSL: el traductor no las tiene (los shaders que las usen llaman siempre a la primera). Se acepta el
// enlace para que el programa siga valiendo y se avisa.
nvn::Boolean nvnProgramSetSubroutineLinkage(void*, int count, const void* const*) {
    static std::atomic<int> logged{0};
    if (count > 0 && nvn::first_times(logged, 4)) NVN_LOG("enlace de subrutinas (%d mapas): sin soporte\n", count);
    return 1;
}

// NVNsampleShadingMode (DEFAULT_FRAGMENT 0, FORCE_SAMPLE_SHADING_ON 1, FORCE_SAMPLE_SHADING_OFF 2): se guarda en el
// programa. Solo cambia algo con multisample, que el port no usa en sus pases (sampleShadingEnable sería otro campo de
// PipelineKey).
void nvnProgramSetSampleShading(void* program, int mode) {
    if (nvn::Program* p = g_programs.get(program)) p->sample_shading = mode;
}

// NVN2's program builder (Monster Hunter Stories 3): SetDevice, SetDefaults, SetShaders, then
// nvnProgramInitializeFromBuilder does nvnProgramInitialize + nvnProgramSetShaders in one. The builder is the game's
// memory. The game itself writes the stage count at +0x28 and the NVNshaderData array at +0x30 when it skips
// SetShaders (main+0x317070), so those are the SDK's places; the device goes at +0x0, which only these read.
// SetDefaults keeps the device (SetDevice comes first in the game, main+0x317050).
struct ProgramBuilder {
    void* device;        // +0x00
    uint8_t pad[0x20];
    int32_t count;       // +0x28
    int32_t pad2;
    const ShaderData* stages;  // +0x30
};
static_assert(offsetof(ProgramBuilder, count) == 0x28 && offsetof(ProgramBuilder, stages) == 0x30);
void nvnProgramBuilderSetDevice(ProgramBuilder* b, void* device) { b->device = device; }
void nvnProgramBuilderSetDefaults(ProgramBuilder* b) {
    b->count = 0;
    b->stages = nullptr;
}
void nvnProgramBuilderSetShaders(ProgramBuilder* b, int count, const ShaderData* stages) {
    b->count = count;
    b->stages = stages;
}
nvn::Boolean nvnProgramInitializeFromBuilder(void* program, const ProgramBuilder* b) {
    if (!nvnProgramInitialize(program, b ? b->device : nullptr)) return 0;
    if (!b || b->count <= 0 || !b->stages) return 1;
    return set_shaders(program, b->count, b->stages, reinterpret_cast<uint64_t>(__builtin_return_address(0)));
}

}  // extern "C"

NVN_PROC(nvnProgramBuilderSetDevice);
NVN_PROC(nvnProgramBuilderSetDefaults);
NVN_PROC(nvnProgramBuilderSetShaders);
NVN_PROC(nvnProgramInitializeFromBuilder);
NVN_PROC(nvnProgramInitialize);
NVN_PROC(nvnProgramFinalize);
NVN_PROC(nvnProgramSetDebugLabel);
NVN_PROC(nvnProgramSetShaders);
NVN_PROC(nvnProgramSetShadersExt);
NVN_PROC(nvnProgramSetSubroutineLinkage);
NVN_PROC(nvnProgramSetSampleShading);

// See keep_nvn2_code: the game wrote [address, address + size) for the GPU (nvnMemoryPoolFlushMappedRange,
// nvnBufferFlushMappedRange, nn::os::FlushDataCache: note_cpu_flush).
void nvn::nvn2_code_flushed(uint64_t address, uint64_t size) { nvn2_code_flushed_here(address, size); }
