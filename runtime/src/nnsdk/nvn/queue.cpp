// nvnQueue* y nvnSync*. Enviar comandos los graba y envía a Vulkan al momento (executor.cpp), sin
// esperar a la GPU; un NVNsync recuerda el último envío al hacer FenceSync y esperar el sync es esperar
// a ese envío. Adquirir textura de la ventana es rotar.

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cstring>
#include <mutex>
#include <unordered_set>

#include <unistd.h>

#include "nnsdk/runtime.h"
#include "nnsdk/nvn/commands.h"
#include "nnsdk/nvn/flags.h"
#include "nnsdk/nvn/nvn.h"

namespace {
// 0.26z18: where the game's own copy of the GUI (main+0x480384) last wrote vertices and indices (mhs3_gui_ring_*)
std::atomic<uint64_t> g_ring_vdst{0}, g_ring_idst{0};

// NVNqueueBuilder: 64 bytes opacos (Xenoblade lo tiene en la pila de main+0x706e70, de sp+0x10 a sp+0x50); guardamos aquí
// lo que se pone, para los getters.
struct QueueBuilder {
    void* device;
    int flags;
    int command_memory, compute_memory, control_memory;
    int flush_threshold;
    int priority;  // NVNqueuePriority: LOW 0, NORMAL 1, HIGH 2
    void* queue_memory;
    size_t queue_memory_size;
};
static_assert(sizeof(QueueBuilder) <= 64);
constexpr int kQueuePriorityNormal = 1;

struct Queue {};

// NVNevent: un valor de 32 bits en un memory pool (pool + offset del builder) que escriben la CPU (nvnEventSignal) y la cola
// (SignalEvent) y por el que la cola puede esperar (WaitEvent).
struct Event {
    uint32_t* value = nullptr;
    void* pool = nullptr;
    int64_t offset = 0;
};
nvn::Objects<Event> g_events;
struct Sync {
    uint64_t submit = 0;  // envío que lo señala (0: señalado desde el principio)
    // solapar_frame: lo puso nvnWindowAcquireTexture ("textura libre"): basta con que el ejecutor haya reproducido el envío,
    // sin esperar a la GPU. Un FenceSync lo quita.
    bool replay_only = false;
};

// NVNsyncWaitResult.
constexpr int kSyncAlreadySignaled = 0, kSyncConditionSatisfied = 1, kSyncTimeoutExpired = 2;
constexpr int kWindowAcquireSuccess = 0;

nvn::Objects<Queue> g_queues;
nvn::Objects<Sync> g_syncs;

// DEPURACIÓN (<datos>/diag_syncs, en vivo): los primeros sucesos de la cola desde que se enciende (envíos, FenceSync,
// esperas de syncs, presentar y adquirir), con el hilo y el momento, para ver a qué espera el juego en cada frame.
std::atomic<int> g_diag_left{0};
bool diag_syncs() {
    static std::atomic<bool> was{false};
    const bool on = NVN_FLAG("diag_syncs");
    if (on != was.exchange(on, std::memory_order_relaxed) && on) g_diag_left.store(1200, std::memory_order_relaxed);
    return on && g_diag_left.fetch_sub(1, std::memory_order_relaxed) > 0;
}
double diag_ms() {
    static const auto t0 = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}
double ms_since(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

}  // namespace

extern "C" {

void nvnQueueBuilderSetDefaults(QueueBuilder* b) {
    memset(b, 0, sizeof *b);
    b->priority = kQueuePriorityNormal;
}
void nvnQueueBuilderSetDevice(QueueBuilder* b, void* device) { b->device = device; }
void nvnQueueBuilderSetFlags(QueueBuilder* b, int flags) { b->flags = flags; }
void nvnQueueBuilderSetCommandMemorySize(QueueBuilder* b, size_t size) { b->command_memory = size; }
void nvnQueueBuilderSetComputeMemorySize(QueueBuilder* b, size_t size) { b->compute_memory = size; }
void nvnQueueBuilderSetControlMemorySize(QueueBuilder* b, size_t size) { b->control_memory = size; }
// El umbral a partir del cual NVN manda solo lo grabado a la GPU: aquí cada SubmitCommands ya lo manda entero (execute).
void nvnQueueBuilderSetCommandFlushThreshold(QueueBuilder* b, size_t threshold) { b->flush_threshold = static_cast<int>(threshold); }
// Lo que necesita la cola en su memoria: en NVN, su memoria de comandos, de compute y de control, en páginas de 4 KB. La
// nuestra no la usa (lo grabado va en las listas), pero se pide lo mismo que pediría NVN para lo que dice el builder.
size_t nvnQueueBuilderGetQueueMemorySize(const QueueBuilder* b) {
    auto page = [](int size) { return (static_cast<size_t>(std::max(size, 0)) + 4095) & ~size_t{4095}; };
    return std::max<size_t>(page(b->command_memory) + page(b->compute_memory) + page(b->control_memory), 4096);
}
void nvnQueueBuilderSetQueueMemory(QueueBuilder* b, void* memory, size_t size) {
    b->queue_memory = memory;
    b->queue_memory_size = size;
}
void nvnQueueBuilderSetQueuePriority(QueueBuilder* b, int priority) { b->priority = priority; }
int nvnQueueBuilderGetQueuePriority(const QueueBuilder* b) { return b->priority; }
void* nvnQueueBuilderGetDevice(const QueueBuilder* b) { return b->device; }
int nvnQueueBuilderGetFlags(const QueueBuilder* b) { return b->flags; }
// Los tamaños: NVN_TRUE si el builder fija uno (si no, la cola usa el de por defecto y se devuelve 0).
nvn::Boolean nvnQueueBuilderGetCommandMemorySize(const QueueBuilder* b, int* size) {
    if (size) *size = b->command_memory;
    return b->command_memory != 0;
}
nvn::Boolean nvnQueueBuilderGetComputeMemorySize(const QueueBuilder* b, int* size) {
    if (size) *size = b->compute_memory;
    return b->compute_memory != 0;
}
nvn::Boolean nvnQueueBuilderGetControlMemorySize(const QueueBuilder* b, int* size) {
    if (size) *size = b->control_memory;
    return b->control_memory != 0;
}
nvn::Boolean nvnQueueBuilderGetCommandFlushThreshold(const QueueBuilder* b, int* threshold) {
    if (threshold) *threshold = b->flush_threshold;
    return b->flush_threshold != 0;
}
// La memoria que se le dio con SetQueueMemory.
void* nvnQueueBuilderGetMemory(const QueueBuilder* b) { return b->queue_memory; }
size_t nvnQueueBuilderGetMemorySize(const QueueBuilder* b) { return b->queue_memory_size; }

nvn::Boolean nvnQueueInitialize(void* queue, const QueueBuilder*) {
    g_queues.create(queue);
    return 1;
}
void nvnQueueFinalize(void* queue) { g_queues.destroy(queue); }

// MH Stories 3: the GUI writes its vertices and indices into CPU staging buffers (its allocator at *(main+0xc03acf8):
// vertices +0x18 base, +0x28 bytes used; indices +0x30, +0x40) and draws them from GPU buffers that mirror those offsets
// (a 1 MB vertex buffer, stride 20; a 256 KB index buffer), which on the console get the staging's bytes in a way this
// runtime does not reproduce (0.26o-0.26z: nothing ever writes them, so every GUI draw read 0xffff indices and zero
// vertices: no logos, no video, no menus). Until that path is found, the copy is made here, before each submission: the
// GPU buffers are learned from the GUI's own draws (the first index address that reads 0xffff and the 1 MB vertex buffer
// bound with it). <data>/sin_copia_gui: off.
//
// 0.26z4: that copy went into the GPU buffers at submission, but the replay runs later on its own thread, so the draws read
// whatever frame had been copied last: the GUI jumped around (pieces of one frame drawn with another's draws). Now the copy
// is made into the list (CommandList::gui_update, recorded before its first GUI draw by cmdbuf.cpp) and the replay writes it
// into the GPU buffers in its place in the order, as UpdateUniformBuffer. The submission-time copy only runs until the
// buffers are learned (and always with <data>/copia_gui_ciega, the 0.26z2 behaviour).
extern "C++" namespace nvn {
void gui_compare(const std::vector<const CommandList*>& lists);
}
namespace {
std::atomic<uint64_t> g_gui_vb{0}, g_gui_ib{0};
bool gui_blind() {
    static const bool blind = NVN_FLAG("copia_gui_ciega");
    return blind;
}
struct GuiStaging {
    const uint8_t* vbase = nullptr;
    const uint8_t* ibase = nullptr;
    size_t vn = 0, in = 0;
};
bool gui_staging(GuiStaging& g) {
    const uint64_t slot = reinterpret_cast<uint64_t>(nnsdk::host().main_base) + 0xc03acf8;
    const auto* alloc = *reinterpret_cast<const uint8_t* const*>(slot);
    if (!alloc) return false;
    g.vbase = *reinterpret_cast<const uint8_t* const*>(alloc + 0x18);
    g.ibase = *reinterpret_cast<const uint8_t* const*>(alloc + 0x30);
    const uint32_t vused = *reinterpret_cast<const uint32_t*>(alloc + 0x28), icap = *reinterpret_cast<const uint32_t*>(alloc + 0x38);
    const uint32_t iused = *reinterpret_cast<const uint32_t*>(alloc + 0x40), vcap = *reinterpret_cast<const uint32_t*>(alloc + 0x20);
    if (!g.vbase || !g.ibase || vused > vcap || iused > icap) return false;
    g.vn = std::min<size_t>(vused, 0x100000), g.in = std::min<size_t>(iused, 0x40000);
    return true;
}
// The lists' UpdateBuffer pairs (CommandList::gui_update) get this moment's staging: the frame these lists draw.
// 0.26z12: whole frames of the staging. The allocator is emptied at main+0x47ec28 (str wzr, [x25, #0x28]: the frame's
// GUI is all built by then) and a built-in hook there (loader/probe.cpp) keeps a copy of what it held: frame `epoch`,
// numbered by those resets. A list records the epoch it was recorded in (CommandList::gui_epoch, cmdbuf.cpp). At
// submission, if the allocator hasn't been emptied since, the staging is that frame's and is copied now; if it has, the
// staging is already being filled with the next frame's GUI (what still jumped with 0.26z11) and the copy kept at the
// first reset after the recording is the list's frame. <data>/gui_epoca_anterior: the copy kept at the reset before the
// recording instead (if the lists are recorded a frame late). <data>/sin_gancho_gui (at start): no copies, as 0.26z11.
uint8_t* gui_copy_buffer(size_t size);
struct GuiFrame {
    uint64_t epoch = 0;
    std::vector<uint8_t> v, i, c;  // vertices, indices, constants (+0x48)
};
std::mutex g_gui_frames_mutex;
GuiFrame g_gui_frames[4];
std::atomic<uint64_t> g_gui_epoch{0};
// DEPURACIÓN (<data>/captura_gui, 0.26z19): the game's own copies of the GUI batches (mhs3_gui_ring_*), per frame of the
// allocator (its resets), the last 4, for the capture (gui_ring_log): each one's header and bytes, to see offline where
// the draws' base vertices and index offsets point.
struct RingLog {
    uint64_t epoch = ~uint64_t{0};
    std::vector<uint8_t> b;
};
std::mutex g_ring_log_mutex;
RingLog g_ring_log[4];
void ring_note(uint32_t kind, uint64_t dest, uint64_t src, uint32_t size, const uint64_t* regs) {
    const uint64_t epoch = g_gui_epoch.load(std::memory_order_acquire);
    const uint64_t got = reinterpret_cast<uint64_t>(nnsdk::host().main_base) + 0x8c507b8;
    const auto* var = *reinterpret_cast<const uint64_t* const*>(got);
    const auto* S = var ? reinterpret_cast<const uint8_t*>(*var) : nullptr;
    uint64_t head[16] = {};
    head[0] = kind | uint64_t{size} << 32;
    head[1] = dest, head[2] = src;
    if (S)
        for (int k = 0; k < 7; k++) head[3 + k] = *reinterpret_cast<const uint64_t*>(S + 0xa10 + 8 * k);  // +0xa10..+0xa40
    const auto* x18 = reinterpret_cast<const uint8_t*>(regs[16]);
    if (x18) head[10] = *reinterpret_cast<const uint64_t*>(x18 + 0x68), head[11] = *reinterpret_cast<const uint64_t*>(x18 + 0x70);
    head[12] = regs[16];
    {  // the GUI allocator's staging bases now (src is in them)
        const uint64_t slot = reinterpret_cast<uint64_t>(nnsdk::host().main_base) + 0xc03acf8;
        if (const auto* alloc = *reinterpret_cast<const uint8_t* const*>(slot))
            head[13] = *reinterpret_cast<const uint64_t*>(alloc + 0x18), head[14] = *reinterpret_cast<const uint64_t*>(alloc + 0x30);
    }
    head[15] = epoch;
    const uint32_t n = std::min<uint32_t>(size, 0x10000);
    std::lock_guard<std::mutex> lock(g_ring_log_mutex);
    RingLog& r = g_ring_log[epoch % 4];
    if (r.epoch != epoch) r.epoch = epoch, r.b.clear();
    if (r.b.size() > (4u << 20)) return;
    r.b.insert(r.b.end(), reinterpret_cast<const uint8_t*>(head), reinterpret_cast<const uint8_t*>(head) + sizeof head);
    if (src) r.b.insert(r.b.end(), reinterpret_cast<const uint8_t*>(src), reinterpret_cast<const uint8_t*>(src) + n);
    else r.b.insert(r.b.end(), n, 0);
}
// Each GUI draw's base vertex lowered by its smallest index (see gui_rebase), with the indices it will read.
void gui_rebase_list(nvn::CommandList* list, uint64_t gi, const uint8_t* is, size_t in, size_t* draws, size_t* changed) {
    static const bool off = NVN_FLAG("sin_base_gui");
    if (off || list->gui_rebased) return;
    list->gui_rebased = true;
    for (nvn::Command& cmd : list->commands) {
        auto* d = std::get_if<nvn::cmd::Draw>(&cmd);
        if (!d || d->index_type != 1 || d->indirect || d->count <= 0 || d->index_address < gi || d->index_address >= gi + 0x40000)
            continue;
        const uint64_t off = d->index_address - gi;
        if (off + uint64_t(d->count) * 2 > in) continue;
        const auto* idx = reinterpret_cast<const uint16_t*>(is + off);
        uint32_t lo = 0xffff;
        for (int k = 0; k < d->count; k++)
            if (idx[k] != 0xffff) lo = std::min<uint32_t>(lo, idx[k]);
        (*draws)++;
        if (lo == 0xffff || lo == 0) continue;
        d->base_vertex -= static_cast<int>(lo);
        (*changed)++;
    }
}
void gui_staging_fill(const std::vector<const nvn::CommandList*>& lists) {
    // 0.26z13: the previous frame's copy by default (0.26z12's log: every list is recorded and submitted after the reset
    // that starts the next frame's GUI, never before it; and in its trace the pieces of one bar got different
    // translations, their constants taken from the staging being refilled). <data>/gui_epoca_actual: as 0.26z12.
    // 0.26z15: off again by default (0.26z14's log: every element's constants were copied in the same frame, with the
    // staging already written that far: the copy kept at the reset is the previous frame, and with it even the Capcom logo
    // jumped). <data>/gui_epoca_anterior: the kept frame, as 0.26z13/z14.
    static const bool earlier = NVN_FLAG("gui_epoca_anterior");
    const uint64_t gi = g_gui_ib.load(std::memory_order_relaxed);
    size_t draws = 0, changed = 0, from_frame = 0, from_now = 0;
    for (const nvn::CommandList* c : lists) {
        if (c->gui_update < 0 || static_cast<size_t>(c->gui_update) + 1 >= c->commands.size()) continue;
        auto* list = const_cast<nvn::CommandList*>(c);  // ours: the game's handle is the pointer to the list
        auto* uv = std::get_if<nvn::cmd::UpdateBuffer>(&list->commands[list->gui_update]);
        auto* ui = std::get_if<nvn::cmd::UpdateBuffer>(&list->commands[list->gui_update + 1]);
        if (!uv || !ui) continue;
        const uint64_t now = g_gui_epoch.load(std::memory_order_acquire);
        const uint64_t want = earlier ? list->gui_epoch : list->gui_epoch + 1;  // the reset whose copy is this list's frame
        uint8_t* bytes = nullptr;
        size_t vn = 0, in = 0;
        if (now == list->gui_epoch && !earlier) {  // not emptied since: the staging is this frame's
            GuiStaging g;
            if (gui_staging(g)) {
                vn = g.vn, in = g.in;
                bytes = gui_copy_buffer(vn + in);
                memcpy(bytes, g.vbase, vn);
                memcpy(bytes + vn, g.ibase, in);
                from_now++;
            }
        } else {
            std::lock_guard<std::mutex> lock(g_gui_frames_mutex);
            for (const GuiFrame& f : g_gui_frames)
                if (f.epoch == want && want) {
                    vn = f.v.size(), in = f.i.size();
                    bytes = gui_copy_buffer(vn + in);
                    memcpy(bytes, f.v.data(), vn);
                    memcpy(bytes + vn, f.i.data(), in);
                    from_frame++;
                    break;
                }
        }
        if (!bytes) {  // (no copy of that frame: the staging as it is, as 0.26z11)
            GuiStaging g;
            if (!gui_staging(g)) continue;
            vn = g.vn, in = g.in;
            bytes = gui_copy_buffer(vn + in);
            memcpy(bytes, g.vbase, vn);
            memcpy(bytes + vn, g.ibase, in);
            from_now++;
        }
        if (nvn::gui_copy_whole_list()) gui_rebase_list(list, gi, bytes + vn, in, &draws, &changed);  // (per draw: gui_fill_draws)
        uv->size = static_cast<uint32_t>(vn), uv->data = bytes;
        ui->size = static_cast<uint32_t>(in), ui->data = bytes + vn;
    }
    static int told = 0;
    if ((from_frame || from_now) && told < 12) {
        told++;
        NVN_LOG("GUI: %zu listas con su frame guardado, %zu con el staging de ahora (época %llu); %zu draws, %zu con la base "
                "bajada\n", from_frame, from_now, static_cast<unsigned long long>(g_gui_epoch.load()), draws, changed);
    }
}
// 0.26z7: each GUI draw's indices, and the vertices they name, from the staging it was recorded with, read now (the
// vertices are written after the draws are recorded: 0.26z5), into its own UpdateBuffer pair.
// The GUI's copies of a submission (vertices, indices, uniform buffers): one buffer per submission, the last 32 kept (the
// replay of a submission runs before the game is 32 submissions further on: nvnWindowAcquireTexture waits for it).
std::mutex g_gui_copies_mutex;
std::vector<std::vector<uint8_t>> g_gui_copies(32);
size_t g_gui_copy_next = 0;
uint8_t* gui_copy_buffer(size_t size) {
    std::lock_guard<std::mutex> lock(g_gui_copies_mutex);
    std::vector<uint8_t>& b = g_gui_copies[g_gui_copy_next++ % g_gui_copies.size()];
    b.resize(std::max<size_t>(size, 1));
    return b.data();
}
bool gui_copy_memory(uint64_t address) {
    std::lock_guard<std::mutex> lock(g_gui_copies_mutex);
    for (const std::vector<uint8_t>& b : g_gui_copies)
        if (!b.empty() && address >= reinterpret_cast<uint64_t>(b.data()) && address < reinterpret_cast<uint64_t>(b.data()) + b.size())
            return true;
    return false;
}
void gui_fill_draws(const std::vector<const nvn::CommandList*>& lists) {
    static const bool ubos = NVN_FLAG("ubo_gui");  // 0.26z17: off by default (they're written in the same frame)
    size_t draws = 0, ubo_copies = 0, ubo_skipped = 0, rebased = 0, shifted = 0, unaligned = 0;
    // The ranges the submission's own UpdateUniformBuffers write (the replay writes those in order): not taken here.
    // Ours (data in a list's gui_bytes) don't count.
    std::vector<std::pair<uint64_t, uint64_t>> updated;
    for (const nvn::CommandList* c : lists)
        for (const nvn::Command& cmd : c->commands)
            if (const auto* u = std::get_if<nvn::cmd::UpdateBuffer>(&cmd);
                u && u->size && u->data && !gui_copy_memory(reinterpret_cast<uint64_t>(u->data)))
                updated.emplace_back(u->address, u->address + u->size);
    for (const nvn::CommandList* c : lists) {
        if (c->gui_draws.empty()) continue;
        auto* list = const_cast<nvn::CommandList*>(c);  // ours: the game's handle is the pointer to the list
        // First what goes where (gui_bytes must not move once the commands point into it), then the bytes.
        struct Copy {
            uint32_t cmd;        // the slot it fills
            const uint8_t* src;
            uint64_t dst;        // UpdateBuffer: where the replay writes; 0 for a uniform buffer (rebound to the copy)
            size_t size;
            int stage = -1, index = -1;  // uniform buffer: the binding the slot rebinds to the copy
        };
        std::vector<Copy> copies;
        // 0.26z9: the uniform buffers bound to each GUI draw, as they are now. The game writes them with the CPU before
        // submitting; the replay, later and on its own thread, read whatever the next frame had put there by then (the
        // per-element matrices: the GUI jumped). The copy is not written back into the game's memory (the replay would
        // then overwrite the next frame's values with these): the draw's binding is pointed at the copy (a
        // BindUniformBuffers in its slot). Not the ranges an UpdateUniformBuffer of the submission writes (the replay
        // writes those itself, in order). Bindings to an earlier copy of ours (the list submitted again) don't count.
        nvn::BufferRange bound[6][16] = {};
        size_t next = 0;
        const size_t n_cmds = list->commands.size();
        for (size_t at = 0; at < n_cmds && next < list->gui_draws.size(); at++) {
            const nvn::Command& cmd = list->commands[at];
            if (const auto* b = std::get_if<nvn::cmd::BindUniformBuffers>(&cmd)) {
                for (size_t k = 0; k < b->ranges.size(); k++)
                    if (b->stage >= 0 && b->stage < 6 && b->first >= 0 && b->first + k < 16 && !gui_copy_memory(b->ranges[k].address))
                        bound[b->stage][b->first + k] = b->ranges[k];
                continue;
            }
            const nvn::CommandList::GuiDraw& g = list->gui_draws[next];
            if (at < g.cmd) continue;
            if (at != g.cmd) {  // (past it: the list changed under us)
                next++;
                continue;
            }
            next++;
            const size_t ibytes = size_t(g.count) * 2;
            const uint32_t slots = nvn::CommandList::kGuiSlots;
            if (g.cmd + slots > n_cmds || g.ioff + ibytes > g.icap) continue;
            draws++;
            const auto* idx = reinterpret_cast<const uint16_t*>(g.ibase + g.ioff);
            uint32_t lo = 0xffff, hi = 0;
            for (int i = 0; i < g.count; i++)
                if (idx[i] != 0xffff) lo = std::min<uint32_t>(lo, idx[i]), hi = std::max<uint32_t>(hi, idx[i]);
            // 0.26z17 (from the capture replayed offline, tools/gui_replay.py): the staging holds batches of other vertex
            // sizes too (a full-screen quad of 24-byte vertices, drawn without indices), and after one, the 20-byte batches
            // no longer start at a multiple of 20: their base vertex (the batch's offset / 20, rounded down) lands up to 16
            // bytes before their first vertex, and every draw after it read its positions from its colours. Each draw's
            // vertices are taken from the shift (0, 4, ... 16 bytes) at which they all look like GUI vertices (position
            // and UV finite and in range) and written where the draw reads them. With the base vertex lowered by the
            // smallest index (gui_rebase), that is from its base vertex on. <data>/sin_alinear_gui: no shift.
            static const bool align = !NVN_FLAG("sin_alinear_gui");
            static const bool rebase = !NVN_FLAG("sin_base_gui");
            if (lo <= hi) {
                auto* draw = g.cmd + slots < n_cmds ? std::get_if<nvn::cmd::Draw>(&list->commands[g.cmd + slots]) : nullptr;
                int64_t base = g.base_vertex;
                if (rebase && lo && draw && draw->base_vertex == g.base_vertex) {
                    draw->base_vertex = g.base_vertex - static_cast<int>(lo);  // (once: next time base_vertex differs)
                    rebased++;
                }
                if (draw && draw->base_vertex != g.base_vertex) base = int64_t{draw->base_vertex};
                const int64_t first = base + lo, last = base + hi;  // what the draw reads
                const int64_t src_first = rebase && lo ? int64_t{g.base_vertex} : first;  // where its batch starts
                if (first >= 0 && src_first >= 0) {
                    size_t shift = 0;
                    if (align) {
                        shift = ~size_t{0};
                        for (size_t cand = 0; cand < 20 && shift == ~size_t{0}; cand += 4) {
                            bool good = (src_first + (last - first) + 1) * 20 + int64_t(cand) <= int64_t{g.vcap};
                            for (int64_t k = 0; good && k <= last - first; k++) {
                                const uint8_t* v = g.vbase + (src_first + k) * 20 + cand;
                                float f[3];
                                uint16_t uv[2];
                                memcpy(f, v, 12), memcpy(uv, v + 16, 4);
                                auto half_ok = [](uint16_t h) { return ((h >> 10) & 0x1f) != 0x1f && ((h >> 10) & 0x1f) < 21; };  // finite, |x| < 64
                                good = std::isfinite(f[0]) && std::isfinite(f[1]) && std::isfinite(f[2]) && std::fabs(f[2]) < 1000.0f &&
                                       std::fabs(f[0]) < 10000.0f && std::fabs(f[1]) < 10000.0f && half_ok(uv[0]) && half_ok(uv[1]);
                            }
                            if (good) shift = cand;
                        }
                        if (shift == ~size_t{0}) shift = 0, unaligned++;
                        else if (shift) shifted++;
                    }
                    const size_t bytes = size_t(last - first + 1) * 20;
                    if (size_t(src_first) * 20 + shift + bytes <= g.vcap &&
                        size_t(first) * 20 + bytes <= g.vcap) {
                        copies.push_back({g.cmd, g.vbase + src_first * 20 + shift, g.gv + uint64_t(first) * 20, bytes});
                        // after the draw (gui_draw_after's slot), the staging's own bytes back in that range
                        const uint32_t after = g.cmd + slots + 1;
                        if ((shift || first != src_first) && after < n_cmds &&
                            std::get_if<nvn::cmd::UpdateBuffer>(&list->commands[after]))
                            copies.push_back({after, g.vbase + first * 20, g.gv + uint64_t(first) * 20, bytes});
                    }
                }
            }
            copies.push_back({g.cmd + 1, g.ibase + g.ioff, g.gi + g.ioff, ibytes});
            if (!ubos) continue;
            uint32_t slot = g.cmd + 2;
            std::vector<std::pair<uint64_t, uint64_t>> taken;
            for (int st = 0; st < 6 && slot < g.cmd + slots; st++)
                for (int k = 0; k < 16 && slot < g.cmd + slots; k++) {
                    const nvn::BufferRange& r = bound[st][k];
                    if (!r.address || !r.size || r.size > 0x10000) continue;
                    const uint64_t a = r.address, e = r.address + r.size;
                    bool skip = false;
                    for (const auto& [ua, ue] : updated) skip = skip || (a < ue && ua < e);
                    for (const auto& [ta, te] : taken) skip = skip || (a >= ta && e <= te);  // the same range twice
                    if (skip) {
                        ubo_skipped++;
                        continue;
                    }
                    taken.emplace_back(a, e);
                    copies.push_back({slot++, reinterpret_cast<const uint8_t*>(a), 0, size_t(r.size), st, k});
                    ubo_copies++;
                }
        }
        size_t total = 0;
        for (const Copy& k : copies) total += (k.size + 255) & ~size_t{255};  // (uniform buffers: 256-byte aligned)
        uint8_t* bytes = gui_copy_buffer(total);
        size_t pos = 0;
        for (const Copy& k : copies) {
            uint8_t* dst = bytes + pos;
            memcpy(dst, k.src, k.size);
            pos += (k.size + 255) & ~size_t{255};
            nvn::Command& slot = list->commands[k.cmd];
            if (k.stage < 0) {
                slot = nvn::cmd::UpdateBuffer{k.dst, static_cast<uint32_t>(k.size), dst};
            } else {
                const nvn::BufferRange range{reinterpret_cast<uint64_t>(dst), k.size};
                slot = nvn::cmd::BindUniformBuffers{k.stage, k.index,
                                                    nvn::SmallVector<nvn::BufferRange, 6>(&range, 1, [](size_t) -> void* { return nullptr; })};
            }
        }
    }
    static int told = 0;
    if (draws && (told < 4 || (draws >= 20 && told < 16))) {
        told++;
        NVN_LOG("GUI por draw: %zu draws en el envío, %zu con la base bajada, %zu con sus vértices desplazados, %zu sin "
                "desplazamiento que valga; %zu copias de uniform buffers (%zu que la lista escribe ella)\n", draws, rebased,
                shifted, unaligned, ubo_copies, ubo_skipped);
    }
}
// 0.26z11: the GUI's draws name their vertices twice. Its builder (main+0x6eca4) takes, for each batch of n quads, 80·n
// bytes of vertices and 10·n of indices from the staging (atomically: several threads build), and writes the indices
// from a counter kept in the object (main+0x6eda8: [obj+0x10], +4 a quad) that is not reset between its batches: a text
// drawn a glyph at a time has "0 1 2 3", "4 5 6 7", "8 9 10 11"... And each draw's base vertex is its own batch's first
// vertex (the trace: base 100, 104, 108 with indices 40, 44, 48). Base plus index then lands 40 vertices further on, in
// another element's quads: right shapes in the wrong places, a different mix every frame (what jumped). So each GUI draw's
// base vertex is lowered by its smallest index: its first index names its batch's first vertex. Once per recording.
// <data>/sin_base_gui: as before.
[[maybe_unused]] void gui_rebase(const std::vector<const nvn::CommandList*>& lists) {
    static const bool off = NVN_FLAG("sin_base_gui");
    if (off) return;
    const uint64_t gi = g_gui_ib.load(std::memory_order_relaxed);
    const uint8_t *vs = nullptr, *is = nullptr;
    size_t vcap = 0, icap = 0;
    if (!gi || !nvn::gui_staging_now(&vs, &vcap, &is, &icap)) return;
    size_t changed = 0, draws = 0;
    for (const nvn::CommandList* c : lists) {
        if (c->gui_rebased) continue;
        auto* list = const_cast<nvn::CommandList*>(c);  // ours: the game's handle is the pointer to the list
        list->gui_rebased = true;
        for (nvn::Command& cmd : list->commands) {
            auto* d = std::get_if<nvn::cmd::Draw>(&cmd);
            if (!d || d->index_type != 1 || d->indirect || d->count <= 0 || d->index_address < gi || d->index_address >= gi + 0x40000)
                continue;
            const uint64_t off = d->index_address - gi;
            if (off + uint64_t(d->count) * 2 > icap) continue;
            const auto* idx = reinterpret_cast<const uint16_t*>(is + off);
            uint32_t lo = 0xffff;
            for (int i = 0; i < d->count; i++)
                if (idx[i] != 0xffff) lo = std::min<uint32_t>(lo, idx[i]);
            draws++;
            if (lo == 0xffff || lo == 0) continue;
            d->base_vertex -= static_cast<int>(lo);
            changed++;
        }
    }
    static int told = 0;
    if (draws && told < 8) {
        told++;
        NVN_LOG("GUI: %zu draws, %zu con la base bajada a su primer índice\n", draws, changed);
    }
}
// DEPURACIÓN (0.26z8): the GUI draws still jump with the right geometry, so their constants are suspect: the allocator
// has a third staging (+0x48 base, +0x50 capacity, +0x58 used) that nothing copies either. For the first submissions with
// several GUI draws: the allocator's header, and for the first GUI draws, every uniform buffer bound to them (stage,
// slot, address, size, first words now) and whether those first 16 bytes are somewhere in the constants staging.
void gui_ubo_diag(const std::vector<const nvn::CommandList*>& lists) {
    static int submissions = 0, seen = 0, logged = 0;
    const uint64_t gi = g_gui_ib.load(std::memory_order_relaxed);
    size_t gui_draws = 0;
    for (const nvn::CommandList* list : lists)
        for (const nvn::Command& c : list->commands)
            if (const auto* d = std::get_if<nvn::cmd::Draw>(&c); d && d->index_type == 1 && d->index_address >= gi &&
                                                                  d->index_address < gi + 0x40000)
                gui_draws++;
    if (!gui_draws) return;
    // The 150th to 159th submissions with GUI draws (the menus by then), 10 draws in all
    seen++;
    if (seen < 150 || logged >= 10) return;
    submissions++;
    const uint64_t slot = reinterpret_cast<uint64_t>(nnsdk::host().main_base) + 0xc03acf8;
    const auto* alloc = *reinterpret_cast<const uint8_t* const*>(slot);
    if (!alloc) return;
    const auto* hdr = reinterpret_cast<const uint64_t*>(alloc);
    NVN_LOG("GUI ubo: asignador %p: %llx %llx %llx %llx | %llx %llx %llx %llx | %llx %llx %llx %llx | %llx %llx\n",
            static_cast<const void*>(alloc), (unsigned long long)hdr[0], (unsigned long long)hdr[1], (unsigned long long)hdr[2],
            (unsigned long long)hdr[3], (unsigned long long)hdr[4], (unsigned long long)hdr[5], (unsigned long long)hdr[6],
            (unsigned long long)hdr[7], (unsigned long long)hdr[8], (unsigned long long)hdr[9], (unsigned long long)hdr[10],
            (unsigned long long)hdr[11], (unsigned long long)hdr[12], (unsigned long long)hdr[13]);
    const auto* cbase = *reinterpret_cast<const uint8_t* const*>(alloc + 0x48);
    const uint32_t cused = *reinterpret_cast<const uint32_t*>(alloc + 0x58);
    nvn::BufferRange ubo[6][16] = {};
    int shown = 0;
    for (const nvn::CommandList* list : lists)
        for (const nvn::Command& c : list->commands) {
            if (const auto* b = std::get_if<nvn::cmd::BindUniformBuffers>(&c)) {
                for (size_t k = 0; k < b->ranges.size(); k++)
                    if (b->stage >= 0 && b->stage < 6 && b->first + k < 16) ubo[b->stage][b->first + k] = b->ranges[k];
                continue;
            }
            const auto* d = std::get_if<nvn::cmd::Draw>(&c);
            if (!d || d->index_type != 1 || d->index_address < gi || d->index_address >= gi + 0x40000 || logged >= 10) continue;
            shown++, logged++;
            for (int st = 0; st < 6; st++)
                for (int k = 0; k < 16; k++) {
                    const nvn::BufferRange& r = ubo[st][k];
                    if (!r.address) continue;
                    uint32_t w[4] = {};
                    memcpy(w, reinterpret_cast<const void*>(r.address), 16);
                    long found = -1;
                    if (cbase && cused >= 16)
                        for (uint32_t o = 0; o + 16 <= cused; o += 4)
                            if (!memcmp(cbase + o, w, 16)) {
                                found = o;
                                break;
                            }
                    float m[16] = {};  // vec4 8..11: the vertex shader's per-element matrix (f3e6dd31b181fb36)
                    if (r.size >= 192) memcpy(m, reinterpret_cast<const void*>(r.address + 128), 64);
                    NVN_LOG("GUI ubo: draw %d (+%#llx) etapa %d ubo%d %#llx (%llu bytes): %08x %08x %08x %08x | en el staging de "
                            "constantes (%p, %u usados): %s%lx | +128: %g %g %g %g / %g %g %g %g / %g %g %g %g / %g %g %g %g\n",
                            shown, static_cast<unsigned long long>(d->index_address - gi), st, k,
                            static_cast<unsigned long long>(r.address), static_cast<unsigned long long>(r.size), w[0], w[1], w[2],
                            w[3], static_cast<const void*>(cbase), cused, found < 0 ? "no" : "+", found < 0 ? 0ul : static_cast<unsigned long>(found),
                            m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
                }
        }
}
void gui_staging_upload(const std::vector<const nvn::CommandList*>& lists) {
    static const bool off = NVN_FLAG("sin_copia_gui");
    if (off) return;
    if (g_gui_vb.load(std::memory_order_relaxed) && g_gui_ib.load(std::memory_order_relaxed) && !gui_blind()) {
        nvn::gui_compare(lists);
        gui_ubo_diag(lists);
        if (nvn::gui_capture_on()) {  // DEPURACIÓN: the whole staging at submission, in each list with GUI draws
            const uint64_t slot = reinterpret_cast<uint64_t>(nnsdk::host().main_base) + 0xc03acf8;
            const auto* alloc = *reinterpret_cast<const uint8_t* const*>(slot);
            for (const nvn::CommandList* c : lists)
                if (alloc && (c->gui_update >= 0 || !c->gui_rec.empty())) {
                    auto* list = const_cast<nvn::CommandList*>(c);
                    auto take = [&](int base, int used, int cap, std::vector<uint8_t>& out) {
                        const auto* p = *reinterpret_cast<const uint8_t* const*>(alloc + base);
                        const uint32_t u = *reinterpret_cast<const uint32_t*>(alloc + used), k = *reinterpret_cast<const uint32_t*>(alloc + cap);
                        if (p && u <= k) out.assign(p, p + std::min<uint32_t>(u, 0x100000));
                    };
                    take(0x18, 0x28, 0x20, list->gui_snap_v);
                    take(0x30, 0x40, 0x38, list->gui_snap_i);
                    take(0x48, 0x58, 0x50, list->gui_snap_c);
                }
        }
        if (nvn::gui_copy_at_submit() && !nvn::gui_ring_mode()) {
            gui_staging_fill(lists);  // (per-draw too: the whole staging before the first GUI draw, then each draw's own)
            if (!nvn::gui_copy_whole_list()) gui_fill_draws(lists);
        }  // otherwise each draw carries its bytes from when it was recorded (cmdbuf.cpp)
        return;
    }
    // Learn the GPU buffers once.
    if (!g_gui_vb.load(std::memory_order_relaxed) || !g_gui_ib.load(std::memory_order_relaxed)) {
        uint64_t vb0 = 0, vb0_size = 0;
        for (const nvn::CommandList* list : lists)
            for (const nvn::Command& c : list->commands) {
                if (const auto* b = std::get_if<nvn::cmd::BindVertexBuffers>(&c); b && b->first == 0 && b->ranges.size()) {
                    vb0 = b->ranges[0].address, vb0_size = b->ranges[0].size;
                } else if (const auto* d = std::get_if<nvn::cmd::Draw>(&c);
                           d && d->index_type == 1 && !d->indirect && d->index_address && vb0_size == 0x100000) {
                    uint16_t first = 0;
                    memcpy(&first, reinterpret_cast<const void*>(d->index_address), 2);
                    if (first != 0xffff) continue;
                    const uint64_t ib = g_gui_ib.load(std::memory_order_relaxed);
                    if (!ib || d->index_address < ib) g_gui_ib.store(d->index_address, std::memory_order_relaxed);
                    g_gui_vb.store(vb0, std::memory_order_relaxed);
                }
            }
        static bool told = false;
        if (!told && g_gui_vb.load() && g_gui_ib.load()) {
            told = true;
            NVN_LOG("copia de la GUI: buffers de GPU %#llx (vértices) y %#llx (índices)\n",
                    static_cast<unsigned long long>(g_gui_vb.load()), static_cast<unsigned long long>(g_gui_ib.load()));
        }
    }
    const uint64_t gv = g_gui_vb.load(std::memory_order_relaxed), gi = g_gui_ib.load(std::memory_order_relaxed);
    if (!gv || !gi) return;
    GuiStaging g;
    if (!gui_staging(g)) return;
    const uint8_t* vbase = g.vbase;
    const uint8_t* ibase = g.ibase;
    const size_t vn = g.vn, in = g.in;
    if (g_ring_vdst.load(std::memory_order_relaxed)) return;  // 0.26z18: the game fills them itself
    if (vn) memcpy(reinterpret_cast<void*>(gv), vbase, vn);
    if (in) memcpy(reinterpret_cast<void*>(gi), ibase, in);
    static int told2 = 0;
    if (told2 < 3) {
        told2++;
        NVN_LOG("copia de la GUI: %zu bytes de vértices de %p y %zu de índices de %p\n", vn, static_cast<const void*>(vbase), in,
                static_cast<const void*>(ibase));
    }
}
}  // namespace

// DEPURACIÓN (0.26z23): the resolution slider of the MH Rise port writes RE Engine's ImageQualityRate. MH Stories 3's
// type database (TDB v82 in main's data, main+0x8e4c08e) has its methods (via.render.Renderer's get_/set_ImageQualityRate,
// method rows 230819 and 230820 of the table at +0xc1d780, 12 bytes each: owner, impl, an int32 the game fills when
// it initializes the database: where the native code is, relative to some base). Logged twice once the game runs,
// with the code at that offset from the bases it could be relative to, to wire the slider.
void mhs3_tdb_probe() {
    const auto* main = reinterpret_cast<const uint8_t*>(nnsdk::host().main_base);
    const uint8_t* tdb = main + 0x8e4c08e;
    if (memcmp(tdb, "TDB", 4) != 0) {
        NVN_LOG("TDB: no está en main+0x8e4c08e\n");
        return;
    }
    const uint8_t* methods = tdb + 0xc1d780;
    for (uint32_t row : {230819u, 230820u, 230821u, 230822u}) {
        const uint8_t* e = methods + row * 12ull;
        uint32_t owner, impl;
        int32_t enc;
        memcpy(&owner, e, 4), memcpy(&impl, e + 4, 4), memcpy(&enc, e + 8, 4);
        NVN_LOG("TDB: método %u: dueño %#x impl %#x valor %d (%#x); cabecera +0x60: %#llx\n", row, owner, impl, enc,
                static_cast<uint32_t>(enc), static_cast<unsigned long long>(*reinterpret_cast<const uint64_t*>(tdb + 0x60)));
        // 0.26z26: the values are 8 apart for consecutive methods (0.26z25's log): offsets into a table of 8-byte
        // pointers. Tried from every pointer of the header (they become pointers when the game sets the database up)
        // and from the row: where the slot is in main, the pointer in it and, if that is in main's code, its first words.
        auto in_main = [&](const uint8_t* q, size_t n) { return q >= main && q + n <= main + 0x8bc6000 + 0x39d4000; };
        for (int k = -3; k < 18; k++) {
            const uint8_t* base = k == -3 ? e : k == -2 ? e + 8 : k == -1 ? tdb : nullptr;
            if (k >= 0) {
                uint64_t h;
                memcpy(&h, tdb + 0x60 + 8 * k, 8);
                base = reinterpret_cast<const uint8_t*>(h);
            }
            const uint8_t* slot = base + enc;
            if (!base || !in_main(slot, 8)) continue;
            uint64_t fn;
            memcpy(&fn, slot, 8);
            const auto* f = reinterpret_cast<const uint8_t*>(fn);
            uint32_t w[8] = {};
            const bool code = f >= main && f + 32 <= main + 0x75c4de0;
            if (code) memcpy(w, f, sizeof w);
            NVN_LOG("TDB:   base %d: casilla main+%#llx -> %#llx%s%s %08x %08x %08x %08x %08x %08x %08x %08x\n", k,
                    static_cast<unsigned long long>(slot - main), static_cast<unsigned long long>(code ? f - main : fn),
                    code ? " (main+)" : "", code ? ":" : "", w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        }
    }
}

// The built-in hook at main+0x47ec28 (loader/probe.cpp): regs as nier_on_probe gets them (x0..x15, x18, x19..x28):
// x25 is the allocator about to be emptied. Its staging, up to what was used, kept as frame `epoch`.
extern "C" __attribute__((visibility("default"))) void mhs3_gui_frame_reset(const uint64_t* regs) {
    const auto* alloc = reinterpret_cast<const uint8_t*>(regs[17 + (25 - 19)]);
    const uint64_t slot = reinterpret_cast<uint64_t>(nnsdk::host().main_base) + 0xc03acf8;
    if (!alloc || alloc != *reinterpret_cast<const uint8_t* const*>(slot)) return;
    const auto* vbase = *reinterpret_cast<const uint8_t* const*>(alloc + 0x18);
    const auto* ibase = *reinterpret_cast<const uint8_t* const*>(alloc + 0x30);
    const uint32_t vused = *reinterpret_cast<const uint32_t*>(alloc + 0x28), vcap = *reinterpret_cast<const uint32_t*>(alloc + 0x20);
    const uint32_t iused = *reinterpret_cast<const uint32_t*>(alloc + 0x40), icap = *reinterpret_cast<const uint32_t*>(alloc + 0x38);
    const uint64_t epoch = g_gui_epoch.load(std::memory_order_relaxed) + 1;
    {
        std::lock_guard<std::mutex> lock(g_gui_frames_mutex);
        GuiFrame& f = g_gui_frames[epoch % 4];
        f.epoch = epoch;
        const size_t vn = vbase && vused <= vcap ? std::min<size_t>(vused, 0x100000) : 0;
        const size_t in = ibase && iused <= icap ? std::min<size_t>(iused, 0x40000) : 0;
        f.v.assign(vbase, vbase + vn);
        f.i.assign(ibase, ibase + in);
        const auto* cbase = *reinterpret_cast<const uint8_t* const*>(alloc + 0x48);
        const uint32_t cused = *reinterpret_cast<const uint32_t*>(alloc + 0x58), ccap = *reinterpret_cast<const uint32_t*>(alloc + 0x50);
        const size_t cn = cbase && cused <= ccap ? std::min<size_t>(cused, 0x100000) : 0;
        f.c.assign(cbase, cbase + cn);
    }
    g_gui_epoch.store(epoch, std::memory_order_release);
    static int told = 0;
    if (told < 3) {
        told++;
        NVN_LOG("GUI: frame %llu guardado al vaciarse el asignador (%u bytes de vértices, %u de índices)\n",
                static_cast<unsigned long long>(epoch), vused, iused);
    }
    if (epoch == 400 || epoch == 2000) mhs3_tdb_probe();
}

// 0.26z18: the game's copy of each GUI batch into the GPU buffers (main+0x480384..0x4805a0, the submit of its draw
// records): main+0x480530 memcpy(x28, [x19+0x48], x24) the indices, main+0x480564 memcpy(x25, [x19+0x40], [x19+0x30]) the
// vertices at x25 = buffer + its offset rounded up to the stride (main+0x480488). Hooked right after each memcpy
// (loader/probe.cpp; x19, x24, x25, x28 are callee-saved): only where it wrote is kept, and the first few are logged.
extern "C" __attribute__((visibility("default"))) void mhs3_gui_ring_indices(const uint64_t* regs) {
    const uint64_t* hi = regs + 17;  // x19..x28
    const uint64_t dst = hi[28 - 19], bytes = hi[24 - 19];
    g_ring_idst.store(dst, std::memory_order_relaxed);
    if (nvn::gui_capture_on()) {
        const uint64_t batch = hi[0];
        ring_note(0, dst, batch ? *reinterpret_cast<const uint64_t*>(batch + 0x48) : 0, static_cast<uint32_t>(bytes), regs);
    }
    static std::atomic<int> told{0};
    if (told.fetch_add(1) < 4)
        NVN_LOG("GUI (juego): %llu bytes de índices copiados a %#llx\n", static_cast<unsigned long long>(bytes),
                static_cast<unsigned long long>(dst));
}
extern "C" __attribute__((visibility("default"))) void mhs3_gui_ring_vertices(const uint64_t* regs) {
    const uint64_t* hi = regs + 17;
    const uint64_t dst = hi[25 - 19], batch = hi[0];
    g_ring_vdst.store(dst, std::memory_order_relaxed);
    if (nvn::gui_capture_on() && batch)
        ring_note(1, dst, *reinterpret_cast<const uint64_t*>(batch + 0x40), *reinterpret_cast<const uint32_t*>(batch + 0x30), regs);
    static std::atomic<uint64_t> calls{0};
    if (const uint64_t c = calls.fetch_add(1); c % 4000 == 3999 && c < 4000 * 24) {
        uint64_t gv = 0, gi = 0;
        nvn::gui_buffers(&gv, &gi);
        NVN_LOG("GUI (juego): vértices a %#llx (GPU de la GUI %#llx, índices %#llx, los últimos del juego a %#llx)\n",
                static_cast<unsigned long long>(dst), static_cast<unsigned long long>(gv), static_cast<unsigned long long>(gi),
                static_cast<unsigned long long>(g_ring_idst.load(std::memory_order_relaxed)));
    }
    static std::atomic<int> told{0};
    if (told.fetch_add(1) < 4) {
        const uint32_t size = batch ? *reinterpret_cast<const uint32_t*>(batch + 0x30) : 0;
        const uint64_t src = batch ? *reinterpret_cast<const uint64_t*>(batch + 0x40) : 0;
        NVN_LOG("GUI (juego): %u bytes de vértices de %#llx copiados a %#llx\n", size, static_cast<unsigned long long>(src),
                static_cast<unsigned long long>(dst));
    }
}

// 0.26z14: MH Stories 3's GUI doesn't send its element constants with UpdateUniformBuffer (0.26z13 saw none of 288
// bytes): the game copies them itself into each draw's record, the ubo0 its draws bind (main+0x4f3698, +0x4f4e1c,
// +0x4f55e4: memcpy(record, constants, 0x120)), when the draws are recorded, from the constants staging, by then already
// being filled with the next frame's GUI. Hooked on the "mov w2, #0x120" before each memcpy (loader/probe.cpp): if x1 is in
// the constants staging, it is pointed at the same bytes of the frame kept at the last reset (copied to this thread's
// buffer; the memcpy runs right after the hook, on this thread). <data>/gui_epoca_actual: not changed.
extern "C" __attribute__((visibility("default"))) void mhs3_gui_constants_copy(const uint64_t* regs_in) {
    static const bool off = !NVN_FLAG("gui_epoca_anterior");  // 0.26z15: off by default (see gui_staging_fill)
    if (off) return;
    auto* regs = const_cast<uint64_t*>(regs_in);  // restored from here when the hook returns
    const uint64_t slot = reinterpret_cast<uint64_t>(nnsdk::host().main_base) + 0xc03acf8;
    const auto* alloc = *reinterpret_cast<const uint8_t* const*>(slot);
    if (!alloc) return;
    const auto* cbase = *reinterpret_cast<const uint8_t* const*>(alloc + 0x48);
    const uint32_t ccap = *reinterpret_cast<const uint32_t*>(alloc + 0x50), cused = *reinterpret_cast<const uint32_t*>(alloc + 0x58);
    const auto* src = reinterpret_cast<const uint8_t*>(regs[1]);
    if (!cbase || src < cbase || src + 0x120 > cbase + ccap) return;
    const size_t at = size_t(src - cbase);
    static thread_local uint8_t buffer[8][0x120];
    static thread_local unsigned next = 0;
    static std::atomic<uint64_t> redirected{0}, refilled{0}, missing{0};
    if (at + 0x120 <= cused) refilled++;  // (DEPURACIÓN) the live staging has already been written that far this frame
    {
        const uint64_t epoch = g_gui_epoch.load(std::memory_order_acquire);
        std::lock_guard<std::mutex> lock(g_gui_frames_mutex);
        const GuiFrame& f = g_gui_frames[epoch % 4];
        if (f.epoch != epoch || at + 0x120 > f.c.size()) {
            missing++;
            return;
        }
        uint8_t* out = buffer[next++ % 8];
        memcpy(out, f.c.data() + at, 0x120);
        regs[1] = reinterpret_cast<uint64_t>(out);
    }
    const uint64_t n = ++redirected;
    if (n == 1 || n == 100 || n == 10000 || n == 100000)
        NVN_LOG("GUI: %llu copias de constantes de elemento tomadas del frame guardado (%llu con el staging ya reescrito "
                "hasta ahí, %llu sin frame guardado)\n", static_cast<unsigned long long>(n),
                static_cast<unsigned long long>(refilled.load()), static_cast<unsigned long long>(missing.load()));
}

extern "C++" namespace nvn {
// UpdateUniformBuffer (cmdbuf.cpp) with data from the GUI's constants staging: the same bytes from the frame kept at the
// last reset (the one these draws belong to; the staging is already the next frame's). false: use data as it is.
bool gui_constants(const void* data, size_t size, void* out) {
    static const bool off = !NVN_FLAG("gui_epoca_anterior");
    if (off || !data || !size) return false;
    const uint64_t slot = reinterpret_cast<uint64_t>(nnsdk::host().main_base) + 0xc03acf8;
    const auto* alloc = *reinterpret_cast<const uint8_t* const*>(slot);
    if (!alloc) return false;
    const auto* cbase = *reinterpret_cast<const uint8_t* const*>(alloc + 0x48);
    const uint32_t ccap = *reinterpret_cast<const uint32_t*>(alloc + 0x50);
    const auto* p = static_cast<const uint8_t*>(data);
    if (!cbase || p < cbase || p + size > cbase + ccap) {
        static int told = 0;  // DEPURACIÓN: the GUI's 288-byte element constants coming from somewhere else
        if (size == 288 && told < 4) {
            told++;
            NVN_LOG("GUI: UpdateUniformBuffer de 288 bytes desde %p, fuera del staging de constantes (%p, %u)\n", data,
                    static_cast<const void*>(cbase), ccap);
        }
        return false;
    }
    const size_t off_in = size_t(p - cbase);
    const uint64_t epoch = g_gui_epoch.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> lock(g_gui_frames_mutex);
    const GuiFrame& f = g_gui_frames[epoch % 4];
    if (f.epoch != epoch || off_in + size > f.c.size()) return false;
    memcpy(out, f.c.data() + off_in, size);
    static int told = 0;
    if (told < 4) {
        told++;
        NVN_LOG("GUI: constantes (+%#zx, %zu bytes) del frame %llu guardado\n", off_in, size, static_cast<unsigned long long>(epoch));
    }
    return true;
}
bool gui_capture_on() { return NVN_FLAG("captura_gui"); }
void gui_capture_record(CommandList* list, int count, uint64_t indices, int base_vertex) {
    if (!list || count <= 0 || list->gui_rec.size() >= 4096) return;
    const uint64_t gi = g_gui_ib.load(std::memory_order_relaxed);
    const uint8_t *vs = nullptr, *is = nullptr;
    size_t vcap = 0, icap = 0;
    if (!gi || indices < gi || !gui_staging_now(&vs, &vcap, &is, &icap)) return;
    const uint64_t off = indices - gi;
    if (off + uint64_t(count) * 2 > icap) return;
    CommandList::GuiRecord r;
    r.cmd = static_cast<uint32_t>(list->commands.size());
    r.base_vertex = base_vertex;
    r.idx.assign(is + off, is + off + size_t(count) * 2);
    const auto* idx = reinterpret_cast<const uint16_t*>(is + off);
    uint32_t lo = 0xffff, hi = 0;
    for (int k = 0; k < count; k++)
        if (idx[k] != 0xffff) lo = std::min<uint32_t>(lo, idx[k]), hi = std::max<uint32_t>(hi, idx[k]);
    // The vertices from its base (both readings of the indices: base + index, and base + index - first index)
    if (lo <= hi && base_vertex >= 0) {
        const uint64_t first = uint64_t(base_vertex), last = uint64_t(base_vertex) + hi;
        r.vfirst = static_cast<uint32_t>(first);
        if ((last + 1) * 20 <= vcap) r.vtx.assign(vs + first * 20, vs + (last + 1) * 20);
    }
    list->gui_rec.push_back(std::move(r));
}
void gui_ring_log(const std::function<void(uint64_t, const std::vector<uint8_t>&)>& fn) {
    std::lock_guard<std::mutex> lock(g_ring_log_mutex);
    for (const RingLog& r : g_ring_log)
        if (r.epoch != ~uint64_t{0} && !r.b.empty()) fn(r.epoch, r.b);
}
void gui_kept_frames(const std::function<void(uint64_t, const std::vector<uint8_t>&, const std::vector<uint8_t>&,
                                              const std::vector<uint8_t>&)>& fn) {
    std::lock_guard<std::mutex> lock(g_gui_frames_mutex);
    const uint64_t epoch = g_gui_epoch.load(std::memory_order_acquire);
    for (uint64_t k = 0; k < 4 && k < epoch; k++) {
        const GuiFrame& f = g_gui_frames[(epoch - k) % 4];
        if (f.epoch == epoch - k) fn(f.epoch, f.v, f.i, f.c);
    }
}
uint64_t gui_epoch() { return g_gui_epoch.load(std::memory_order_acquire); }
bool gui_buffers(uint64_t* vertices, uint64_t* indices) {
    *vertices = g_gui_vb.load(std::memory_order_relaxed);
    *indices = g_gui_ib.load(std::memory_order_relaxed);
    return *vertices && *indices;
}
bool gui_staging_now(const uint8_t** vertices, size_t* vertex_cap, const uint8_t** indices, size_t* index_cap) {
    const uint64_t slot = reinterpret_cast<uint64_t>(nnsdk::host().main_base) + 0xc03acf8;
    const auto* alloc = *reinterpret_cast<const uint8_t* const*>(slot);
    if (!alloc) return false;
    *vertices = *reinterpret_cast<const uint8_t* const*>(alloc + 0x18);
    *indices = *reinterpret_cast<const uint8_t* const*>(alloc + 0x30);
    *vertex_cap = std::min<size_t>(*reinterpret_cast<const uint32_t*>(alloc + 0x20), 0x100000);
    *index_cap = std::min<size_t>(*reinterpret_cast<const uint32_t*>(alloc + 0x38), 0x40000);
    return *vertices && *indices;
}
bool gui_copy_whole_list() {
    // 0.26z17: each draw's own bytes again (gui_fill_draws), realigned; <data>/copia_gui_lista: the whole staging per list
    static const bool whole = NVN_FLAG("copia_gui_lista");
    return whole;
}
bool gui_copy_at_submit() {
    static const bool at_record = NVN_FLAG("copia_gui_al_grabar");
    return !at_record;
}
// DEPURACIÓN: the first GUI draws recorded after the buffers are known, with what the staging held for them then; at
// their submission the same bytes are read again and both are logged ("GUI al grabar / al enviar"), to see which of
// the two moments has the draw's geometry.
struct GuiNote {
    const CommandList* list;
    uint64_t ioff;
    int count, base;
    uint16_t idx[6];
    float v[6];  // xyz of the first two vertices the first index names
    bool done;
};
std::mutex g_gui_notes_mutex;
std::vector<GuiNote> g_gui_notes;
bool gui_read(uint64_t ioff, int count, int base, uint16_t* idx, float* v) {
    const uint8_t *vs = nullptr, *is = nullptr;
    size_t vcap = 0, icap = 0;
    if (!gui_staging_now(&vs, &vcap, &is, &icap) || ioff + 12 > icap) return false;
    memcpy(idx, is + ioff, 12);
    const int64_t first = int64_t{base} + idx[0];
    if (first < 0 || (first + 2) * 20 > static_cast<int64_t>(vcap)) return false;
    memcpy(v, vs + first * 20, 12);
    memcpy(v + 3, vs + (first + 1) * 20, 12);
    return true;
}
void gui_note_draw(const CommandList* list, uint64_t index_offset, int count, int base_vertex) {
    std::lock_guard<std::mutex> lock(g_gui_notes_mutex);
    if (g_gui_notes.size() >= 24) return;
    GuiNote n{list, index_offset, count, base_vertex, {}, {}, false};
    if (!gui_read(index_offset, count, base_vertex, n.idx, n.v)) return;
    g_gui_notes.push_back(n);
}
void gui_compare(const std::vector<const CommandList*>& lists) {
    std::lock_guard<std::mutex> lock(g_gui_notes_mutex);
    for (GuiNote& n : g_gui_notes) {
        if (n.done || std::find(lists.begin(), lists.end(), n.list) == lists.end()) continue;
        n.done = true;
        uint16_t idx[6] = {};
        float v[6] = {};
        const bool ok = gui_read(n.ioff, n.count, n.base, idx, v);
        NVN_LOG("GUI al grabar / al enviar: +%#llx n %d base %d | índices %u %u %u %u / %u %u %u %u | vértice %.1f,%.1f,%.1f "
                "%.1f,%.1f,%.1f / %.1f,%.1f,%.1f %.1f,%.1f,%.1f%s\n",
                static_cast<unsigned long long>(n.ioff), n.count, n.base, n.idx[0], n.idx[1], n.idx[2], n.idx[3], idx[0],
                idx[1], idx[2], idx[3], n.v[0], n.v[1], n.v[2], n.v[3], n.v[4], n.v[5], v[0], v[1], v[2], v[3], v[4], v[5],
                ok ? "" : " (sin staging al enviar)");
    }
}
bool gui_cpu_ring(const uint8_t** vertices, size_t* vertex_size, const uint8_t** indices, size_t* index_size) {
    static const bool never = NVN_FLAG("sin_anillo_gui");
    if (never) return false;
    const uint64_t got = reinterpret_cast<uint64_t>(nnsdk::host().main_base) + 0x8c507b8;
    const auto* var = *reinterpret_cast<const uint64_t* const*>(got);
    const auto* S = var ? reinterpret_cast<const uint8_t*>(*var) : nullptr;
    if (!S) return false;
    const uint64_t vn = *reinterpret_cast<const uint64_t*>(S + 0xa10), in = *reinterpret_cast<const uint64_t*>(S + 0xa18);
    const auto* v = *reinterpret_cast<const uint8_t* const*>(S + 0xa30);
    const auto* i = *reinterpret_cast<const uint8_t* const*>(S + 0xa38);
    if (!v || !i || !vn || !in || vn > (64u << 20) || in > (64u << 20)) return false;
    *vertices = v, *vertex_size = vn, *indices = i, *index_size = in;
    static std::atomic<int> told{0};
    if (told.exchange(1) == 0)
        NVN_LOG("GUI: el juego empaqueta su GUI en %p (%llu bytes de vértices) y %p (%llu de índices); cada draw lleva su copia\n",
                static_cast<const void*>(v), static_cast<unsigned long long>(vn), static_cast<const void*>(i),
                static_cast<unsigned long long>(in));
    return true;
}
bool gui_ring_mode() {
    const uint8_t *v = nullptr, *i = nullptr;
    size_t vn = 0, in = 0;
    return gui_cpu_ring(&v, &vn, &i, &in);
}
bool gui_staging_off() {
    static const bool off = NVN_FLAG("sin_copia_gui");
    return off || gui_blind();
}
}  // namespace nvn

void nvnQueueSubmitCommands(void* queue, int count, const uint64_t* handles) {
    if (!g_queues.get(queue)) return;
    std::vector<const nvn::CommandList*> lists;
    bool capture = false;
    for (int k = 0; k < count; k++)
        if (handles[k]) {
            lists.push_back(reinterpret_cast<const nvn::CommandList*>(handles[k]));
            capture = capture || lists.back()->cpu_capture;
        }
    // DEPURACIÓN (sonda de índices): the same draws' indices as the game hands them over.
    for (const nvn::CommandList* list : lists)
        for (const nvn::Command& c : list->commands)
            if (const auto* d = std::get_if<nvn::cmd::Draw>(&c); d && d->index_type >= 0 && !d->indirect)
                nvn::probe_indices("enviado", d->index_address, d->index_type, d->count, d->base_vertex);
    gui_staging_upload(lists);
    const auto diag_t0 = std::chrono::steady_clock::now();
    nvn::execute(lists);
    if (diag_syncs())
        NVN_LOG("[sync] %.2f hilo %d: SubmitCommands -> envío %llu (%zu listas), %.2f ms dentro\n", diag_ms(), gettid(),
                static_cast<unsigned long long>(nvn::last_submit()), lists.size(), ms_since(diag_t0));
    // Una lista pinta la textura de captura que la CPU leerá de su memoria unos ticks después sin ningún sync (ver
    // CommandList::cpu_capture): la reproducción y la GPU se esperan aquí. Una parada por captura (al guardar la partida).
    // <datos>/captura_sin_espera lo quita.
    if (capture && !NVN_FLAG("captura_sin_espera")) {
        const auto t0 = std::chrono::steady_clock::now();
        nvn::wait_idle();
        static int logged = 0;
        if (nvn::first_times(logged, 8) || NVN_FLAG("diag_miniatura"))
            NVN_LOG("captura: espera a la reproducción y a la GPU, %.1f ms\n",
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
}
// Mandar a la GPU lo enviado: SubmitCommands ya lo pasa a la cola de envíos, que lo reproduce en cuanto puede.
void nvnQueueFlush(void*) {}
void nvnQueueFinish(void*) {
    static int logged = 0;  // DEPURACIÓN (miniatura de la partida)
    if (nvn::first_times(logged, 20) || NVN_FLAG("diag_miniatura")) NVN_LOG("nvnQueueFinish (envío %llu)\n", static_cast<unsigned long long>(nvn::last_submit()));
    nvn::wait_idle();
}
void nvnQueueFenceSync(void*, void* sync, int, int) {
    nvn::sync_signal_at(sync, nvn::last_submit());
    if (diag_syncs())
        NVN_LOG("[sync] %.2f hilo %d: QueueFenceSync %p -> envío %llu\n", diag_ms(), gettid(), sync,
                static_cast<unsigned long long>(nvn::last_submit()));
}
// Espera de la GPU a un sync: un NVNsync solo lo señala un FenceSync de esta misma cola (no hay más colas ni syncs de
// otras APIs), así que lo enviado antes ya va antes en el orden. NVN_TRUE: la espera quedó puesta.
nvn::Boolean nvnQueueWaitSync(void*, const void*) { return 1; }

void nvnQueuePresentTexture(void*, void* window, int index) {
    // El hilo principal del juego lo crea el loader, no nn::os, y no tiene nombre del juego: se le reconoce por
    // ser el que presenta (y envía los comandos). Es crítico como MainDraw y NvnSubmit.
    thread_local bool pinned = false;
    if (!pinned) {
        pinned = true;
        nvn::pin_critical_thread();
    }
    nvn::refresh_critical_threads();
    nvn::perf_hint_frame(nvn::frame_period_ns());
    nvn::note_game_present();  // el número de frame del juego (reproducción en diferido: commands.h)
    nnsdk::frame_queued();     // y el de nn::vi (ListFrameHistory)
    const auto diag_t0 = std::chrono::steady_clock::now();
    if (nvn::Window* w = nvn::g_windows.get(window)) nvn::queue_present(*w, index);
    if (diag_syncs())
        NVN_LOG("[sync] %.2f hilo %d: PresentTexture índice %d (frame %u del juego), %.2f ms dentro\n", diag_ms(), gettid(), index,
                nvn::game_frame(), ms_since(diag_t0));
}

// NVNeventBuilder: dónde vive el valor del evento (pool + offset). Xenoblade lo lee de vuelta con GetMemoryOffset;
// los eventos en sí (Signal/Wait en la cola) no los usa.
struct EventBuilderDesc {
    void* pool;
    int64_t offset;
};
void nvnEventBuilderSetDefaults(EventBuilderDesc* b) { *b = {}; }
void nvnEventBuilderSetStorage(EventBuilderDesc* b, void* pool, int64_t offset) {
    b->pool = pool;
    b->offset = offset;
}
void* nvnEventBuilderGetStorage(const EventBuilderDesc* b, int64_t* offset) {
    if (offset) *offset = b->offset;
    return b->pool;
}
void* nvnEventBuilderGetMemoryPool(const EventBuilderDesc* b) { return b->pool; }
int64_t nvnEventBuilderGetMemoryOffset(const EventBuilderDesc* b) { return b->offset; }

nvn::Boolean nvnEventInitialize(void* event, const EventBuilderDesc* b) {
    nvn::MemoryPool* pool = b ? nvn::g_memory_pools.get(b->pool) : nullptr;
    if (!pool || !pool->storage || b->offset < 0 || static_cast<size_t>(b->offset) + 4 > pool->size) {
        NVN_LOG("evento %p sobre un memory pool desconocido %p (+%lld)\n", event, b ? b->pool : nullptr,
                static_cast<long long>(b ? b->offset : 0));
        return 0;
    }
    Event& e = g_events.create(event);
    e.value = reinterpret_cast<uint32_t*>(pool->storage + b->offset);
    e.pool = b->pool;
    e.offset = b->offset;
    return 1;
}
void nvnEventFinalize(void* event) { g_events.destroy(event); }
uint32_t nvnEventGetValue(const void* event) {
    Event* e = g_events.get(event);
    return e ? __atomic_load_n(e->value, __ATOMIC_ACQUIRE) : 0;
}
// NVNeventSignalMode: WRITE 0, ADD 1. Desde la CPU, al momento.
void nvnEventSignal(void* event, int mode, uint32_t value) {
    if (Event* e = g_events.get(event)) {
        nvn::note_event_signaler(e->value, true);
        nvn::signal_event_value(e->value, mode, value);
    }
}
void* nvnEventGetMemoryPool(const void* event) {
    Event* e = g_events.get(event);
    return e ? e->pool : nullptr;
}
int64_t nvnEventGetMemoryOffset(const void* event) {
    Event* e = g_events.get(event);
    return e ? e->offset : 0;
}

nvn::Boolean nvnSyncInitialize(void* sync, void*) {
    g_syncs.create(sync);
    return 1;
}
void nvnSyncFinalize(void* sync) { g_syncs.destroy(sync); }
// DEPURACIÓN (con <datos>/registro): cuánto espera el juego a sus syncs por segundo y cuántas esperas caducan.
void count_wait(int64_t ns, bool timed_out, uint64_t timeout_ns) {
    static std::mutex m;
    static int64_t window_start = 0, waited = 0;
    static int waits = 0, timeouts = 0;
    static uint64_t last_timeout = 0;
    if (!NVN_FLAG("registro")) return;
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    std::lock_guard lock(m);
    waited += ns, waits++, timeouts += timed_out;
    if (timed_out) last_timeout = timeout_ns;
    if (!window_start) window_start = now;
    if (now - window_start < 1'000'000'000) return;
    NVN_LOG("esperas de syncs: %.0f ms en %d (%d caducadas, plazo %.1f ms)\n", waited / 1e6, waits, timeouts,
            last_timeout / 1e6);
    window_start = now, waited = 0, waits = timeouts = 0;
}
int nvnSyncWait(const void* sync, uint64_t timeout_ns) {
    static int logged = 0;  // DEPURACIÓN (miniatura de la partida)
    if (NVN_FLAG("diag_miniatura") && nvn::first_times(logged, 2000))
        NVN_LOG("nvnSyncWait %p plazo %llu ns (envío %llu)\n", sync, static_cast<unsigned long long>(timeout_ns),
                static_cast<unsigned long long>(nvn::last_submit()));
    Sync* s = g_syncs.get(sync);
    if (!s || !s->submit) return kSyncAlreadySignaled;
    const uint64_t submit = s->submit;
    // Con devoluciones de render targets a la memoria del juego pendientes (miniatura de la partida: el juego lee la textura
    // desde la CPU unos ticks después, sin ningún sync propio), el sync de la ventana espera también a la GPU.
    const bool forced = s->replay_only && nvn::cpu_rt_pending() > 0;
    if (forced && NVN_FLAG("diag_miniatura")) NVN_LOG("nvnSyncWait: espera a la GPU forzada por %d devoluciones pendientes\n", nvn::cpu_rt_pending());
    auto wait = s->replay_only && !forced ? nvn::wait_replayed : nvn::wait_submit;
    const bool diag = diag_syncs();
    const uint64_t diag_last = diag ? nvn::last_submit() : 0, diag_replayed = diag ? nvn::replayed_ticket() : 0;
    // Un hilo que espera de verdad (con plazo) a un fence del juego está liberando lo que ese envío usaba: Unreal Engine 5
    // lo hace en su RHIInterruptThread (main+0x1443c20: SyncWait sin plazo por cada envío y luego suelta sus recursos).
    // Se apunta para que nvnMemoryPoolFinalize no espere a envíos posteriores (thread_completion_ticket, commands.h).
    const bool completion = !s->replay_only && timeout_ns != 0;
    if (wait(submit, 0)) {
        if (completion) nvn::note_thread_completion(submit);
        if (diag)
            NVN_LOG("[sync] %.2f hilo %d: SyncWait %p (%s, envío %llu; último %llu, reproducido %llu) plazo %.1f ms: ya señalado\n",
                    diag_ms(), gettid(), sync, s->replay_only ? "ventana" : "fence", static_cast<unsigned long long>(submit),
                    static_cast<unsigned long long>(diag_last), static_cast<unsigned long long>(diag_replayed),
                    std::min<uint64_t>(timeout_ns, 1ull << 40) / 1e6);
        return kSyncAlreadySignaled;
    }
    const auto start = std::chrono::steady_clock::now();
    bool ok = wait(submit, timeout_ns);
    // MH Stories 3: the game waits for each frame's GPU work with a 15 s plazo and aborts when two such waits run out
    // (main+0x2e7338: nvnSyncWait 15 s, then the Renderer::Delay watchdog at main+0x2e790c). On the Switch that only
    // means a hung GPU; here a submit that translates big shaders and builds their pipelines (entering the world: four
    // compute shaders of 100 000+ words, spirv-opt 3-4 s each, pipelines up to 1.5 s) runs past it with nothing wrong.
    // So a long plazo (1 s or more) that runs out is waited again, up to 2 minutes in all, as the console's GPU would
    // have got there; only then is it reported. <data>/plazo_juego: the game's plazo as it is.
    if (!ok && timeout_ns >= 1'000'000'000ull && timeout_ns < (1ull << 62) && !NVN_FLAG("plazo_juego")) {
        for (int extra = 0; !ok && extra < 8; extra++) {
            static std::atomic<int> told{0};
            if (told.fetch_add(1) < 8)
                NVN_LOG("nvnSyncWait: el envío %llu no acabó en %.0f s (traducciones y pipelines); se espera más (%d)\n",
                        static_cast<unsigned long long>(submit), timeout_ns / 1e9, extra + 1);
            ok = wait(submit, 15'000'000'000ull);
        }
    }
    if (ok && completion) nvn::note_thread_completion(submit);
    count_wait((std::chrono::steady_clock::now() - start).count(), !ok, timeout_ns);
    if (diag)
        NVN_LOG("[sync] %.2f hilo %d: SyncWait %p (%s, envío %llu; último %llu, reproducido %llu) plazo %.1f ms: esperó %.2f ms%s\n",
                diag_ms(), gettid(), sync, s->replay_only ? "ventana" : "fence", static_cast<unsigned long long>(submit),
                static_cast<unsigned long long>(diag_last), static_cast<unsigned long long>(diag_replayed),
                std::min<uint64_t>(timeout_ns, 1ull << 40) / 1e6, ms_since(start), ok ? "" : " y caducó");
    return ok ? kSyncConditionSatisfied : kSyncTimeoutExpired;
}

// La siguiente textura de la ventana, rotando por las activas (SetNumActiveTextures; 0: todas). NVNwindowAcquireTextureResult
// y NVNqueueAcquireTextureResult: SUCCESS 0, NATIVE_ERROR 1.
static int acquire_window_texture(void* window, int* index) {
    nvn::Window* w = nvn::g_windows.get(window);
    if (!w || w->textures.empty() || !index) return 1;
    const int count = static_cast<int>(w->textures.size());
    const int active = w->num_active > 0 ? std::min(w->num_active, count) : count;
    if (w->next_texture >= active) w->next_texture = 0;
    *index = w->next_texture;
    w->next_texture = (w->next_texture + 1) % active;
    return kWindowAcquireSuccess;
}
// El sync (textureAvailableSync) se señala cuando la textura está libre. Antes se ignoraba y Xenoblade, que le pasa el mismo
// sync al que acaba de hacer FenceSync (grlib::CGLibDisplay::renderWindow, main+0x728360: FenceSync, PresentTexture y
// AcquireTexture) y lo espera al empezar el frame siguiente (CGLibDisplay::swapChain, main+0x72c180, desde
// ml::DevGraphNx::renderSyncSys), esperaba a que la GPU acabara el frame: el siguiente no se grababa ni se traducía
// hasta entonces, y en el campo la GPU se quedaba ~8,3 ms por frame esperando al primer envío (36 ms por frame con 28 de
// GPU). Activo: la textura está libre cuando el ejecutor ha reproducido todo lo enviado (en la GPU, lo de después ya va
// detrás en la cola, y el presentar la copia en orden); la GPU sigue con ese frame mientras el juego graba el siguiente.
// Medido en Colonia 9: de 26,9 a 30,1 fps. <datos>/sin_solapar_frame (en vivo): como antes (el sync se queda con su
// FenceSync y el juego espera a la GPU).
int nvnWindowAcquireTexture(void* window, void* sync, int* index) {
    const int r = acquire_window_texture(window, index);
    if (sync && !NVN_FLAG("sin_solapar_frame")) {
        Sync* s = g_syncs.get(sync);
        if (!s) s = &g_syncs.create(sync);
        s->submit = nvn::last_submit();
        s->replay_only = true;
    }
    if (diag_syncs())
        NVN_LOG("[sync] %.2f hilo %d: AcquireTexture -> índice %d, sync %p envío %llu (último %llu)\n", diag_ms(), gettid(),
                index ? *index : -1, sync, static_cast<unsigned long long>(sync && g_syncs.get(sync) ? g_syncs.get(sync)->submit : 0),
                static_cast<unsigned long long>(nvn::last_submit()));
    return r;
}
// Como el de la ventana, pero la espera a que la textura esté libre la hace la cola: aquí no hay que esperar (presentar
// copia la textura al swapchain en orden con los envíos).
int nvnQueueAcquireTexture(void*, void* window, int* index) { return acquire_window_texture(window, index); }

// NVNqueueGetErrorResult: 0 = GPU_NO_ERROR (los errores de Vulkan van al log, no al juego).
int nvnQueueGetError(void*, void*) { return 0; }
// Memoria propia de la cola (la de SetQueueMemory) usada desde el último reinicio: la nuestra no usa nada de ella (lo
// grabado vive en las listas y los envíos en la cola de envíos), así que lo usado es 0 de verdad y no hay qué reiniciar.
size_t nvnQueueGetTotalCommandMemoryUsed(void*) { return 0; }
size_t nvnQueueGetTotalComputeMemoryUsed(void*) { return 0; }
size_t nvnQueueGetTotalControlMemoryUsed(void*) { return 0; }
void nvnQueueResetMemoryUsageCounts(void*) {}
// Etiquetas para herramientas de depuración de GPU: sin VK_EXT_debug_utils en el Adreno no hay quien las lea.
void nvnQueueSetDebugLabel(void*, const char*) {}
void nvnSyncSetDebugLabel(void*, const char*) {}
// Interoperabilidad con OpenGL y con los syncs de NvRm (el driver de Tegra): en Android no hay ni un contexto GL del juego
// ni NvRm, así que no se pueden crear ni importar. NVN_FALSE (o nulo): no se hizo.
nvn::Boolean nvnSyncCreateGLSync(const void*, uint64_t*) { return 0; }
nvn::Boolean nvnSyncInitializeFromFencedGLSync(void*, void*, const void*, int*) { return 0; }
nvn::Boolean nvnSyncInitializeFromNvRmSyncNVX(void*, void*, const void*) { return 0; }
nvn::Boolean nvnSyncGetNvRmSyncNVX(const void*, void*) { return 0; }

}  // extern "C"

void nvn::signal_event_value(uint32_t* value, int mode, uint32_t v) {
    if (!value) return;
    if (mode == 1)
        __atomic_fetch_add(value, v, __ATOMIC_ACQ_REL);
    else
        __atomic_store_n(value, v, __ATOMIC_RELEASE);
}
namespace {
std::mutex g_signalers_m;
std::unordered_set<const uint32_t*> g_signalers, g_cpu_signalers;
}  // namespace
void nvn::note_event_signaler(const uint32_t* value, bool cpu) {
    if (!value) return;
    std::lock_guard lock(g_signalers_m);
    g_signalers.insert(value);
    if (cpu) g_cpu_signalers.insert(value);
}
bool nvn::event_has_signaler(const uint32_t* value) {
    std::lock_guard lock(g_signalers_m);
    return g_signalers.count(value) != 0;
}
bool nvn::event_has_cpu_signaler(const uint32_t* value) {
    std::lock_guard lock(g_signalers_m);
    return g_cpu_signalers.count(value) != 0;
}
uint32_t* nvn::event_value(const void* event) {
    Event* e = g_events.get(event);
    return e ? e->value : nullptr;
}

void nvn::sync_signal_at(void* sync, uint64_t submit) {
    Sync* s = g_syncs.get(sync);
    if (!s) s = &g_syncs.create(sync);
    s->submit = submit;
    s->replay_only = false;
    if (diag_syncs())
        NVN_LOG("[sync] %.2f hilo %d: sync %p señalado por el envío %llu\n", diag_ms(), gettid(), sync,
                static_cast<unsigned long long>(submit));
}

NVN_PROC(nvnQueueBuilderSetDefaults);
NVN_PROC(nvnQueueBuilderSetDevice);
NVN_PROC(nvnQueueBuilderSetFlags);
NVN_PROC(nvnQueueBuilderSetCommandMemorySize);
NVN_PROC(nvnQueueBuilderSetComputeMemorySize);
NVN_PROC(nvnQueueBuilderSetControlMemorySize);
NVN_PROC(nvnQueueBuilderSetCommandFlushThreshold);
NVN_PROC(nvnQueueBuilderGetQueueMemorySize);
NVN_PROC(nvnQueueBuilderSetQueueMemory);
NVN_PROC(nvnQueueInitialize);
NVN_PROC(nvnQueueFinalize);
NVN_PROC(nvnQueueSubmitCommands);
NVN_PROC(nvnQueueFlush);
NVN_PROC(nvnQueueFinish);
NVN_PROC(nvnQueueFenceSync);
NVN_PROC(nvnQueueWaitSync);
NVN_PROC(nvnQueuePresentTexture);
NVN_PROC(nvnSyncInitialize);
NVN_PROC(nvnEventBuilderSetDefaults);
NVN_PROC(nvnEventBuilderSetStorage);
NVN_PROC(nvnEventBuilderGetStorage);
NVN_PROC(nvnEventBuilderGetMemoryPool);
NVN_PROC(nvnEventBuilderGetMemoryOffset);
NVN_PROC(nvnSyncFinalize);
NVN_PROC(nvnSyncWait);
NVN_PROC(nvnWindowAcquireTexture);
NVN_PROC(nvnQueueGetError);
NVN_PROC(nvnQueueSetDebugLabel);
NVN_PROC(nvnSyncSetDebugLabel);
NVN_PROC(nvnQueueBuilderSetQueuePriority);
NVN_PROC(nvnQueueBuilderGetQueuePriority);
NVN_PROC(nvnQueueBuilderGetDevice);
NVN_PROC(nvnQueueBuilderGetFlags);
NVN_PROC(nvnQueueBuilderGetCommandMemorySize);
NVN_PROC(nvnQueueBuilderGetComputeMemorySize);
NVN_PROC(nvnQueueBuilderGetControlMemorySize);
NVN_PROC(nvnQueueBuilderGetCommandFlushThreshold);
NVN_PROC(nvnQueueBuilderGetMemory);
NVN_PROC(nvnQueueBuilderGetMemorySize);
NVN_PROC(nvnQueueAcquireTexture);
NVN_PROC(nvnQueueGetTotalCommandMemoryUsed);
NVN_PROC(nvnQueueGetTotalComputeMemoryUsed);
NVN_PROC(nvnQueueGetTotalControlMemoryUsed);
NVN_PROC(nvnQueueResetMemoryUsageCounts);
NVN_PROC(nvnEventInitialize);
NVN_PROC(nvnEventFinalize);
NVN_PROC(nvnEventGetValue);
NVN_PROC(nvnEventSignal);
NVN_PROC(nvnEventGetMemoryPool);
NVN_PROC(nvnEventGetMemoryOffset);
NVN_PROC(nvnSyncCreateGLSync);
NVN_PROC(nvnSyncInitializeFromFencedGLSync);
NVN_PROC(nvnSyncInitializeFromNvRmSyncNVX);
NVN_PROC(nvnSyncGetNvRmSyncNVX);
