#include "nnsdk/ini.h"
#include "loader/run.h"

#include <dlfcn.h>
#include <vector>
#include <sys/syscall.h>
#include <dirent.h>
#include <sys/mman.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#include <string>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>

#include "loader/crash.h"
#include "loader/imports.h"
#include "loader/nso.h"
#include "loader/probe.h"
#include "loader/tls.h"
#include "nnsdk/host.h"

// Después de nso.h: <link.h> define STB_WEAK y STT_OBJECT como macros.
#include <link.h>

namespace {

Module g_main, g_sdk;
// Bibliotecas del juego en su ExeFS (subsdkN) que se cargan tal cual: Catherine: Full Body trae en subsdk0 glslc, el
// compilador de shaders de NVIDIA. Las del SDK que el runtime ya sustituye (multimedia: movie::) no se cargan.
std::vector<Module*> g_subsdks;
std::atomic<bool> g_done{false};

[[noreturn]] void die(const std::string& msg) {
    fprintf(stdout, "error: %s\n", msg.c_str());
    fflush(stdout);
    exit(1);
}

// What the runtime takes from main.npdm: META +0x14 the system resource size, +0x1C MainThreadStackSize, and from its
// ACI0 (at META +0x70) the program ID (+0x10). All 0 when the file isn't there or isn't one.
struct NpdmInfo {
    uint32_t stack = 0, system_resource = 0;
    uint64_t program_id = 0;
};
NpdmInfo read_npdm(const std::string& path) {
    NpdmInfo info;
    std::ifstream f(path, std::ios::binary);
    std::vector<char> buf((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (buf.size() < 0x80 || memcmp(buf.data(), "META", 4) != 0) return info;
    memcpy(&info.system_resource, buf.data() + 0x14, 4);
    memcpy(&info.stack, buf.data() + 0x1C, 4);
    uint32_t aci = 0;
    memcpy(&aci, buf.data() + 0x70, 4);
    if (aci + 0x18 <= buf.size() && memcmp(buf.data() + aci, "ACI0", 4) == 0) memcpy(&info.program_id, buf.data() + aci + 0x10, 8);
    return info;
}

// The application pool the console gives the game: a Switch 2 game (program ID 04…) gets about 9 GB of its 12, a
// Switch game the 3285 MB of a 4 GB console. mhs3.ini app_pool_mb (1024 .. 16384) sets another.
size_t app_pool_size(uint64_t program_id) {
    const nnsdk::ini::Values values = nnsdk::ini::read();
    if (auto it = values.find("app_pool_mb"); it != values.end()) {
        const long mb = atol(it->second.c_str());
        if (mb >= 1024 && mb <= 16384) return static_cast<size_t>(mb) << 20;
    }
    return (program_id >> 56) == 0x04 ? size_t{9} << 30 : size_t{0xCD500000};
}

template <typename Fn>
Fn game_fn(const Module& m, const char* name) {
    const ElfSym* s = m.find_export(name);
    return s ? reinterpret_cast<Fn>(m.addr(s->value)) : nullptr;
}

// Orden de arranque del SDK: nninitStartup (monta el heap) antes de los constructores, luego nnMain.
// Al empezar cada hilo del juego (el principal y los de nn::os).
void game_thread_start() {
    install_thread_altstack();
    tls::thread_start();
}

void* game_thread(void*) {
    game_thread_start();
    using VoidFn = void (*)();
    if (auto startup = game_fn<VoidFn>(g_main, "nninitStartup")) {
        printf("→ nninitStartup\n");
        startup();
    }
    // PROBE (MH Stories 3, main build A95373DF): who reads and writes the vector at main+0xbd4c0c8 in its first 20 s. A
    // static registration list (main+0x6a74a18 appends to it) whose data pointer holds garbage (0x735f486341) by the
    // time it grows, and its delete crashes (main+0x23f00). <data>/probe = "<main offset in hex> <bytes>" probes another
    // range instead; <data>/no_probe, none.
    {
        static const uint8_t kMhs3Build[4] = {0xa9, 0x53, 0x73, 0xdf};
        const char* data = getenv("NIER_DATA");
        const std::string dir = data ? data : ".";
        uint64_t offset = 0, bytes = 0;
        if (FILE* f = fopen((dir + "/probe").c_str(), "r")) {
            unsigned long long o = 0, n = 0;
            if (fscanf(f, "%llx %llu", &o, &n) == 2) offset = o, bytes = n;
            fclose(f);
        } else if (memcmp(g_main.build_id, kMhs3Build, sizeof kMhs3Build) == 0) {
            offset = 0xbd4c0c8, bytes = 16;
        }
        if (offset && bytes && access((dir + "/no_probe").c_str(), F_OK) != 0)
            watch_reads(reinterpret_cast<uint64_t>(g_main.base) + offset,
                        reinterpret_cast<uint64_t>(g_main.base) + offset + bytes, "main_probe", 20);
    }
    if (g_main.init) {
        // El DT_INIT del crt0 de Nintendo recorre él mismo el .init_array
        // (cuando __nnmusl_init_dso devuelve 0): no hay que correrlo otra vez.
        printf("→ DT_INIT (constructores)\n");
        reinterpret_cast<VoidFn>(g_main.addr(g_main.init))();
    } else {
        auto* ctors = reinterpret_cast<uint64_t*>(g_main.addr(g_main.init_array));
        size_t count = g_main.init_array_size / sizeof(uint64_t);
        printf("→ %zu constructores\n", count);
        for (size_t k = 0; k < count; k++)
            if (ctors[k] && ctors[k] != ~uint64_t{0}) reinterpret_cast<VoidFn>(ctors[k])();
    }
    for (Module* mod : g_subsdks) {
        printf("→ constructores de %s\n", mod->name.c_str());
        if (mod->init) {
            reinterpret_cast<VoidFn>(mod->addr(mod->init))();
        } else {
            auto* ctors = reinterpret_cast<uint64_t*>(mod->addr(mod->init_array));
            for (size_t k = 0; mod->init_array && k < mod->init_array_size / sizeof(uint64_t); k++)
                if (ctors[k] && ctors[k] != ~uint64_t{0}) reinterpret_cast<VoidFn>(ctors[k])();
        }
    }
    printf("→ nnMain\n");
    game_fn<VoidFn>(g_main, "nnMain")();
    printf("nnMain volvió\n");
    g_done = true;
    return nullptr;
}

uint32_t branch_to(const void* from, const void* to, uint32_t opcode) {
    const intptr_t delta = (reinterpret_cast<intptr_t>(to) - reinterpret_cast<intptr_t>(from)) / 4;
    return opcode | (static_cast<uint32_t>(delta) & 0x3FFFFFF);
}


// nn::ro::LoadModule: los NRO de la RomFS (AmplifyTextureNative en Disco Elysium). Sus imports van primero a main
// (el plugin llama a funciones del juego y de su libc) y si no, al runtime como los de main.
void* load_nro_module(const void* image, size_t size) {
    static int count = 0;
    auto* mod = new Module;
    std::string err;
    auto resolve = [](const ElfSym& s) -> uint64_t {
        if (const ElfSym* e = g_main.find_export(s.name)) return g_main.addr(e->value);
        return resolve_import(s, g_sdk.base ? &g_sdk : nullptr);
    };
    if (!load_nro(image, size, "nro" + std::to_string(count++), *mod, err) || !relocate(*mod, resolve, err) ||
        !tls::patch(*mod, err) || !protect(*mod, err)) {
        printf("[ro] %s\n", err.c_str());
        delete mod;
        return nullptr;
    }
    register_module(mod);
    printf("[ro] %s en %p (%.1f MB), %zu símbolos\n", mod->name.c_str(), mod->base, mod->size / 1048576.0,
           mod->symbols.size());
    using VoidFn = void (*)();
    if (mod->init) {
        reinterpret_cast<VoidFn>(mod->addr(mod->init))();
    } else {
        auto* ctors = reinterpret_cast<uint64_t*>(mod->addr(mod->init_array));
        for (size_t k = 0; mod->init_array && k < mod->init_array_size / sizeof(uint64_t); k++)
            if (ctors[k] && ctors[k] != ~uint64_t{0}) reinterpret_cast<VoidFn>(ctors[k])();
    }
    return mod;
}

uint64_t nro_symbol(const void* module, const char* name) {
    const auto* mod = static_cast<const Module*>(module);
    const ElfSym* s = mod ? mod->find_export(name) : nullptr;
    return s ? mod->addr(s->value) : 0;
}

}  // namespace

// libunwind (el de nuestra libc++abi, la que lanza y captura por el juego) busca las tablas de cada pc con
// dl_iterate_phdr. main no es un ELF cargado por bionic: se le añade a la lista con su text y su .eh_frame_hdr
// (la tabla de búsqueda binaria de sus ~360k FDE), o una excepción del juego no cruzaría sus propios frames.
// Oculta: solo la ve el libunwind enlazado en este mismo binario.
extern "C" __attribute__((visibility("hidden"))) int dl_iterate_phdr(int (*cb)(dl_phdr_info*, size_t, void*),
                                                                    void* data) {
    using Fn = int (*)(int (*)(dl_phdr_info*, size_t, void*), void*);
    static const Fn real = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "dl_iterate_phdr"));
    if (int r = real(cb, data)) return r;
    if (!g_main.base || !g_main.eh_frame_hdr) return 0;
    ElfW(Phdr) ph[2] = {};
    ph[0].p_type = PT_LOAD;
    ph[0].p_vaddr = g_main.seg_off[0];
    ph[0].p_memsz = g_main.seg_size[0];
    ph[1].p_type = PT_GNU_EH_FRAME;
    ph[1].p_vaddr = g_main.eh_frame_hdr;
    ph[1].p_memsz = g_main.eh_frame_hdr_end - g_main.eh_frame_hdr;
    dl_phdr_info info{};
    info.dlpi_addr = reinterpret_cast<ElfW(Addr)>(g_main.base);
    info.dlpi_name = "main";
    info.dlpi_phdr = ph;
    info.dlpi_phnum = 2;
    return cb(&info, sizeof info, data);
}

// Carga los subsdkN del ExeFS que no sean del SDK sustituido. Sus imports van al runtime como los de main; los de main
// buscan primero en sus exports (glslcCompile y compañía).
void load_subsdks(const std::string& exefs) {
    for (int n = 0; n < 10; n++) {
        const std::string path = exefs + "/subsdk" + std::to_string(n);
        if (access(path.c_str(), R_OK) != 0) continue;
        auto* mod = new Module;
        std::string err;
        if (!load_nso(path, *mod, err)) {
            printf("[subsdk] %s\n", err.c_str());
            delete mod;
            continue;
        }
        bool replaced = false, ngx = false;
        for (const ElfSym& sym : mod->symbols) {
            if (sym.defined() && sym.name.rfind("_ZN5movie", 0) == 0) replaced = true;
            if (sym.defined() && sym.name == "NVSDK_NGX_VULKAN_Init") ngx = true;
        }
        // NVIDIA NGX (DLSS through Vulkan: MH Stories 3's subsdk1): its API comes from the runtime (nnsdk/ngx.cpp),
        // which says DLSS isn't available. <data>/load_ngx: load it anyway.
        if (ngx && access((std::string(getenv("NIER_DATA") ? getenv("NIER_DATA") : ".") + "/load_ngx").c_str(), F_OK) != 0) {
            printf("[subsdk] %s es NVIDIA NGX (DLSS): no se carga, el runtime responde que no hay DLSS\n", mod->name.c_str());
            munmap(mod->patch_area, Module::kPatchAreaSize + mod->size);
            delete mod;
            continue;
        }
        if (replaced) {
            printf("[subsdk] %s es la biblioteca multimedia del SDK: la da el runtime\n", mod->name.c_str());
            munmap(mod->patch_area, Module::kPatchAreaSize + mod->size);
            delete mod;
            continue;
        }
        // Como el rtld de la consola: primero lo que exporta main (operator new/delete del juego), luego el runtime.
        auto resolve = [](const ElfSym& sym) -> uint64_t {
            if (const ElfSym* e = g_main.find_export(sym.name)) return g_main.addr(e->value);
            return resolve_import(sym, g_sdk.base ? &g_sdk : nullptr);
        };
        if (!relocate(*mod, resolve, err) || !tls::patch(*mod, err) || !protect(*mod, err)) die(err);
        register_module(mod);
        g_subsdks.push_back(mod);
        printf("[subsdk] %s en %p (%.1f MB), %zu símbolos\n", mod->name.c_str(), mod->base, mod->size / 1048576.0,
               mod->symbols.size());
    }
}

int nier_run(const RunConfig& cfg) {
    install_crash_handler();
    std::string err;
    if (!init_imports(cfg.nnsdk, err)) die(err);
    if (!load_nso(cfg.exefs + "/main", g_main, err)) die(err);
    bool have_sdk = load_nso(cfg.exefs + "/sdk", g_sdk, err);
    if (!have_sdk) printf("[aviso] sin sdk para las constantes: %s\n", err.c_str());
    register_module(&g_main);
    printf("main en %p (%.1f MB), %zu símbolos, %zu relocaciones\n", g_main.base, g_main.size / 1048576.0,
           g_main.symbols.size(), g_main.relocs.size());

    load_subsdks(cfg.exefs);
    auto resolve = [&](const ElfSym& s) -> uint64_t {
        for (const Module* mod : g_subsdks)
            if (const ElfSym* e = mod->find_export(s.name)) return mod->addr(e->value);
        return resolve_import(s, have_sdk ? &g_sdk : nullptr);
    };
    if (!relocate(g_main, resolve, err)) die(err);
    if (!probe::install(g_main, err) || !tls::patch(g_main, err) ||
        !protect(g_main, err))
        die(err);
    report_imports(cfg.list_stubs);

    NnsdkHost host{};
    host.game_malloc = game_fn<void* (*)(size_t)>(g_main, "malloc");
    host.game_free = game_fn<void (*)(void*)>(g_main, "free");
    host.game_new = game_fn<void* (*)(size_t)>(g_main, "_Znwm");
    host.game_delete = game_fn<void (*)(void*)>(g_main, "_ZdlPv");
    host.game_aligned_alloc = game_fn<void* (*)(size_t, size_t)>(g_main, "aligned_alloc");
    host.thread_start = game_thread_start;
    host.tls_template = tls::set_template;
    host.make_stub = make_named_stub;
    host.watch_writes = watch_writes;
    host.native_window = cfg.native_window;
    host.input = cfg.input;
    host.window_state = cfg.window_state;
    host.main_base = g_main.base;
    host.main_size = g_main.size;
    host.main_text_size = (size_t{g_main.seg_off[0]} + g_main.seg_size[0] + 0xFFF) & ~size_t{0xFFF};
    memcpy(host.main_build_id, g_main.build_id, sizeof host.main_build_id);
    const NpdmInfo npdm = read_npdm(cfg.exefs + "/main.npdm");
    host.program_id = npdm.program_id;
    host.system_resource_size = npdm.system_resource;
    host.app_pool_size = app_pool_size(npdm.program_id);
    host.program_size = g_main.size + g_sdk.size;
    for (const Module* mod : g_subsdks) host.program_size += mod->size;
    printf("programa %016llx (%s): pool de aplicación %zu MB, system resource %u KB, módulos %zu MB\n",
           static_cast<unsigned long long>(npdm.program_id), (npdm.program_id >> 56) == 0x04 ? "Switch 2" : "Switch",
           host.app_pool_size >> 20, npdm.system_resource >> 10, host.program_size >> 20);
    host.load_nro = load_nro_module;
    host.nro_symbol = nro_symbol;
    // Unreal Engine no exporta sus operator new/delete (son internos de main): van a su mismo allocator que el
    // malloc/free que sí exporta (FMemory), así que valen esos.
    if (!host.game_new) host.game_new = host.game_malloc;
    if (!host.game_delete) host.game_delete = host.game_free;
    if (!host.game_malloc || !host.game_free) die("main no exporta malloc/free");
    reinterpret_cast<void (*)(const NnsdkHost*)>(nnsdk_symbol("nnsdk_attach"))(&host);

    uint32_t stack = std::max<uint32_t>(npdm.stack, 1 << 20);
    printf("hilo principal con %u KB de pila\n", stack / 1024);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack);
    pthread_t thread;
    if (pthread_create(&thread, &attr, game_thread, nullptr) != 0) die("pthread_create");

    // Watchdog: cada watchdog_seconds vuelca dónde está el hilo principal, sin pararlo. En la
    // segunda instantánea vuelca además todos los hilos del juego, uno detrás de otro.
    auto list_threads = reinterpret_cast<int (*)(pthread_t*, int)>(nnsdk_symbol("nnsdk_list_threads"));
    // DEPURACIÓN: con el fichero <datos>/hilos se vuelcan todos los hilos del juego en ese momento (p. ej. uno que
    // gasta un núcleo entero) y se borra el fichero.
    const char* data = getenv("NIER_DATA");
    const std::string threads_request = std::string(data ? data : ".") + "/hilos";
    for (int tenths = 1, snapshots = 0; !g_done; tenths++) {
        usleep(100'000);
        if (tenths % 10 == 0 && list_threads && access(threads_request.c_str(), F_OK) == 0) {
            unlink(threads_request.c_str());
            // Todos los hilos del proceso, no solo los del juego: también los del runtime (NvnSubmit, NvnPresent, el
            // de audio…), que son los que hay que ver cuando el juego espera a la cola y la cola no avanza.
            std::vector<pid_t> tids;
            if (DIR* dir = opendir("/proc/self/task")) {
                while (dirent* e = readdir(dir))
                    if (const pid_t tid = atoi(e->d_name); tid > 0 && tid != gettid()) tids.push_back(tid);
                closedir(dir);
            }
            for (pid_t tid : tids) {
                usleep(30'000);
                syscall(SYS_tgkill, getpid(), tid, SIGUSR2);
            }
        }
        if (cfg.watchdog_seconds <= 0 || tenths % (cfg.watchdog_seconds * 10) != 0) continue;
        pthread_kill(thread, SIGUSR2);
        if (++snapshots != 2 || !list_threads) continue;
        pthread_t others[64];
        int n = list_threads(others, 64);
        for (int k = 0; k < n; k++) {
            usleep(50'000);
            pthread_kill(others[k], SIGUSR2);
        }
    }
    pthread_join(thread, nullptr);
    return 0;
}
