// Unreal's own quality settings, written into the game: mhs3.ini ue_calidad (1 balanced, 2 performance, 3 extreme),
// ue_resolucion (the 3D scene's render percentage, 25..100, over the preset's), ue_salida (the output size before the
// UI, a percent of the window) and ue_cvars ("name=value, ..." over all of them). The game draws less instead of the port shrinking what it draws: a lower r.ScreenPercentage renders the scene,
// its lighting and its post-processing at that size and upscales once at the end; the shadow, ambient occlusion,
// reflection, bloom and depth-of-field variables drop whole passes. Polar's Android port of this game measured its
// performance preset at about half the GPU time per frame (GPU busy ~89 ms -> 34-45 ms in the same scenes).
//
// Where the variables are: each TAutoConsoleVariable is a global in main; its static constructor registers the name with
// IConsoleManager and stores at +0x10 the pointer to the variable's value, the game thread's copy then the render
// thread's (four bytes each). A TAutoConsoleVariableRef is the game's own int, written in place. The offsets below are
// this update's (main build d6c415c3d1ff7149..., v262144), found once with Polar's dm/tools/ue_cvar.py (which matches
// that registration sequence in any Unreal 4/5 main); another build of main gets nothing written. The game sets some of
// these again at level loads and when its own options change, so a thread writes them back five times a second; reads
// and writes go through process_vm_readv/writev, so a variable not created yet only fails the read.
//
// Left out of the presets on purpose: r.RayTracing (the game's ray-tracing shaders have no translation),
// r.MipMapLODBias (its type isn't settled: float bits written into an int would be a huge bias) and r.TonemapperGamma
// (it changes the picture's gamma, not its cost). ue_cvars can still set any variable in the table.

#include <sys/uio.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "nnsdk/host.h"
#include "nnsdk/ini.h"
#include "nnsdk/runtime.h"

namespace {

enum class Kind { I32, F32 };

struct Variable {
    const char* name;
    uint64_t offset;  // in main
    bool ref;         // TAutoConsoleVariableRef: the value is at main+offset, one copy
    Kind kind;
    float lo, hi;
};

constexpr uint8_t kBuild[8] = {0xd6, 0xc4, 0x15, 0xc3, 0xd1, 0xff, 0x71, 0x49};

constexpr Variable kVariables[] = {
    {"r.ScreenPercentage", 0x7dfaa60, false, Kind::F32, 25.0f, 200.0f},
    {"r.DynamicRes.OperationMode", 0x85f8830, false, Kind::I32, 0.0f, 2.0f},
    {"r.DynamicRes.MinScreenPercentage", 0x85cab38, false, Kind::F32, 25.0f, 200.0f},
    {"r.DynamicRes.MaxScreenPercentage", 0x85cab50, false, Kind::F32, 25.0f, 200.0f},
    {"r.ShadowQuality", 0x7dfa9a0, false, Kind::I32, 0.0f, 5.0f},
    {"r.Shadow.MaxResolution", 0x7dfac40, false, Kind::I32, 0.0f, 4096.0f},
    {"r.Shadow.CSM.MaxCascades", 0x85623a8, false, Kind::I32, 0.0f, 8.0f},
    {"r.Shadow.DistanceScale", 0x7dfadf0, false, Kind::F32, 0.0f, 4.0f},
    {"r.AmbientOcclusionLevels", 0x84e0100, false, Kind::I32, 0.0f, 3.0f},
    {"r.BloomQuality", 0x7dfa940, false, Kind::I32, 0.0f, 5.0f},
    {"r.DepthOfFieldQuality", 0x7dfaa48, false, Kind::I32, 0.0f, 4.0f},
    {"r.MotionBlurQuality", 0x7dfa9b8, false, Kind::I32, 0.0f, 4.0f},
    {"r.Fog", 0x8500178, false, Kind::I32, 0.0f, 1.0f},
    {"r.ViewDistanceScale", 0x7dfad00, false, Kind::F32, 0.1f, 4.0f},
    {"foliage.LODDistanceScale", 0x85d0c10, false, Kind::F32, 0.1f, 4.0f},
    {"r.StaticMeshLODDistanceScale", 0x8563218, false, Kind::F32, 0.1f, 4.0f},
    {"r.SecondaryScreenPercentage.GameViewport", 0x85cd170, false, Kind::F32, 25.0f, 200.0f},
    {"r.Upscale.Quality", 0x8555ef0, false, Kind::I32, 0.0f, 6.0f},
    {"r.PostProcessAAQuality", 0x7dfa9d0, false, Kind::I32, 0.0f, 6.0f},
    {"r.LensFlareQuality", 0x854c518, false, Kind::I32, 0.0f, 6.0f},
    {"r.FastBlurThreshold", 0x8555f38, false, Kind::F32, 0.0f, 10.0f},
    {"r.EyeAdaptationQuality", 0x7dfadd8, false, Kind::I32, 0.0f, 6.0f},
    {"r.SceneColorFringeQuality", 0x7dfa958, false, Kind::I32, 0.0f, 6.0f},
    {"r.Tonemapper.Quality", 0x85f0c60, false, Kind::I32, 0.0f, 6.0f},
    {"r.TonemapperGamma", 0x8555e48, false, Kind::F32, 0.1f, 5.0f},
    {"r.Tonemapper.GrainQuantization", 0x7dfae20, false, Kind::F32, 0.0f, 1.0f},
    {"r.AmbientOcclusionRadiusScale", 0x7dfa970, false, Kind::F32, 0.0f, 4.0f},
    {"r.SSR.Quality", 0x8564380, false, Kind::I32, 0.0f, 6.0f},
    {"r.SSS.Scale", 0x8555cb0, false, Kind::F32, 0.0f, 4.0f},
    {"r.SSS.SampleSet", 0x8555d10, false, Kind::I32, 0.0f, 6.0f},
    {"r.SSS.Filter", 0x8555cf8, false, Kind::I32, 0.0f, 6.0f},
    {"r.SeparateTranslucency", 0x85f0cf0, false, Kind::I32, 0.0f, 1.0f},
    {"r.RefractionQuality", 0x8562300, false, Kind::I32, 0.0f, 6.0f},
    {"r.ReflectionEnvironment", 0x855c620, false, Kind::I32, 0.0f, 6.0f},
    {"r.DoTiledReflections", 0x855c638, false, Kind::I32, 0.0f, 1.0f},
    {"r.Water.SingleLayer.Reflection", 0x857cf18, false, Kind::I32, 0.0f, 1.0f},
    {"r.LightFunctionQuality", 0x7dfadc0, false, Kind::I32, 0.0f, 6.0f},
    {"r.ParticleLightQuality", 0x85e7628, false, Kind::I32, 0.0f, 6.0f},
    {"r.EmitterSpawnRateScale", 0x7dfaf10, false, Kind::F32, 0.0f, 5.0f},
    {"r.DetailMode", 0x7dfae38, false, Kind::I32, 0.0f, 6.0f},
    {"r.MaxAnisotropy", 0x7dfac28, false, Kind::I32, 0.0f, 16.0f},
    {"r.MipMapLODBias", 0x85f6e38, false, Kind::F32, -2.0f, 8.0f},
    {"r.Streaming.MipBias", 0x85f6678, false, Kind::F32, -2.0f, 8.0f},
    {"r.Streaming.Boost", 0x85f6558, false, Kind::F32, 0.0f, 5.0f},
    {"r.Shadow.MaxCSMResolution", 0x7dfac58, false, Kind::I32, 0.0f, 4096.0f},
    {"r.Shadow.CSM.TransitionScale", 0x7dfac70, false, Kind::F32, 0.0f, 1.0f},
    {"r.Shadow.FadeExponent", 0x85725d8, false, Kind::F32, 0.0f, 10.0f},
    {"r.Shadow.PreshadowExpand", 0x8572620, false, Kind::F32, 0.0f, 4.0f},
    {"r.Shadow.Preshadows", 0x85725a8, false, Kind::I32, 0.0f, 1.0f},
    {"r.Shadow.SpotLightTransitionScale", 0x85724e8, false, Kind::F32, 0.0f, 1.0f},
    {"r.Shadow.SpotLightDepthBias", 0x85724b8, false, Kind::F32, 0.0f, 2.0f},
    {"r.Shadow.TexelsPerPixel", 0x8572650, false, Kind::F32, 0.0f, 4.0f},
    {"r.Shadow.PerObject", 0x85725c0, false, Kind::I32, 0.0f, 1.0f},
    {"r.Shadow.PerObjectCastDistanceRadiusScale", 0x85c5c18, false, Kind::F32, 0.0f, 4.0f},
    {"r.ParallelShadows", 0x8572338, false, Kind::I32, 0.0f, 1.0f},
    {"r.ContactShadows", 0x7dfaac0, false, Kind::I32, 0.0f, 1.0f},
    {"r.CompileShadersForDevelopment", 0x7dfacb8, false, Kind::I32, 0.0f, 1.0f},
    {"r.UniformBufferPooling", 0x7dfa778, false, Kind::I32, 0.0f, 1.0f},
    {"r.RayTracing", 0x84ecf78, false, Kind::I32, 0.0f, 2.0f},
    {"r.AllowStaticLighting", 0x7dfaaf0, false, Kind::I32, 0.0f, 1.0f},
    {"fx.MaxNiagaraGPUParticlesSpawnPerFrame", 0x78d00cc, true, Kind::I32, 0.0f, 1000000.0f},
    {"fx.NiagaraAllowGPUParticles", 0x78d0010, true, Kind::I32, 0.0f, 1.0f},
    {"fx.NiagaraAllowComputeShaders", 0x78d000c, true, Kind::I32, 0.0f, 1.0f},
};

struct Setting {
    const Variable* var;
    uint32_t bits;
    int logged = 0;
};

const Variable* find(const std::string& name) {
    for (const Variable& v : kVariables)
        if (name == v.name) return &v;
    return nullptr;
}

void set(std::vector<Setting>& out, const char* name, double value, const char* source) {
    const Variable* v = find(name);
    if (!v) {
        printf("[ue] %s: %s no es una variable conocida\n", source, name);
        return;
    }
    if (!(value >= v->lo && value <= v->hi)) {
        printf("[ue] %s: %s=%g fuera de [%g, %g]\n", source, name, value, v->lo, v->hi);
        return;
    }
    uint32_t bits;
    if (v->kind == Kind::I32) {
        const int32_t i = static_cast<int32_t>(std::lround(value));
        memcpy(&bits, &i, 4);
    } else {
        const float f = static_cast<float>(value);
        memcpy(&bits, &f, 4);
    }
    for (Setting& s : out)
        if (s.var == v) {
            s.bits = bits;
            return;
        }
    out.push_back({v, bits});
}

void preset(std::vector<Setting>& out, int level) {
    const char* src = level == 1 ? "ue_calidad=1" : level == 2 ? "ue_calidad=2" : "ue_calidad=3";
    auto s = [&](const char* name, double value) { set(out, name, value, src); };
    if (level == 1) {  // balanced: less heat, the look kept
        s("r.DynamicRes.OperationMode", 0);
        s("r.ScreenPercentage", 75);
        s("r.ShadowQuality", 2);
        s("r.Shadow.MaxResolution", 1024);
        s("r.Shadow.MaxCSMResolution", 1024);
        s("r.Shadow.CSM.MaxCascades", 2);
        s("r.AmbientOcclusionLevels", 0);
        s("r.DepthOfFieldQuality", 0);
        s("r.MotionBlurQuality", 0);
        s("r.LensFlareQuality", 0);
        s("r.SceneColorFringeQuality", 0);
    } else if (level == 2) {  // performance
        s("r.DynamicRes.OperationMode", 0);
        s("r.ScreenPercentage", 65);
        s("r.ShadowQuality", 1);
        s("r.Shadow.MaxResolution", 512);
        s("r.Shadow.MaxCSMResolution", 512);
        s("r.Shadow.CSM.MaxCascades", 1);
        s("r.Shadow.DistanceScale", 0.5);
        s("r.AmbientOcclusionLevels", 0);
        s("r.BloomQuality", 1);
        s("r.DepthOfFieldQuality", 0);
        s("r.MotionBlurQuality", 0);
        s("r.LensFlareQuality", 0);
        s("r.SceneColorFringeQuality", 0);
        s("r.SSR.Quality", 0);
        s("r.ViewDistanceScale", 0.6);
        s("foliage.LODDistanceScale", 0.5);
    } else {  // extreme: a PC "potato" Engine.ini's values (Polar's preset 3, checked against this main)
        s("r.DynamicRes.OperationMode", 0);
        s("r.ScreenPercentage", 50);
        s("r.SecondaryScreenPercentage.GameViewport", 83.33);
        s("r.Upscale.Quality", 0);
        s("r.ShadowQuality", 0);
        s("r.Shadow.MaxResolution", 0);
        s("r.Shadow.MaxCSMResolution", 0);
        s("r.Shadow.CSM.MaxCascades", 0);
        s("r.Shadow.CSM.TransitionScale", 0);
        s("r.Shadow.DistanceScale", 0);
        s("r.Shadow.FadeExponent", 1);
        s("r.Shadow.PreshadowExpand", 0);
        s("r.Shadow.Preshadows", 0);
        s("r.Shadow.SpotLightTransitionScale", 0);
        s("r.Shadow.SpotLightDepthBias", 0);
        s("r.Shadow.TexelsPerPixel", 0);
        s("r.Shadow.PerObject", 0);
        s("r.Shadow.PerObjectCastDistanceRadiusScale", 0);
        s("r.ParallelShadows", 0);
        s("r.ContactShadows", 0);
        s("r.PostProcessAAQuality", 0);
        s("r.LensFlareQuality", 0);
        s("r.BloomQuality", 0);
        s("r.MotionBlurQuality", 0);
        s("r.DepthOfFieldQuality", 0);
        s("r.FastBlurThreshold", 0);
        s("r.EyeAdaptationQuality", 0);
        s("r.SceneColorFringeQuality", 0);
        s("r.Tonemapper.Quality", 0);
        s("r.Tonemapper.GrainQuantization", 0);
        s("r.AmbientOcclusionLevels", 0);
        s("r.AmbientOcclusionRadiusScale", 0);
        s("r.SSR.Quality", 0);
        s("r.SSS.Scale", 0);
        s("r.SSS.SampleSet", 0);
        s("r.SSS.Filter", 0);
        s("r.SeparateTranslucency", 0);
        s("r.RefractionQuality", 0);
        s("r.ReflectionEnvironment", 0);
        s("r.DoTiledReflections", 0);
        s("r.Water.SingleLayer.Reflection", 0);
        s("r.LightFunctionQuality", 0);
        s("r.ParticleLightQuality", 0);
        s("r.EmitterSpawnRateScale", 0);
        s("r.Fog", 0);
        s("r.DetailMode", 0);
        s("r.ViewDistanceScale", 0.25);
        s("r.StaticMeshLODDistanceScale", 3);
        s("r.MaxAnisotropy", 0);
        s("foliage.LODDistanceScale", 0.25);
        s("r.Streaming.MipBias", 2);
        s("r.Streaming.Boost", 0.1);
        s("r.CompileShadersForDevelopment", 0);
        s("r.UniformBufferPooling", 1);
        s("fx.MaxNiagaraGPUParticlesSpawnPerFrame", 0);
        s("fx.NiagaraAllowGPUParticles", 0);
        s("fx.NiagaraAllowComputeShaders", 0);
    }
}

std::vector<Setting> settings_from(const nnsdk::ini::Values& values) {
    std::vector<Setting> out;
    auto get = [&](const char* key) -> std::string {
        const auto it = values.find(key);
        return it == values.end() ? std::string() : it->second;
    };
    const int level = atoi(get("ue_calidad").c_str());
    if (level >= 1 && level <= 3) preset(out, level);
    const int percent = atoi(get("ue_resolucion").c_str());
    if (percent >= 25 && percent <= 100) {
        set(out, "r.DynamicRes.OperationMode", 0, "ue_resolucion");
        set(out, "r.ScreenPercentage", percent, "ue_resolucion");
    }
    // ue_salida: the size the scene is upscaled to before the UI (r.SecondaryScreenPercentage.GameViewport, a percent of
    // the window: 83 is 900p of 1080p, 67 720p, 50 540p). The temporal AA's output and the post-processing after it run at
    // that size; the UI is drawn at the window's. 100: the window's, over a preset that lowered it.
    const int output = atoi(get("ue_salida").c_str());
    if (output >= 25 && output <= 100)
        set(out, "r.SecondaryScreenPercentage.GameViewport", output == 83 ? 83.33 : output == 67 ? 66.67 : output, "ue_salida");
    const std::string list = get("ue_cvars");  // name=value, name=value (',' or ';')
    size_t p = 0;
    while (p < list.size()) {
        size_t end = list.find_first_of(",;", p);
        if (end == std::string::npos) end = list.size();
        const std::string item = nnsdk::ini::trim(list.substr(p, end - p));
        const size_t eq = item.find('=');
        if (eq != std::string::npos) {
            const std::string name = nnsdk::ini::trim(item.substr(0, eq));
            const std::string value = nnsdk::ini::trim(item.substr(eq + 1));
            char* stop = nullptr;
            const double v = strtod(value.c_str(), &stop);
            if (stop != value.c_str()) set(out, name.c_str(), v, "ue_cvars");
        }
        p = end + 1;
    }
    return out;
}

bool read_mem(uint64_t address, void* out, size_t n) {
    iovec local{out, n}, remote{reinterpret_cast<void*>(address), n};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}

bool write_mem(uint64_t address, const void* in, size_t n) {
    iovec local{const_cast<void*>(in), n}, remote{reinterpret_cast<void*>(address), n};
    return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}

// The game's own value of each variable, from before the first write here (game thread copy, render thread copy), so a
// variable dropped from the settings (the extreme preset's 40 that the others don't set) gets it back.
struct Original {
    uint32_t bits[2];
    bool have[2];
};
std::unordered_map<const Variable*, Original> g_originals;

// Where a variable's copies are (1 for a ref, 2 for a console variable), 0 if not created yet.
int variable_copies(uint64_t main, const Variable* v, uint64_t* value) {
    if (v->ref) {
        *value = main + v->offset;
        return 1;
    }
    if (!read_mem(main + v->offset + 0x10, value, 8) || !*value) return 0;
    return 2;
}

void restore(uint64_t main, const Variable* v) {
    const auto it = g_originals.find(v);
    if (it == g_originals.end()) return;
    uint64_t value = 0;
    const int copies = variable_copies(main, v, &value);
    for (int c = 0; c < copies; c++)
        if (it->second.have[c]) write_mem(value + 4ull * c, &it->second.bits[c], 4);
    printf("[ue] %s: vuelve el valor del juego\n", v->name);
    g_originals.erase(it);
}

void apply(uint64_t main, std::vector<Setting>& settings) {
    for (Setting& s : settings) {
        uint64_t value = 0;
        int copies = 1;
        if (s.var->ref) {
            value = main + s.var->offset;
        } else {
            if (!read_mem(main + s.var->offset + 0x10, &value, 8) || !value) continue;  // not created yet
            copies = 2;                                                                // game thread, render thread
        }
        for (int c = 0; c < copies; c++) {
            const uint64_t at = value + 4ull * c;
            uint32_t now = 0;
            if (!read_mem(at, &now, 4) || now == s.bits) continue;
            Original& o = g_originals[s.var];  // the game's value, the first time only
            if (!o.have[c]) o.bits[c] = now, o.have[c] = true;
            if (!write_mem(at, &s.bits, 4)) continue;
            if (s.logged < 4) {
                s.logged++;
                float nf, wf;
                int32_t ni, wi;
                memcpy(&nf, &now, 4), memcpy(&wf, &s.bits, 4), memcpy(&ni, &now, 4), memcpy(&wi, &s.bits, 4);
                if (s.var->kind == Kind::F32)
                    printf("[ue] %s (%s) %g -> %g\n", s.var->name, s.var->ref ? "ref" : c ? "render" : "juego", nf, wf);
                else
                    printf("[ue] %s (%s) %d -> %d\n", s.var->name, s.var->ref ? "ref" : c ? "render" : "juego", ni, wi);
            }
        }
    }
}

void cvar_thread() {
    const NnsdkHost& h = nnsdk::host();
    if (!h.main_base || memcmp(h.main_build_id, kBuild, sizeof kBuild) != 0) {
        printf("[ue] main no es el de la actualización v262144 (d6c415c3...): sin ajustes de calidad de Unreal\n");
        return;
    }
    const uint64_t main = reinterpret_cast<uint64_t>(h.main_base);
    long long seen = -1;
    std::vector<Setting> settings;
    for (;;) {
        const long long stamp = nnsdk::ini::stamp();
        if (stamp != seen) {
            seen = stamp;
            // A variable dropped from the settings gets the game's own value back (from before the first write here).
            std::vector<Setting> next = settings_from(nnsdk::ini::read());
            for (const Setting& old : settings) {
                bool kept = false;
                for (const Setting& s : next) kept = kept || s.var == old.var;
                if (!kept) restore(main, old.var);
            }
            settings = std::move(next);
            if (!settings.empty()) printf("[ue] %zu variables de Unreal fijadas\n", settings.size());
        }
        if (!settings.empty()) apply(main, settings);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

}  // namespace

namespace nnsdk {
void start_ue_cvars() {
    static std::once_flag once;
    std::call_once(once, [] { std::thread(cvar_thread).detach(); });
}
}  // namespace nnsdk
