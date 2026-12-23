#include "loader/probe.h"
#include "nnsdk/ini.h"
#include "loader/imports.h"

#include <pthread.h>
#include <time.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

extern "C" void nier_probe_slow();

namespace probe {
namespace {

struct Probe {
    void (*hook)(const uint64_t* regs) = nullptr;  // a built-in hook: called every time, nothing logged
    uint64_t offset;  // en main
    uint32_t limit;
    std::atomic<uint32_t> hits{0};
    int cond_reg = -1;        // "xN=V" after the count: only hits where xN == V are logged (and counted)
    uint64_t cond_value = 0;
};

Probe g_probes[64];
uint32_t g_count = 0;
uint64_t g_base = 0, g_size = 0;  // main, para dar x8 como offset

// Instrucciones que dependen del pc: en el stub harían otra cosa.
bool pc_relative(uint32_t insn) {
    return (insn & 0x1F000000) == 0x10000000 ||  // adr, adrp
           (insn & 0x7C000000) == 0x14000000 ||  // b, bl
           (insn & 0xFF000010) == 0x54000000 ||  // b.cond
           (insn & 0x7E000000) == 0x34000000 ||  // cbz, cbnz
           (insn & 0x7E000000) == 0x36000000 ||  // tbz, tbnz
           (insn & 0x3B000000) == 0x18000000 ||  // ldr (literal)
           (insn & 0xFFFFFFE0) == 0xD53BD040;    // mrs tpidr_el0: ya lo reescribe tls.cpp
}

uint32_t branch(const void* from, const void* to, uint32_t opcode) {
    const intptr_t delta = (reinterpret_cast<intptr_t>(to) - reinterpret_cast<intptr_t>(from)) / 4;
    return opcode | (static_cast<uint32_t>(delta) & 0x3FFFFFF);
}

}  // namespace

// Lo llama nier_probe_slow (probe_slow.S) con todo guardado. regs: x0..x15, x18, y luego x19..x28; stub: lo que
// guardó el stub (x16, x17, x30 del juego).
extern "C" void nier_on_probe(uint64_t id, const uint64_t* regs, const uint64_t* stub) {
    if (id >= g_count) return;
    Probe& p = g_probes[id];
    if (p.hook) {
        p.hook(regs);
        return;
    }
    if (p.cond_reg >= 0) {
        // regs: x0..x15, x18, then x19..x28 (x16, x17 aren't there: not allowed in a condition)
        const int r = p.cond_reg;
        const uint64_t v = r <= 15 ? regs[r] : r == 18 ? regs[16] : regs[17 + (r - 19)];
        if (v != p.cond_value) return;
    }
    const uint32_t n = p.hits++;
    if (n >= p.limit) return;
    char name[32] = "?";
    pthread_getname_np(pthread_self(), name, sizeof name);
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const double ms = ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
    const uint64_t* hi = regs + 17;  // x19..
    printf("[sonda] %.1f ms main+%#lx #%u '%s' x0=%#lx x1=%#lx x2=%#lx x3=%#lx x4=%#lx x5=%#lx x6=%#lx x7=%#lx "
           "x19=%#lx x20=%#lx x21=%#lx x22=%#lx x23=%#lx x24=%#lx lr=%#lx\n",
           ms, p.offset, n, name, regs[0], regs[1], regs[2], regs[3], regs[4], regs[5], regs[6], regs[7], hi[0], hi[1],
           hi[2], hi[3], hi[4], hi[5], stub[2]);
    const uint64_t x8 = regs[8];
    printf("[sonda]   x8=%#lx%s%#lx\n", x8, x8 >= g_base && x8 < g_base + g_size ? " main+" : " ",
           x8 >= g_base && x8 < g_base + g_size ? x8 - g_base : 0);
    if (n + 1 == p.limit) printf("[sonda] main+%#lx: más llamadas, ya no las registro\n", p.offset);
}

bool install(Module& mod, std::string& err) {
    g_base = reinterpret_cast<uint64_t>(mod.base), g_size = mod.size;
    const char* data = getenv("NIER_DATA");
    // From mhs3.ini (sondas = main+0x525ee4 5 x23=0, main+0x7080858 5 x0=0: probes separated by commas; Settings →
    // Debug → Code probes writes it), or else from <data>/sondas, one per line.
    std::string list;
    {
        const auto values = nnsdk::ini::read();
        if (auto it = values.find("sondas"); it != values.end()) {
            list = it->second;
            for (char& c : list)
                if (c == ',') c = '\n';
        } else {
            std::ifstream file(std::string(data ? data : ".") + "/sondas");
            list.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        }
    }
    // MH Stories 3 (0.26x): with nothing set, the three functions that build index strips like the GUI's (a base index
    // and the 0xffff restart: main+0x766090, main+0x6d6aef4, main+0x39ce40; one instruction past their pacibsp), 20 each.
    // <data>/sin_sondas_gui: none.
    if (list.find("main+") == std::string::npos && nnsdk::ini::on("sondas_gui"))  // 0.26z12: off unless sondas_gui
        // 0.26y: main+0x766090 runs (GameThread and JobThread(High), from main+0x765840); it takes its vertex and index
        // space from the allocator at *(main+0xc03acf8): +0x18 vertex base, +0x20 capacity, +0x28 used (CAS), +0x30 index
        // base, +0x38 / +0x40 the same; on overflow it sets bit 2 of +0xb and writes nothing (main+0x76675c, main+0x766774,
        // then main+0x766788). Probes: the allocator as read (x8), both overflows and the give-up.
        list = "main+0x7661b4 6\nmain+0x7661f4 6\nmain+0x76675c 10\nmain+0x766774 10\nmain+0x766788 10\nmain+0x766248 6\n";
    // Al final del área de parches; los stubs de TLS van desde el principio (tls.cpp comprueba que no lleguen).
    uint8_t* area = mod.patch_area + Module::kPatchAreaSize - Module::kProbeAreaSize;
    auto* veneer = reinterpret_cast<uint32_t*>(area);
    veneer[0] = 0x58000051;  // ldr x17, =nier_probe_slow
    veneer[1] = 0xD61F0220;  // br x17
    const uint64_t slow = reinterpret_cast<uint64_t>(&nier_probe_slow);
    memcpy(&veneer[2], &slow, sizeof slow);
    auto* text = mod.base + mod.seg_off[0];
    // Built-in hooks (0.26z12), each only if its instruction is the expected one:
    // MH Stories 3, main+0x47ec28 "str wzr, [x25, #0x28]": the GUI allocator (x25) about to be emptied for a new frame,
    // the moment its staging holds a whole frame (nvnshim::mhs3_gui_frame_reset, queue.cpp). <data>/sin_gancho_gui: none.
    struct Builtin {
        uint64_t offset;
        uint32_t insn;
        void (*fn)(const uint64_t*);
    };
    // (in libnnsdk, queue.cpp: looked up by name, the loader doesn't link it)
    const auto gui_reset = reinterpret_cast<void (*)(const uint64_t*)>(nnsdk_symbol("mhs3_gui_frame_reset"));
    // 0.26z14: the three copies of an element's 288 bytes of constants into its draw record (the GUI's ubo0), at their
    // "mov w2, #0x120" right before the memcpy (x0 the record, x1 the element's constants in the staging):
    // mhs3_gui_constants_copy may point x1 at the kept frame's bytes (the hook's registers are restored from what it
    // leaves in them).
    const auto gui_constants = reinterpret_cast<void (*)(const uint64_t*)>(nnsdk_symbol("mhs3_gui_constants_copy"));
    // 0.26z18: right after the game's two memcpys of each GUI batch into the GPU buffers (main+0x480534 "ldr w8, [x22]",
    // main+0x480568 "ldr w8, [x19, #0x30]"): where it writes (nvnshim::mhs3_gui_ring_indices / _vertices, queue.cpp)
    const auto ring_i = reinterpret_cast<void (*)(const uint64_t*)>(nnsdk_symbol("mhs3_gui_ring_indices"));
    const auto ring_v = reinterpret_cast<void (*)(const uint64_t*)>(nnsdk_symbol("mhs3_gui_ring_vertices"));
    const Builtin builtins[] = {{0x480534, 0xB94002C8, ring_i},
                                {0x480568, 0xB9403268, ring_v},
                                {0x47ec28, 0xB9002B3F, gui_reset},
                                {0x4f3690, 0x52802402, gui_constants},
                                {0x4f4e14, 0x52802402, gui_constants},
                                {0x4f55e0, 0x52802402, gui_constants}};
    for (const Builtin& b : builtins) {
        if (!b.fn || nnsdk::ini::on("sin_gancho_gui") || b.offset >= mod.seg_size[0] || g_count >= 64) continue;
        auto* site = reinterpret_cast<uint32_t*>(text + b.offset);
        if (*site != b.insn) continue;
        auto* stub = reinterpret_cast<uint32_t*>(area + 16 + g_count * 32);
        const uint32_t id = g_count;
        stub[0] = 0xA9BE47F0;
        stub[1] = 0xF9000BFE;
        stub[2] = 0xD2800010 | id << 5;
        stub[3] = branch(&stub[3], veneer, 0x94000000);
        stub[4] = 0xF9400BFE;
        stub[5] = 0xA8C247F0;
        stub[6] = *site;
        stub[7] = branch(&stub[7], site + 1, 0x14000000);
        g_probes[id].hook = b.fn;
        g_probes[id].offset = b.offset;
        *site = branch(site, stub, 0x14000000);
        printf("[sonda] gancho en main+%#lx\n", static_cast<unsigned long>(b.offset));
        g_count++;
    }
    if (list.find("main+") == std::string::npos) {
        printf("[sonda] ninguna\n");
        return true;
    }
    std::istringstream in(list);
    std::string line;
    while (std::getline(in, line) && g_count < 64) {
        line.erase(0, line.find_first_not_of(" \t"));
        uint64_t offset = 0;
        unsigned limit = 40;
        int cond_reg = -1;
        unsigned long long cond_value = 0;
        const int fields = sscanf(line.c_str(), "main+%lx %u x%d=%llx", &offset, &limit, &cond_reg, &cond_value);
        if (fields < 1) continue;
        if (fields < 4 || cond_reg < 0 || cond_reg > 28 || cond_reg == 16 || cond_reg == 17) cond_reg = -1;
        if (offset % 4 || offset >= mod.seg_size[0]) {
            printf("[sonda] main+%#lx no está en el text\n", offset);
            continue;
        }
        auto* site = reinterpret_cast<uint32_t*>(text + offset);
        if (pc_relative(*site)) {
            printf("[sonda] main+%#lx: la instrucción %08x depende del pc, pon la sonda en otra\n", offset, *site);
            continue;
        }
        auto* stub = reinterpret_cast<uint32_t*>(area + 16 + g_count * 32);
        const uint32_t id = g_count;
        stub[0] = 0xA9BE47F0;                             // stp x16, x17, [sp, #-32]!
        stub[1] = 0xF9000BFE;                             // str x30, [sp, #16]
        stub[2] = 0xD2800010 | id << 5;                   // movz x16, #id
        stub[3] = branch(&stub[3], veneer, 0x94000000);   // bl veneer
        stub[4] = 0xF9400BFE;                             // ldr x30, [sp, #16]
        stub[5] = 0xA8C247F0;                             // ldp x16, x17, [sp], #32
        stub[6] = *site;                                  // la instrucción original
        stub[7] = branch(&stub[7], site + 1, 0x14000000);  // b de vuelta
        g_probes[id].offset = offset;
        g_probes[id].limit = limit;
        g_probes[id].cond_reg = cond_reg;
        g_probes[id].cond_value = cond_value;
        *site = branch(site, stub, 0x14000000);
        if (cond_reg >= 0)
            printf("[sonda] puesta en main+%#lx (%u veces, solo con x%d = %#llx)\n", offset, limit, cond_reg, cond_value);
        else
            printf("[sonda] puesta en main+%#lx (%u veces)\n", offset, limit);
        g_count++;
    }
    (void)err;
    return true;
}

}  // namespace probe
