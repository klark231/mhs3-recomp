// nvnCommandBuffer*: graba los comandos en una CommandList propia (commands.h). La memoria de
// comandos y de control que aporta el juego no se usa; el handle que recibe es el puntero a la lista.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <thread>
#include <utility>
#include <vector>

#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#include "nnsdk/nvn/commands.h"
#include "nnsdk/watch.h"
#include "nnsdk/runtime.h"
#include "nnsdk/nvn/flags.h"
#include "nnsdk/nvn/nvn.h"

using namespace nvn;

namespace {

// El NVNtexture que pasa el juego, o el original si es una copia de su struct: nvnTextureInitialize deja una marca y la
// dirección del original en los primeros 16 bytes (texture.cpp). Unity (Disco Elysium) copia los NVNtexture de la
// ventana y dibuja la composición final en la copia; sin esto, el destino no estaba registrado y salía negro.
Texture* texture_of(const void* p) { return nvn::texture_lookup(p); }
}  // namespace

Texture* nvn::texture_lookup(const void* p) {
    if (!p) return nullptr;
    if (Texture* t = g_textures.get(p)) return t;
    uint64_t tag[2];
    memcpy(tag, p, sizeof tag);
    if (tag[0] != nvn::kTextureTag) return nullptr;
    Texture* t = g_textures.get(reinterpret_cast<const void*>(tag[1]));
    static int logged = 0;
    if (t && nvn::first_times(logged, 8))
        NVN_LOG("textura %p: copia del NVNtexture %p (%ux%u formato %#x)\n", p, reinterpret_cast<const void*>(tag[1]),
                t->desc.width, t->desc.height, t->desc.format);
    return t;
}

namespace {

// Las listas grabadas viven hasta que el juego recicla la memoria de control en la que (en NVN) estaría
// su handle: al volver a dar esa memoria con AddControlMemory, sus handles dejan de ser válidos y se
// liberan. Antes no se liberaban nunca: ~4 MB/s de fuga y Android acababa matando el juego.
struct Recorded {
    const uint8_t* control;  // memoria de control vigente al grabarla
    CommandList* list;
};
struct CommandBuffer {
    CommandList* recording = nullptr;
    const uint8_t* control = nullptr;
    size_t control_size = 0;
    std::vector<Recorded> lists;
    size_t last_size = 0;  // comandos de su última grabación: qué lista del pool le viene bien
    // La memoria de comandos que da el juego (AddCommandMemory) no se usa, pero se lleva la cuenta como si se usara: 16
    // bytes por comando, como GetCommandMemoryUsed. command_base: comandos grabados en su vida al darla.
    size_t command_size = 0, command_base = 0;
    size_t recorded_total = 0;  // comandos de todas sus grabaciones terminadas
    // SetMemoryCallback*: el juego da más memoria cuando se le acaba. Aquí nunca se acaba (lo grabado va en nuestras
    // listas), así que se guarda para los getters y no se llama.
    void* memory_callback = nullptr;
    void* memory_callback_data = nullptr;
    bool command_callback_enabled = true;
    // SetCopyRowStride / SetCopyImageStride: zancadas del buffer en las copias entre buffer y textura (0: compacto).
    int64_t copy_row_stride = 0, copy_image_stride = 0;
    uint32_t created_frame = 0, begin_frame = 0;  // DEPURACIÓN: frame del juego en que se creó y en que grabó por última vez
};
std::atomic<int64_t> g_live_lists{0};
// Protege las `lists` de todos los command buffers: AddControlMemory suelta listas de cualquiera de ellos (el pool de
// memoria de control de Unity 2022 es común) mientras otros hilos graban en los suyos. Orden: este y luego el de
// g_command_buffers (find_if).
std::mutex g_lists_mutex;

Objects<CommandBuffer> g_command_buffers;

// --- Búsqueda del command buffer ---
// record() se llama 33-40k veces por frame y cada vez buscaba el command buffer (mutex + hash). Cada hilo
// recuerda el último que usó; g_generation cambia al inicializar o finalizar cualquiera, así que una dirección
// reutilizada nunca encuentra el objeto viejo. Interruptor sin_cache_cb (se mira en BeginRecording): buscarlo
// cada vez, como antes.
std::atomic<uint64_t> g_generation{1};
std::atomic<bool> g_cache_enabled{true};
struct LastBuffer {
    const void* key = nullptr;
    CommandBuffer* cb = nullptr;
    uint64_t generation = 0;
};
thread_local LastBuffer t_last;

CommandBuffer* find(const void* cmd) {
    if (!g_cache_enabled.load(std::memory_order_relaxed)) return g_command_buffers.get(cmd);
    const uint64_t generation = g_generation.load(std::memory_order_acquire);
    if (t_last.key == cmd && t_last.generation == generation) return t_last.cb;
    CommandBuffer* cb = g_command_buffers.get(cmd);
    t_last = {cmd, cb, generation};
    return cb;
}

CommandList* recording(void* cmd) {
    CommandBuffer* cb = find(cmd);
    return cb ? cb->recording : nullptr;
}

// --- Listas recicladas ---
// Una lista grande (~35k comandos, 11-14 MB) crecía desde vacía en cada BeginRecording: realloc por
// duplicación, fallos de página y munmap al borrarla, ~5 % de la CPU. Las que la cola ya reprodujo vuelven
// aquí (recycle_command_list) y BeginRecording reutiliza su memoria: clear() conserva la capacidad y, con
// Command trivial, no recorre los comandos. Cada command buffer pide una lista del tamaño de su última
// grabación; si aun así se llena, se pasa a una mayor del pool (grow) en vez de realojar. Se guardan como mucho
// kPoolLists listas y kPoolBytes; lo que sobra se borra al grabar, fuera de cualquier mutex de la cola.
// Interruptor sin_reciclar (se mira en BeginRecording): una lista nueva en cada grabación, que crece sola, y
// delete al soltarla, como antes.
constexpr size_t kPoolLists = 64, kPoolBytes = size_t{64} << 20;
std::mutex g_pool_mutex;
std::vector<CommandList*> g_pool;
size_t g_pool_bytes = 0;  // capacidad de las listas del pool
std::atomic<bool> g_recycle{true};

size_t capacity_bytes(const CommandList& list) { return list.commands.capacity() * sizeof(Command); }

// La lista del pool que mejor le viene a una grabación de unos `hint` comandos: la más pequeña en la que
// caben o, si no cabe en ninguna, la más grande. nullptr si el pool está vacío.
CommandList* take_list(size_t hint) {
    // ¿Le viene mejor una lista de capacidad a que una de capacidad b?
    auto better = [hint](size_t a, size_t b) {
        if ((a >= hint) != (b >= hint)) return a >= hint;  // gana la que tiene sitio
        return a >= hint ? a < b : a > b;                 // la más justa; sin sitio, la más grande
    };
    std::vector<CommandList*> excess;
    CommandList* best = nullptr;
    {
        std::lock_guard lock(g_pool_mutex);
        if (!g_pool.empty()) {
            size_t pick = 0;
            for (size_t k = 1; k < g_pool.size(); k++)
                if (better(g_pool[k]->commands.capacity(), g_pool[pick]->commands.capacity())) pick = k;
            best = g_pool[pick];
            g_pool[pick] = g_pool.back();
            g_pool.pop_back();
            g_pool_bytes -= capacity_bytes(*best);
        }
        // Lo que pase del tope: primero las más pequeñas (por número), luego las más grandes (por memoria).
        while (g_pool.size() > kPoolLists || g_pool_bytes > kPoolBytes) {
            const bool by_count = g_pool.size() > kPoolLists;
            size_t victim = 0;
            for (size_t k = 1; k < g_pool.size(); k++) {
                const size_t cap = g_pool[k]->commands.capacity(), victim_cap = g_pool[victim]->commands.capacity();
                if (by_count ? cap < victim_cap : cap > victim_cap) victim = k;
            }
            excess.push_back(g_pool[victim]);
            g_pool_bytes -= capacity_bytes(*g_pool[victim]);
            g_pool[victim] = g_pool.back();
            g_pool.pop_back();
        }
    }
    for (CommandList* list : excess) delete list;
    return best;
}

void drain_pool() {
    std::vector<CommandList*> lists;
    {
        std::lock_guard lock(g_pool_mutex);
        lists.swap(g_pool);
        g_pool_bytes = 0;
    }
    for (CommandList* list : lists) delete list;
}

CommandList* new_list(size_t hint) {
    if (!g_recycle.load(std::memory_order_relaxed)) {
        drain_pool();  // lo que volviera mientras se apagaba
        return new CommandList;
    }
    if (CommandList* list = take_list(hint)) {
        list->commands.clear();
        list->spilled.clear();
        list->reset_inline();
        list->texture_refs.clear();  // recycle_command_list ya soltó las de una lista sin enviar
        list->submitted = false;
        return list;
    }
    return new CommandList;  // pool vacío (al arrancar): crece sola
}

// La lista que se graba está llena: se pasa a una mayor del pool (su memoria ya está en uso: sin fallos de
// página ni munmap) copiando lo grabado, que es trivial de copiar. Si no hay ninguna mayor, el vector crece
// como siempre. La lista (el handle) es la misma: solo cambia su memoria.
void grow(CommandList& list) {
    if (!g_recycle.load(std::memory_order_relaxed)) return;
    const size_t size = list.commands.size();
    CommandList* bigger = take_list(2 * size + 64);
    if (!bigger) return;
    if (bigger->commands.capacity() > size) {
        bigger->commands.clear();
        bigger->commands.insert(bigger->commands.end(), list.commands.begin(), list.commands.end());
        std::swap(list.commands, bigger->commands);  // `bigger` se queda la memoria pequeña
    }
    bigger->spilled.clear();  // lo de su grabación anterior (la de `list` sigue en `list`)
    recycle_command_list(bigger);
}

// Se construye directamente en la lista (sin un Command temporal de 344 bytes que luego se mueve).
template <typename T>
void add(CommandList& list, T&& c) {
    if (list.commands.size() == list.commands.capacity()) [[unlikely]]
        grow(list);
    list.commands.emplace_back(std::in_place_type<std::decay_t<T>>, std::forward<T>(c));
}
template <typename T>
void record(void* cmd, T&& c) {
    if (CommandList* list = recording(cmd)) add(*list, std::forward<T>(c));
}

// Copia count elementos a la SmallVector del comando (lo que no quepa, a memoria de la lista).
using RangeList = decltype(cmd::BindUniformBuffers::ranges);
static_assert(std::is_same_v<RangeList, decltype(cmd::BindVertexBuffers::ranges)>);
using AttribList = decltype(cmd::BindVertexAttribs::attribs);
using StreamList = decltype(cmd::BindVertexStreams::streams);
template <typename V, typename T>
V items(CommandList& list, const T* p, int count) {
    const size_t n = count > 0 && p ? static_cast<size_t>(count) : 0;
    static int logged = 0;  // DEPURACIÓN: si salen a menudo, la capacidad de dentro se queda corta
    if (n > V::inline_capacity() && logged < 5) {
        logged++;
        NVN_LOG("lista de %zu elementos de %zu bytes fuera del comando (caben %zu)\n", n, sizeof(T),
                V::inline_capacity());
    }
    return V(p, n, [&](size_t bytes) { return list.spill(bytes); });
}

TextureViewDesc view_of(const void* view) {
    return view ? *static_cast<const TextureViewDesc*>(view) : TextureViewDesc{};
}

// Reproducción en diferido: el comando que se va a grabar nombra esta textura por puntero. La lista lo apunta (al enviarse
// le pondrá su ticket) y la textura cuenta un comando grabado más sin enviar (ver replay_barrier en commands.h).
Texture* use(void* cmd, Texture* t) {
    if (!t) return t;
    if (CommandList* list = recording(cmd)) {
        list->texture_refs.push_back(t);
        __atomic_fetch_add(&t->open_refs, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&t->record_frame, nvn::game_frame(), __ATOMIC_RELAXED);
    }
    return t;
}

// Borrado de una región de una textura: el color son 4 valores de 32 bits (float, int o uint) que se guardan tal cual.
void clear_texture(void* cmd, const void* texture, const void* view, const CopyRegion* region, const void* color, int mask) {
    if (!texture || !region || !color) return;
    cmd::ClearTexture c{};
    c.texture = texture_of(texture);
    c.view = view_of(view);
    c.region = *region;
    memcpy(c.color, color, sizeof c.color);
    c.mask = mask;
    if (c.texture) use(cmd, c.texture), record(cmd, c);
}

}  // namespace

void nvn::recycle_command_list(CommandList* list) {
    if (!list) return;
    nvn::note_list_dropped(*list);  // si nunca se envió, sus texturas dejan de contarla
    if (!g_recycle.load(std::memory_order_relaxed) || list->commands.capacity() == 0) {  // sin memoria: no sirve
        delete list;
        return;
    }
    std::lock_guard lock(g_pool_mutex);
    g_pool.push_back(list);
    g_pool_bytes += capacity_bytes(*list);
}

extern "C" {

std::atomic<uint64_t> g_cb_initialized{0}, g_cb_finalized{0};  // DEPURACIÓN: para la línea de listas vivas
nvn::Boolean nvnCommandBufferInitialize(void* cmd, void*) {
    g_cb_initialized.fetch_add(1, std::memory_order_relaxed);
    g_command_buffers.create(cmd).created_frame = nvn::game_frame();
    g_generation.fetch_add(1, std::memory_order_acq_rel);  // tras crearlo: lo que se recordara de esta dirección ya no vale
    return 1;
}
void nvnCommandBufferFinalize(void* cmd) {
    g_cb_finalized.fetch_add(1, std::memory_order_relaxed);
    if (CommandBuffer* cb = g_command_buffers.get(cmd)) {
        std::vector<Recorded> lists;
        {
            std::lock_guard lock(g_lists_mutex);
            lists.swap(cb->lists);
        }
        for (Recorded& r : lists) release_command_list(r.list);
        g_live_lists -= static_cast<int64_t>(lists.size());
        recycle_command_list(cb->recording);  // a medio grabar: nunca llegó a la cola
        cb->recording = nullptr;
    }
    g_command_buffers.destroy(cmd);
    g_generation.fetch_add(1, std::memory_order_acq_rel);  // tras destruirlo: ninguna búsqueda posterior lo recuerda
}
// Un trozo nuevo de memoria de comandos: lo usado se cuenta desde aquí (ver CommandBuffer::command_size).
void nvnCommandBufferAddCommandMemory(void* cmd, void*, int64_t, size_t size) {
    CommandBuffer* cb = g_command_buffers.get(cmd);
    if (!cb) return;
    cb->command_size = size;
    cb->command_base = cb->recorded_total + (cb->recording ? cb->recording->commands.size() : 0);
}
void nvnCommandBufferAddControlMemory(void* cmd, void* memory, size_t size) {
    CommandBuffer* cb = g_command_buffers.get(cmd);
    if (!cb) return;
    // Esa memoria vuelve a usarse: los handles que había en ella dejan de valer, los grabara el command buffer que los
    // grabara (Unity 2022 pasa los trozos de un command buffer a otro).
    const auto* begin = static_cast<const uint8_t*>(memory);
    std::vector<CommandList*> dead;
    {
        std::lock_guard lock(g_lists_mutex);
        g_command_buffers.find_if([&](const void*, CommandBuffer& b) {
            for (size_t k = 0; k < b.lists.size();) {
                const uint8_t* c = b.lists[k].control;
                if (c && c >= begin && c < begin + size) {
                    dead.push_back(b.lists[k].list);
                    b.lists[k] = b.lists.back();
                    b.lists.pop_back();
                } else {
                    k++;
                }
            }
            return false;
        });
        cb->control = begin;
        cb->control_size = size;
    }
    for (CommandList* list : dead) release_command_list(list);
    g_live_lists -= static_cast<int64_t>(dead.size());
}
// Lo que queda del último trozo de memoria de comandos y de control, con la misma cuenta que Get*MemoryUsed (16 bytes por
// comando, 64 por lista). Nada se graba en esa memoria, así que quedarse sin ella no para la grabación.
size_t nvnCommandBufferGetCommandMemoryFree(const void* cmd) {
    const CommandBuffer* cb = find(cmd);
    if (!cb) return 0;
    const size_t total = cb->recorded_total + (cb->recording ? cb->recording->commands.size() : 0);
    const size_t used = (total - std::min(cb->command_base, total)) * 16;
    return cb->command_size > used ? cb->command_size - used : 0;
}
size_t nvnCommandBufferGetControlMemoryFree(const void* cmd) {
    const CommandBuffer* cb = find(cmd);
    if (!cb) return 0;
    std::lock_guard lock(g_lists_mutex);
    size_t lists = cb->recording ? 1 : 0;
    for (const Recorded& r : cb->lists) lists += r.control == cb->control;
    const size_t used = lists * 64;
    return cb->control_size > used ? cb->control_size - used : 0;
}
size_t nvnCommandBufferGetCommandMemorySize(const void* cmd) {
    const CommandBuffer* cb = find(cmd);
    return cb ? cb->command_size : 0;
}
size_t nvnCommandBufferGetControlMemorySize(const void* cmd) {
    const CommandBuffer* cb = find(cmd);
    return cb ? cb->control_size : 0;
}
// Memoria usada desde que el juego dio la de control: 16 bytes de comandos por comando grabado y 64 de control por
// lista, 0 si no hay nada grabado. Xenoblade (grlib::CGLibCmdBuffer::end, main+0x70b220) guarda las dos tras
// EndRecording y solo llama (CallCommands) o envía la lista si alguna no es 0: con 0 fijo no dibujaba nada (pantalla
// negra a 30 fps con audio).
size_t nvnCommandBufferGetCommandMemoryUsed(const void* cmd) {
    const CommandBuffer* cb = find(cmd);
    if (!cb) return 0;
    std::lock_guard lock(g_lists_mutex);
    size_t n = cb->recording ? cb->recording->commands.size() : 0;
    for (const Recorded& r : cb->lists) n += r.list->commands.size();
    return n * 16;
}
size_t nvnCommandBufferGetControlMemoryUsed(const void* cmd) {
    const CommandBuffer* cb = find(cmd);
    if (!cb || nvnCommandBufferGetCommandMemoryUsed(cmd) == 0) return 0;
    std::lock_guard lock(g_lists_mutex);
    return (cb->lists.size() + (cb->recording ? 1 : 0)) * 64;
}
void nvnCommandBufferSetMemoryCallback(void* cmd, void* callback) {
    if (CommandBuffer* cb = g_command_buffers.get(cmd)) cb->memory_callback = callback;
    static int logged = 0;  // DEPURACIÓN (Castlevania)
    if (logged++ < 16) NVN_LOG("SetMemoryCallback cb %p fn %p\n", cmd, callback);
}
void nvnCommandBufferSetMemoryCallbackData(void* cmd, void* data) {
    if (CommandBuffer* cb = g_command_buffers.get(cmd)) cb->memory_callback_data = data;
}
void* nvnCommandBufferGetMemoryCallback(const void* cmd) {
    const CommandBuffer* cb = g_command_buffers.get(cmd);
    return cb ? cb->memory_callback : nullptr;
}
void* nvnCommandBufferGetMemoryCallbackData(const void* cmd) {
    const CommandBuffer* cb = g_command_buffers.get(cmd);
    return cb ? cb->memory_callback_data : nullptr;
}
void nvnCommandBufferSetCommandMemoryCallbackEnabled(void* cmd, nvn::Boolean enabled) {
    if (CommandBuffer* cb = g_command_buffers.get(cmd)) cb->command_callback_enabled = enabled != 0;
}

// NVN2 (Switch 2): how the recording is kept (0, the default, is the only mode the game uses so far); commands are
// recorded the same way here whatever it is
void nvnCommandBufferSetRecordingMode(void*, int) {}

void nvnCommandBufferBeginRecording(void* cmd) {
    // Interruptores: una vez por grabación, no por comando.
    const bool recycle = !NVN_FLAG("sin_reciclar");
    g_recycle.store(recycle, std::memory_order_relaxed);
    g_cache_enabled.store(!NVN_FLAG("sin_cache_cb"), std::memory_order_relaxed);
    if (CommandBuffer* cb = find(cmd)) {
        recycle_command_list(cb->recording);  // una grabación sin EndRecording: nunca llegó a la cola
        cb->recording = new_list(cb->last_size);
        cb->begin_frame = nvn::game_frame();
        // Sin memoria de control para otra lista (64 bytes cada una, como GetControlMemoryUsed): en NVN el driver
        // avisa al juego con su callback (evento 1, OUT_OF_CONTROL_MEMORY) y el juego da otro trozo con
        // AddControlMemory. Unity 2022 (Castlevania, main+0xd30ef0) solo da memoria así: 16 352 bytes al crear cada
        // command buffer y luego un trozo de su pool en cada aviso, dejando el viejo a la espera de la GPU para
        // reciclarlo. Sin el aviso nunca volvía a dar memoria, las listas no se soltaban nunca (16 000 en 4 minutos)
        // y Android mataba el juego por memoria. Unity antiguo (Disco Elysium) daba memoria él solo en cada frame.
        // Unreal Engine 5 (Final Fantasy Resonance) no da memoria al crear el command buffer: espera al primer aviso
        // (su callback, main+0x144c698, da un trozo de control con malloc y lo apunta para liberarlo cuando la GPU
        // acabe). Así que el aviso vale también sin ninguna memoria de control todavía.
        if (cb->memory_callback && nvnCommandBufferGetControlMemoryFree(cmd) < 64) {
            using Callback = void (*)(void* cmd, int event, size_t min_size, void* data);
            static std::atomic<int> calls{0};
            const int n = ++calls;
            if (n <= 8 || n % 1000 == 0)
                NVN_LOG("sin memoria de control (cb %p, %zu listas): aviso #%d al juego\n", cmd, cb->lists.size(), n);
            reinterpret_cast<Callback>(cb->memory_callback)(cmd, 1, 64, cb->memory_callback_data);
        }
    }
}
uint64_t nvnCommandBufferEndRecording(void* cmd) {
    CommandBuffer* cb = find(cmd);
    if (!cb || !cb->recording) return 0;
    CommandList* list = cb->recording;
    cb->recording = nullptr;
    cb->last_size = list->commands.size();
    cb->recorded_total += list->commands.size();
    {
        std::lock_guard lock(g_lists_mutex);
        cb->lists.push_back({cb->control, list});
    }
    int64_t live = ++g_live_lists;
    static int64_t next_report = 1000;
    if (live >= next_report) {  // DEPURACIÓN: si esto crece sin parar, hay listas que no se liberan
        NVN_LOG("%lld listas de comandos vivas\n", static_cast<long long>(live));
        next_report *= 2;
        // DEPURACIÓN (Castlevania): qué command buffers las retienen.
        size_t buffers = 0, null_control = 0, most = 0;
        const CommandBuffer* top = nullptr;
        // Edad (frames del juego desde su última grabación) de los que tienen listas: si los viejos se acumulan, el
        // juego no los finaliza ni los reutiliza.
        const uint32_t now = nvn::game_frame();
        size_t age_2 = 0, age_60 = 0, age_600 = 0, age_more = 0;
        uint32_t oldest = 0;
        std::lock_guard lock(g_lists_mutex);
        g_command_buffers.find_if([&](const void*, const CommandBuffer& b) {
            buffers++;
            for (const Recorded& r : b.lists) null_control += r.control == nullptr;
            if (b.lists.size() > most) most = b.lists.size(), top = &b;
            if (!b.lists.empty()) {
                const uint32_t age = now - b.begin_frame;
                (age <= 2 ? age_2 : age <= 60 ? age_60 : age <= 600 ? age_600 : age_more)++;
                oldest = std::max(oldest, age);
            }
            return false;
        });
        NVN_LOG("  con listas, por frames desde su última grabación: %zu de 0-2, %zu de 3-60, %zu de 61-600, %zu de más "
                "(el más viejo, %u); frame %u\n", age_2, age_60, age_600, age_more, oldest, now);
        if (top)
            NVN_LOG("  %zu command buffers (creados %llu, finalizados %llu); %zu listas sin memoria de control; el que "
                    "más: %zu listas, control %p +%zu, callback %p (comandos %s)\n",
                    buffers, static_cast<unsigned long long>(g_cb_initialized.load()),
                    static_cast<unsigned long long>(g_cb_finalized.load()), null_control, most,
                    static_cast<const void*>(top->control), top->control_size, top->memory_callback,
                    top->command_callback_enabled ? "sí" : "no");
    }
    return reinterpret_cast<uint64_t>(list);
}

// --- Render targets y borrados ---

void nvnCommandBufferSetRenderTargets(void* cmd, int count, void* const* colors, const void* const* color_views,
                                      void* depth, const void* depth_view) {
    cmd::SetRenderTargets c{};
    c.count = count > 8 ? 8 : count;
    for (int k = 0; k < c.count; k++) {
        c.colors[k] = colors && colors[k] ? texture_of(colors[k]) : nullptr;
        c.color_views[k] = view_of(color_views ? color_views[k] : nullptr);
    }
    c.depth = depth ? texture_of(depth) : nullptr;
    c.depth_view = view_of(depth_view);
    for (int k = 0; k < c.count; k++) {
        const Texture* t = c.colors[k];
        if (t && t->desc.flags == nvn::kTextureFlagImage && t->desc.format == 0x25 && t->desc.levels == 1 &&
            t->desc.target == nvn::kTarget2D) {
            if (CommandList* list = recording(cmd)) list->cpu_capture = true;
            static int logged = 0;
            if (nvn::first_times(logged, 8) || NVN_FLAG("diag_miniatura"))
                NVN_LOG("captura grabada: render target %dx%d flags 0x%x storage %p\n", t->desc.width, t->desc.height,
                        t->desc.flags, static_cast<const void*>(t->storage));
        }
    }
    static int logged = 0;  // DEPURACIÓN: ¿se pierde algún target de un MRT?
    if (count > 1 && logged < 20) {
        logged++;
        std::string s;
        for (int k = 0; k < count && k < 8; k++) {
            char b[64];
            snprintf(b, sizeof b, " %p->%s", colors ? colors[k] : nullptr, c.colors[k] ? "ok" : "NULO");
            s += b;
        }
        NVN_LOG("SetRenderTargets %d:%s depth %p->%s\n", count, s.c_str(), depth, c.depth ? "ok" : "NULO");
    }
    for (int k = 0; k < c.count; k++) use(cmd, c.colors[k]);
    use(cmd, c.depth);
    record(cmd, c);
}
void nvnCommandBufferClearColor(void* cmd, int index, const float* color, int mask) {
    cmd::ClearColor c{index, {}, mask};
    memcpy(c.color, color, sizeof c.color);
    record(cmd, c);
}
// Borrados de targets enteros: los 4 valores de 32 bits van tal cual en el float[4] del comando y el ejecutor los copia
// sin convertir a VkClearColorValue (que es una unión: int32/uint32 leen los mismos bits).
void nvnCommandBufferClearColori(void* cmd, int index, const int* color, int mask) {
    cmd::ClearColor c{index, {}, mask};
    memcpy(c.color, color, sizeof c.color);
    record(cmd, c);
}
void nvnCommandBufferClearColorui(void* cmd, int index, const uint32_t* color, int mask) {
    cmd::ClearColor c{index, {}, mask};
    memcpy(c.color, color, sizeof c.color);
    record(cmd, c);
}
void nvnCommandBufferClearDepthStencil(void* cmd, float depth, nvn::Boolean depth_mask, int stencil, int mask) {
    record(cmd, cmd::ClearDepthStencil{depth, depth_mask != 0, stencil, mask});
}

// --- Viewport, scissor, profundidad, stencil ---

void nvnCommandBufferSetViewport(void* cmd, int x, int y, int w, int h) {
    record(cmd, cmd::Viewport{0, float(x), float(y), float(w), float(h)});
}
void nvnCommandBufferSetViewports(void* cmd, int first, int count, const float* rects) {
    for (int k = 0; k < count; k++) {
        record(cmd, cmd::Viewport{first + k, rects[4 * k], rects[4 * k + 1], rects[4 * k + 2], rects[4 * k + 3]});
    }
}
void nvnCommandBufferSetScissor(void* cmd, int x, int y, int w, int h) {
    record(cmd, cmd::Scissor{0, x, y, w, h});
}
void nvnCommandBufferSetScissors(void* cmd, int first, int count, const int* rects) {
    for (int k = 0; k < count; k++) {
        record(cmd, cmd::Scissor{first + k, rects[4 * k], rects[4 * k + 1], rects[4 * k + 2], rects[4 * k + 3]});
    }
}
void nvnCommandBufferSetDepthRange(void* cmd, float n, float f) { record(cmd, cmd::DepthRange{n, f}); }
// Un viewport: solo cuenta el 0 (como SetViewports).
void nvnCommandBufferSetDepthRanges(void* cmd, int first, int count, const float* ranges) {
    if (first == 0 && count > 0 && ranges) record(cmd, cmd::DepthRange{ranges[0], ranges[1]});
}
// Reinicio de primitiva (MH Rise lo apaga al empezar cada lista). Vulkan solo admite el índice de todo unos.
void nvnCommandBufferSetPrimitiveRestart(void* cmd, nvn::Boolean enable, int index) {
    record(cmd, cmd::PrimitiveRestart{enable != 0, static_cast<uint32_t>(index)});
}
// Rasterización conservadora: el Adreno no la tiene en Vulkan. MH Rise la apaga al empezar cada lista; si alguna vez
// la enciende, se dibuja normal (se avisa).
void nvnCommandBufferSetConservativeRasterEnable(void*, nvn::Boolean enable) {
    static bool logged = false;
    if (enable && !logged) {
        logged = true;
        NVN_LOG("rasterización conservadora pedida: sin soporte, se dibuja normal\n");
    }
}
// La dilatación de la rasterización conservadora: sin rasterización conservadora (arriba), no hay qué dilatar.
void nvnCommandBufferSetConservativeRasterDilate(void*, float) {}
// Optimizaciones internas de Maxwell sin equivalente en Vulkan (el driver del Adreno decide solo): la caché por tiles y su
// tamaño, el descarte por stencil del ZCull, la precisión subpíxel del rasterizador, la memoria de scratch de los shaders
// (Vulkan la reserva sola) y guardar/restaurar el ZCull (el Adreno no tiene ZCull que guardar).
void nvnCommandBufferSetTiledCacheAction(void*, int) {}
void nvnCommandBufferSetTiledCacheTileSize(void*, int, int) {}
void nvnCommandBufferSetStencilCullCriteria(void*, int, int, int) {}
void nvnCommandBufferSetSubpixelPrecisionBias(void*, int, int) {}
void nvnCommandBufferSetShaderScratchMemory(void*, const void*, int64_t, size_t) {}
void nvnCommandBufferSaveZCullData(void*, uint64_t, size_t) {}
void nvnCommandBufferRestoreZCullData(void*, uint64_t, size_t) {}

// Estado de rasterización que en Vulkan va dentro de la pipeline. El ejecutor no lo emula: haría falta un campo más en
// PipelineKey (y cambiar el formato de pipelines_estado.bin y de la caché de pipelines), y el ancho de línea y los límites
// de profundidad, además, características que no se piden al crear el dispositivo (wideLines, depthBounds). Lo de por
// defecto es lo que ya hace; si el juego pide otra cosa se avisa una vez por función.
static void warn_raster_state(std::atomic<int>& logged, const char* what) {
    if (nvn::first_times(logged, 1)) NVN_LOG("%s pedido: el ejecutor no lo emula\n", what);
}
void nvnCommandBufferSetPointSize(void*, float size) {
    static std::atomic<int> logged{0};
    if (size != 1.0f) warn_raster_state(logged, "SetPointSize distinto de 1");
}
void nvnCommandBufferSetLineWidth(void*, float width) {
    static std::atomic<int> logged{0};
    if (width != 1.0f) warn_raster_state(logged, "SetLineWidth distinto de 1");
}
void nvnCommandBufferSetDepthBounds(void*, nvn::Boolean enable, float, float) {
    static std::atomic<int> logged{0};
    if (enable) warn_raster_state(logged, "SetDepthBounds");
}
// Depth clamp: what's beyond the near or far plane is drawn at that depth instead of cut off. Shadow maps use it so the
// casters between the light and the cascade's near plane still cast (without it their shadows come and go as the
// cascade follows the camera). Goes as a RenderEnable with mode kDepthClamp (pipeline state, like the discard below).
void nvnCommandBufferSetDepthClamp(void* cmd, nvn::Boolean enable) {
    record(cmd, cmd::RenderEnable{enable != 0, cmd::kDepthClamp});
}
// The depth bias of the polygons whose PolygonState turns it on (offset_enables): shadow maps (without it the ground
// shadows itself: bands crawling over the floor as the camera moves) and decals on the terrain.
void nvnCommandBufferSetPolygonOffsetClamp(void* cmd, float factor, float units, float clamp) {
    record(cmd, cmd::PolygonOffset{factor, units, clamp});
}
// Referencia del alpha test de ColorState: Vulkan no tiene alpha test fijo y el traductor no lo añade a los shaders.
void nvnCommandBufferSetAlphaRef(void* cmd, float ref) { record(cmd, cmd::AlphaRef{ref}); }
// Teselación: los niveles por defecto (sin tess control shader) y los vértices por parche (patchControlPoints de la
// pipeline). Por defecto 3 vértices por parche, como en OpenGL.
void nvnCommandBufferSetInnerTessellationLevels(void*, const float*) {
    static std::atomic<int> logged{0};
    warn_raster_state(logged, "SetInnerTessellationLevels");
}
void nvnCommandBufferSetOuterTessellationLevels(void*, const float*) {
    static std::atomic<int> logged{0};
    warn_raster_state(logged, "SetOuterTessellationLevels");
}
void nvnCommandBufferSetPatchSize(void*, int size) {
    static std::atomic<int> logged{0};
    if (size != 3) warn_raster_state(logged, "SetPatchSize distinto de 3");
}
// Subrutinas de GLSL: el traductor no las tiene (ver nvnProgramSetSubroutineLinkage).
void nvnCommandBufferSetProgramSubroutines(void*, void*, int, int, int count, const int*) {
    static std::atomic<int> logged{0};
    if (count > 0) warn_raster_state(logged, "SetProgramSubroutines");
}
// Tabla de modulación de cobertura (muestras mixtas de NVIDIA, VK_NV_framebuffer_mixed_samples): el Adreno no la tiene.
void nvnCommandBufferBindCoverageModulationTable(void*, const float*) {
    static std::atomic<int> logged{0};
    warn_raster_state(logged, "BindCoverageModulationTable");
}
// Las muestras que escribe cada fragmento. El ejecutor no tiene pSampleMask en PipelineKey: una máscara que no deja ninguna
// muestra del pase se dibuja con el rasterizador descartado (el vertex shader corre, no sale ningún fragmento); una
// parcial con multisample se avisa.
void nvnCommandBufferSetSampleMask(void* cmd, int mask) { record(cmd, cmd::SampleMask{static_cast<uint32_t>(mask)}); }
void nvnCommandBufferSetStencilRef(void* cmd, int faces, int ref) {
    record(cmd, cmd::Stencil{cmd::Stencil::Ref, faces, ref});
}
void nvnCommandBufferSetStencilMask(void* cmd, int faces, int mask) {
    record(cmd, cmd::Stencil{cmd::Stencil::Mask, faces, mask});
}
void nvnCommandBufferSetStencilValueMask(void* cmd, int faces, int mask) {
    record(cmd, cmd::Stencil{cmd::Stencil::ValueMask, faces, mask});
}

// --- Objetos de estado (se copian: el juego puede reutilizar el struct) ---

void nvnCommandBufferBindBlendState(void* cmd, const BlendState* s) { record(cmd, *s); }
void nvnCommandBufferBindColorState(void* cmd, const ColorState* s) { record(cmd, *s); }
void nvnCommandBufferBindChannelMaskState(void* cmd, const ChannelMaskState* s) { record(cmd, *s); }
void nvnCommandBufferBindDepthStencilState(void* cmd, const DepthStencilState* s) { record(cmd, *s); }
void nvnCommandBufferBindPolygonState(void* cmd, const PolygonState* s) { record(cmd, *s); }
void nvnCommandBufferBindMultisampleState(void* cmd, const MultisampleState* s) { record(cmd, *s); }
void nvnCommandBufferBindVertexAttribState(void* cmd, int count, const VertexAttribState* attribs) {
    if (CommandList* list = recording(cmd)) add(*list, cmd::BindVertexAttribs{items<AttribList>(*list, attribs, count)});
}
void nvnCommandBufferBindVertexStreamState(void* cmd, int count, const VertexStreamState* streams) {
    if (CommandList* list = recording(cmd)) add(*list, cmd::BindVertexStreams{items<StreamList>(*list, streams, count)});
}

// --- Programas, buffers, texturas ---

// Mesh shader probe: the program last bound while recording on this thread.
static thread_local const Program* t_bound_program = nullptr;
void nvnCommandBufferBindProgram(void* cmd, const void* program, int stages) {
    Program* p = program ? find_program(program) : nullptr;
    if (p) t_bound_program = p;
    if (p && !NVN_FLAG("sin_copia_shaders")) snapshot_program(*p);
    record(cmd, cmd::BindProgram{p, stages});
}
void nvnCommandBufferBindVertexBuffers(void* cmd, int first, int count, const BufferRange* ranges) {
    if (CommandList* list = recording(cmd)) {
        if (first == 0 && count > 0 && ranges) list->vb0 = ranges[0].address, list->vb0_size = ranges[0].size;
        add(*list, cmd::BindVertexBuffers{first, items<RangeList>(*list, ranges, count)});
    }
}
void nvnCommandBufferBindVertexBuffer(void* cmd, int index, uint64_t address, size_t size) {
    const BufferRange range{address, size};
    if (CommandList* list = recording(cmd)) {
        if (index == 0) list->vb0 = address, list->vb0_size = size;
        add(*list, cmd::BindVertexBuffers{index, items<RangeList>(*list, &range, 1)});
    }
}
void nvnCommandBufferBindUniformBuffers(void* cmd, int stage, int first, int count, const BufferRange* ranges) {
    if (CommandList* list = recording(cmd))
        add(*list, cmd::BindUniformBuffers{stage, first, items<RangeList>(*list, ranges, count)});
}
void nvnCommandBufferBindUniformBuffer(void* cmd, int stage, int index, uint64_t address, size_t size) {
    const BufferRange range{address, size};
    if (CommandList* list = recording(cmd))
        add(*list, cmd::BindUniformBuffers{stage, index, items<RangeList>(*list, &range, 1)});
}
void nvnCommandBufferBindStorageBuffer(void* cmd, int stage, int index, uint64_t address, size_t size) {
    record(cmd, cmd::BindStorageBuffer{stage, index, {address, size}});
}
void nvnCommandBufferBindStorageBuffers(void* cmd, int stage, int first, int count, const BufferRange* ranges) {
    for (int k = 0; k < count; k++) record(cmd, cmd::BindStorageBuffer{stage, first + k, ranges[k]});
}
void nvnCommandBufferBindSeparateTexture(void* cmd, int stage, int index, uint64_t handle) {
    record(cmd, cmd::BindTexture{stage, index, handle, false});
}
void nvnCommandBufferBindTexture(void* cmd, int stage, int index, uint64_t handle) {
    static int logged = 0;  // DEPURACIÓN: ¿índices fuera de 0..31?
    if (index >= 32 && nvn::first_times(logged, 20)) NVN_LOG("BindTexture etapa %d índice %d\n", stage, index);
    record(cmd, cmd::BindTexture{stage, index, handle, true});
}
void nvnCommandBufferBindSeparateSampler(void* cmd, int stage, int index, uint64_t handle) {
    // nvnDeviceGetSeparateSamplerHandle gives the id << 20 (the hardware's handle); the executor keeps ids
    if (handle >= (uint64_t{1} << 20) && handle != ~uint64_t{0}) handle >>= 20;
    record(cmd, cmd::BindSampler{stage, index, handle});
}
void nvnCommandBufferBindTextures(void* cmd, int stage, int first, int count, const uint64_t* handles) {
    for (int k = 0; k < count; k++) nvnCommandBufferBindTexture(cmd, stage, first + k, handles[k]);
}
void nvnCommandBufferBindSeparateTextures(void* cmd, int stage, int first, int count, const uint64_t* handles) {
    for (int k = 0; k < count; k++) nvnCommandBufferBindSeparateTexture(cmd, stage, first + k, handles[k]);
}
void nvnCommandBufferBindSeparateSamplers(void* cmd, int stage, int first, int count, const uint64_t* handles) {
    for (int k = 0; k < count; k++) nvnCommandBufferBindSeparateSampler(cmd, stage, first + k, handles[k]);
}
void nvnCommandBufferBindImage(void* cmd, int stage, int index, uint64_t handle) {
    record(cmd, cmd::BindImage{stage, index, handle});
}
void nvnCommandBufferBindImages(void* cmd, int stage, int first, int count, const uint64_t* handles) {
    for (int k = 0; k < count && handles; k++) record(cmd, cmd::BindImage{stage, first + k, handles[k]});
}
void nvnCommandBufferSetTexturePool(void* cmd, const void* pool) {
    record(cmd, cmd::SetPools{g_texture_pools.get(pool), nullptr});
}
void nvnCommandBufferSetSamplerPool(void* cmd, const void* pool) {
    record(cmd, cmd::SetPools{nullptr, g_sampler_pools.get(pool)});
}

// --- Draws y compute ---

// MH Stories 3: an indexed draw of the GUI (its u16 indices in the GUI's index buffer, queue.cpp) gets, before the list's
// first one, two UpdateBuffer commands that the submission fills with the GUI's staging (vertices and indices), so the
// replay writes them in their place in the order. Copied into the GPU buffers at submission (0.26z2), the bytes were
// those of the latest frame by the time the replay, on its own thread and later, read them: the GUI jumped around.
namespace {
// 0.26z5: per draw, when it is recorded. The staging at submission was not the draws' (the draws of one frame read index
// values numbered for another batch: "32 33 34 35" at base vertex 100, then "36 37 38 39" at 104), so the GUI still
// jumped. Now each GUI draw carries the bytes it reads, taken from the staging as it is when the draw is recorded: its
// indices, and the vertices they name (stride 20). <data>/copia_gui_envio: the 0.26z4 copy per list at submission.
// 0.26z21: a GUI draw takes, when it is recorded, its indices and the vertices they name from the game's packed CPU copy
// of this frame's GUI (nvn::gui_cpu_ring), at the same offsets it reads in the GPU buffers, and two UpdateBuffer before it
// write them there when the replay reaches it. Nothing else writes those GPU buffers, and the game repacks its CPU copy
// every frame from the same start, so the bytes have to be taken now: by the replay they are the next frame's.
void gui_ring_copy(CommandList& list, uint64_t gpu, const uint8_t* from, size_t bytes) {
    void* copy = list.inline_data(bytes);
    memcpy(copy, from, bytes);
    add(list, cmd::UpdateBuffer{gpu, static_cast<uint32_t>(bytes), copy});
}
void gui_ring_draw(CommandList& list, int count, uint64_t indices, int base_vertex, uint64_t gv, uint64_t gi,
                   const uint8_t* rv, size_t rvn, const uint8_t* ri, size_t rin) {
    const uint64_t ioff = indices - gi, ibytes = static_cast<uint64_t>(count) * 2;
    if (ioff + ibytes > rin) return;
    const auto* idx = reinterpret_cast<const uint16_t*>(ri + ioff);
    uint32_t lo = 0xffff, hi = 0;
    for (int k = 0; k < count; k++)
        if (idx[k] != 0xffff) lo = std::min<uint32_t>(lo, idx[k]), hi = std::max<uint32_t>(hi, idx[k]);
    gui_ring_copy(list, indices, ri + ioff, ibytes);
    if (lo > hi) return;
    constexpr int64_t kStride = 20;
    const int64_t first = int64_t{base_vertex} + lo, last = int64_t{base_vertex} + hi;
    if (first < 0 || (last + 1) * kStride > static_cast<int64_t>(std::min<size_t>(rvn, 0x100000))) return;
    gui_ring_copy(list, gv + static_cast<uint64_t>(first * kStride), rv + first * kStride,
                  static_cast<size_t>((last - first + 1) * kStride));
    static std::atomic<int> told{0};
    if (told.fetch_add(1) < 4)
        NVN_LOG("GUI: draw de %d índices (+%#llx, base %d) con su copia del juego: índices %u %u %u %u, vértices %lld-%lld\n",
                count, static_cast<unsigned long long>(ioff), base_vertex, idx[0], count > 1 ? idx[1] : 0,
                count > 2 ? idx[2] : 0, count > 3 ? idx[3] : 0, static_cast<long long>(first), static_cast<long long>(last));
}
bool gui_draw(void* cmd, int type, int count, uint64_t indices_io, int base_io) {
    if (type != 1 || count <= 0 || nvn::gui_staging_off()) return false;
    uint64_t gv = 0, gi = 0;
    if (!nvn::gui_buffers(&gv, &gi) || indices_io < gi || indices_io >= gi + 0x40000) return false;
    {
        const uint8_t *rv = nullptr, *ri = nullptr;
        size_t rvn = 0, rin = 0;
        if (nvn::gui_cpu_ring(&rv, &rvn, &ri, &rin)) {
            if (CommandList* list = recording(cmd)) gui_ring_draw(*list, count, indices_io, base_io, gv, gi, rv, rvn, ri, rin);
            return false;
        }
    }
    const uint64_t indices = indices_io;
    const int base_vertex = base_io;
    CommandList* list = recording(cmd);
    if (!list) return false;
    nvn::gui_note_draw(list, indices - gi, count, base_vertex);
    if (nvn::gui_copy_at_submit() && !nvn::gui_copy_whole_list()) {
        // 0.26z17: first, before the list's first GUI draw, the whole staging as it is (gui_staging_fill): what draws
        // without indices read (the 24-byte full-screen quad)
        if (list->gui_update < 0) {
            list->gui_update = static_cast<int>(list->commands.size());
            list->gui_epoch = nvn::gui_epoch();
            add(*list, cmd::UpdateBuffer{gv, 0, nullptr});
            add(*list, cmd::UpdateBuffer{gi, 0, nullptr});
        }
        // 0.26z7: the staging it was built in, read at submission (gui_fill_draws, queue.cpp)
        const uint8_t *vs = nullptr, *is = nullptr;
        size_t vcap = 0, icap = 0;
        if (!nvn::gui_staging_now(&vs, &vcap, &is, &icap)) return false;
        CommandList::GuiDraw g{static_cast<uint32_t>(list->commands.size()), vs, is, static_cast<uint32_t>(vcap),
                               static_cast<uint32_t>(icap), gv, gi, static_cast<uint32_t>(indices - gi), count, base_vertex};
        list->gui_draws.push_back(g);
        for (uint32_t k = 0; k < CommandList::kGuiSlots; k++) add(*list, cmd::UpdateBuffer{0, 0, nullptr});
        return false;
    }
    if (nvn::gui_copy_at_submit()) {
        if (list->gui_update >= 0) return false;
        list->gui_update = static_cast<int>(list->commands.size());
        list->gui_epoch = nvn::gui_epoch();
        add(*list, cmd::UpdateBuffer{gv, 0, nullptr});
        add(*list, cmd::UpdateBuffer{gi, 0, nullptr});
        return false;
    }
    const uint8_t *vs = nullptr, *is = nullptr;
    size_t vcap = 0, icap = 0;
    if (!nvn::gui_staging_now(&vs, &vcap, &is, &icap)) return false;
    const uint64_t ioff = indices - gi, ibytes = static_cast<uint64_t>(count) * 2;
    if (ioff + ibytes > icap) return false;
    const auto* idx = reinterpret_cast<const uint16_t*>(is + ioff);
    uint32_t lo = 0xffff, hi = 0;
    for (int k = 0; k < count; k++)
        if (idx[k] != 0xffff) lo = std::min<uint32_t>(lo, idx[k]), hi = std::max<uint32_t>(hi, idx[k]);
    void* icopy = list->inline_data(ibytes);
    memcpy(icopy, idx, ibytes);
    add(*list, cmd::UpdateBuffer{indices, static_cast<uint32_t>(ibytes), icopy});
    if (lo > hi) return false;  // only restarts
    const int64_t first = static_cast<int64_t>(base_vertex) + lo, last = static_cast<int64_t>(base_vertex) + hi;
    constexpr int64_t kStride = 20;
    if (first < 0 || (last + 1) * kStride > static_cast<int64_t>(vcap)) return false;
    const size_t vbytes = static_cast<size_t>((last - first + 1) * kStride);
    void* vcopy = list->inline_data(vbytes);
    memcpy(vcopy, vs + first * kStride, vbytes);
    add(*list, cmd::UpdateBuffer{gv + static_cast<uint64_t>(first * kStride), static_cast<uint32_t>(vbytes), vcopy});
    static std::atomic<int> told{0};
    if (told.fetch_add(1) < 6)
        NVN_LOG("GUI: draw de %d índices (+%#llx, base %d) con sus bytes al grabarse: %u %u %u %u, vértices %lld-%lld\n", count,
                static_cast<unsigned long long>(ioff), base_vertex, idx[0], count > 1 ? idx[1] : 0, count > 2 ? idx[2] : 0,
                count > 3 ? idx[3] : 0, static_cast<long long>(first), static_cast<long long>(last));
    return false;
}
// 0.26z17: after a GUI draw whose vertices gui_fill_draws realigns, one more UpdateBuffer that puts the staging's own
// bytes back there (a draw without indices further on, such as the full-screen quad of 24-byte vertices, reads them as
// they are). Only with the per-draw copies and once that draw was noted (gui_draw).
void gui_draw_after(void* cmd, int type, uint64_t indices) {
    if (type != 1 || !nvn::gui_copy_at_submit() || nvn::gui_copy_whole_list() || nvn::gui_staging_off()) return;
    uint64_t gv = 0, gi = 0;
    if (!nvn::gui_buffers(&gv, &gi) || indices < gi || indices >= gi + 0x40000) return;
    CommandList* list = recording(cmd);
    if (!list || list->gui_draws.empty() || list->gui_draws.back().cmd + CommandList::kGuiSlots + 1 != list->commands.size()) return;
    add(*list, cmd::UpdateBuffer{0, 0, nullptr});
}
// DEPURACIÓN (<data>/captura_gui): the draw as the staging holds it now, kept with the list (queue.cpp)
void gui_capture(void* cmd, int type, int count, uint64_t indices, int base_vertex) {
    if (type != 1 || !nvn::gui_capture_on()) return;
    if (CommandList* list = recording(cmd)) nvn::gui_capture_record(list, count, indices, base_vertex);
}
}  // namespace

// 0.26z21: a draw without indices from the GUI's vertex buffer (the 24-byte full-screen quad): its vertices from the
// game's packed copy too, generously (stride up to 64 bytes; extra bytes are the same copy's).
void gui_draw_arrays(void* cmd, int first, int count) {
    if (count <= 0 || first < 0) return;
    CommandList* list = recording(cmd);
    if (!list || !list->vb0) return;
    uint64_t gv = 0, gi = 0;
    if (!nvn::gui_buffers(&gv, &gi) || list->vb0 < gv || list->vb0 >= gv + 0x100000) return;
    const uint8_t *rv = nullptr, *ri = nullptr;
    size_t rvn = 0, rin = 0;
    if (!nvn::gui_cpu_ring(&rv, &rvn, &ri, &rin)) return;
    const uint64_t off = list->vb0 - gv, limit = std::min<uint64_t>(rvn, 0x100000);
    if (off >= limit) return;
    const uint64_t bytes = std::min<uint64_t>(uint64_t(first + count) * 64, limit - off);
    gui_ring_copy(*list, list->vb0, rv + off, bytes);
}
void nvnCommandBufferDrawArrays(void* cmd, int primitive, int first, int count) {
    gui_draw_arrays(cmd, first, count);
    record(cmd, cmd::Draw{primitive, -1, count, first, 0, 0, 0, 1});
}
void nvnCommandBufferDrawElements(void* cmd, int primitive, int type, int count, uint64_t indices) {
    gui_capture(cmd, type, count, indices, 0);
    nvn::probe_indices("grabado", indices, type, count, 0);
    gui_draw(cmd, type, count, indices, 0);
    record(cmd, cmd::Draw{primitive, type, count, 0, indices, 0, 0, 1});
    gui_draw_after(cmd, type, indices);
}
void nvnCommandBufferDrawElementsBaseVertex(void* cmd, int primitive, int type, int count, uint64_t indices,
                                            int base_vertex) {
    gui_capture(cmd, type, count, indices, base_vertex);
    nvn::probe_indices("grabado", indices, type, count, base_vertex);
    gui_draw(cmd, type, count, indices, base_vertex);
    record(cmd, cmd::Draw{primitive, type, count, 0, indices, base_vertex, 0, 1});
    gui_draw_after(cmd, type, indices);
}
void nvnCommandBufferDrawArraysInstanced(void* cmd, int primitive, int first, int count, int base_instance,
                                         int instances) {
    gui_draw_arrays(cmd, first, count);
    record(cmd, cmd::Draw{primitive, -1, count, first, 0, 0, base_instance, instances});
}
void nvnCommandBufferDrawElementsInstanced(void* cmd, int primitive, int type, int count, uint64_t indices,
                                           int base_vertex, int base_instance, int instances) {
    {  // DEPURACIÓN: who records the UI draws (the game's code calling this), the first 6
        static std::atomic<int> told{0};
        if (told.fetch_add(1) < 6)
            NVN_LOG("sonda índices: DrawElementsInstanced llamado desde %p (lr), índices %#llx\n", __builtin_return_address(0),
                    static_cast<unsigned long long>(indices));
    }
    gui_capture(cmd, type, count, indices, base_vertex);
    nvn::probe_indices("grabado", indices, type, count, base_vertex);
    gui_draw(cmd, type, count, indices, base_vertex);
    record(cmd, cmd::Draw{primitive, type, count, 0, indices, base_vertex, base_instance, instances});
    gui_draw_after(cmd, type, indices);
}
void nvnCommandBufferDispatchCompute(void* cmd, int x, int y, int z) { record(cmd, cmd::Dispatch{x, y, z}); }
// Indirectos: los parámetros los escribe a menudo la propia GPU (un compute anterior), así que se leen
// de memoria al ejecutar, no al grabar.
void nvnCommandBufferDispatchComputeIndirect(void* cmd, uint64_t indirect) {
    record(cmd, cmd::Dispatch{0, 0, 0, indirect});
}
void nvnCommandBufferDrawArraysIndirect(void* cmd, int primitive, uint64_t indirect) {
    record(cmd, cmd::Draw{primitive, -1, 0, 0, 0, 0, 0, 1, indirect});
}
void nvnCommandBufferDrawElementsIndirect(void* cmd, int primitive, int type, uint64_t indices, uint64_t indirect) {
    record(cmd, cmd::Draw{primitive, type, 0, 0, indices, 0, 0, 1, indirect});
}
// Not drawn yet (it was a silent stub): log which program each mesh draw uses and what it passes, which is what
// drawing it needs. The first 64 calls, then one in 512.
void nvnCommandBufferDrawMeshTasksIndirect(void* cmd, uint64_t indirect, uint64_t x2, uint64_t x3) {
    static std::atomic<uint64_t> calls{0};
    const uint64_t n = ++calls;
    if (indirect) record(cmd, cmd::MeshProbe{indirect});
    if (n > 64 && n % 512) return;
    uint32_t args[4] = {};
    iovec local{args, sizeof args}, remote{reinterpret_cast<void*>(indirect), sizeof args};
    const long read = syscall(SYS_process_vm_readv, getpid(), &local, 1, &remote, 1, 0);
    NVN_LOG("[mesh] draw %llu: indirect %#llx x2 %#llx x3 %#llx; memory (%ld bytes) %u %u %u %u\n",
            static_cast<unsigned long long>(n), static_cast<unsigned long long>(indirect),
            static_cast<unsigned long long>(x2), static_cast<unsigned long long>(x3), read, args[0], args[1], args[2], args[3]);
    if (!t_bound_program) return;
    for (const ProgramStage& s : t_bound_program->stages) {
        const auto* c = static_cast<const uint8_t*>(s.control);
        NVN_LOG("[mesh]   stage %d print %016llx\n", c ? c[0x56] : -1, static_cast<unsigned long long>(s.print));
    }
}
// Multi-draw: hasta max_draws draws indirectos, cada uno a stride bytes del anterior, y su número en count. En MH Rise
// los escribe el compute que descarta lo que no se ve (el mundo entero se dibuja así).
void nvnCommandBufferMultiDrawElementsIndirectCount(void* cmd, int primitive, int type, uint64_t indices, uint64_t indirect,
                                                    uint64_t count, int max_draws, ptrdiff_t stride) {
    cmd::Draw d{primitive, type, 0, 0, indices, 0, 0, 1, indirect};
    d.draw_count = count;
    d.max_draws = max_draws;
    d.stride = static_cast<int>(stride);
    if (count && indirect && max_draws > 0) record(cmd, d);
}
void nvnCommandBufferMultiDrawArraysIndirectCount(void* cmd, int primitive, uint64_t indirect, uint64_t count, int max_draws,
                                                  ptrdiff_t stride) {
    cmd::Draw d{primitive, -1, 0, 0, 0, 0, 0, 1, indirect};
    d.draw_count = count;
    d.max_draws = max_draws;
    d.stride = static_cast<int>(stride);
    if (count && indirect && max_draws > 0) record(cmd, d);
}

// --- Copias, barreras, contadores ---

void nvnCommandBufferCopyBufferToBuffer(void* cmd, uint64_t src, uint64_t dst, size_t size, int) {
    record(cmd, cmd::CopyBuffer{src, dst, size});
}
void nvnCommandBufferCopyTextureToTexture(void* cmd, const void* src, const void* src_view, const CopyRegion* src_region,
                                          const void* dst, const void* dst_view, const CopyRegion* dst_region, int) {
    record(cmd, cmd::CopyTexture{use(cmd, texture_of(src)), view_of(src_view), *src_region, use(cmd, texture_of(dst)),
                                 view_of(dst_view), *dst_region});
}
void nvnCommandBufferCopyBufferToTexture(void* cmd, uint64_t src, const void* dst, const void* dst_view,
                                         const CopyRegion* region, int) {
    const CommandBuffer* cb = find(cmd);
    cmd::CopyBufferToTexture c{src, use(cmd, texture_of(dst)), view_of(dst_view), *region, cb ? cb->copy_row_stride : 0,
                               cb ? cb->copy_image_stride : 0};
    // DIAGNÓSTICO: la huella de lo que la copia leerá del buffer, para que la cola vea si cambió antes de reproducirla
    // (cmd::CopyBufferToTexture::print). El buffer ya está escrito: Unity lo llena y lo vacía a la GPU antes de grabar
    // (memcpy en main+0x95bdb0, nvnBufferFlushMappedRange en main+0x95bdb8, la copia en main+0x95be60).
    if (c.dst && src) {
        const size_t span = nvn::texel_span(*c.dst, &c.dst_view, &c.region, c.row_stride, c.image_stride);
        if (span && span <= UINT32_MAX) {
            c.span = static_cast<uint32_t>(span);
            c.print = cmd::edge_print(reinterpret_cast<const void*>(src), span);
            if (span >= 65536) cmd::sample_stats(reinterpret_cast<const void*>(src), span, c.sample_print, c.sample_cd, c.samples);
        }
    }
    record(cmd, c);
}
void nvnCommandBufferCopyTextureToBuffer(void* cmd, const void* src, const void* src_view, const CopyRegion* region,
                                         uint64_t dst, int) {
    const CommandBuffer* cb = find(cmd);
    Texture* t = texture_of(src);
    if (!t || !region || !dst) return;
    static int logged = 0;  // DEPURACIÓN (miniatura de la partida): quién copia texturas a buffers
    if (nvn::first_times(logged, 8) || NVN_FLAG("diag_miniatura"))
        NVN_LOG("CopyTextureToBuffer grabado: textura %dx%d formato 0x%x flags 0x%x región %d,%d %dx%dx%d -> %#llx zancadas %lld/%lld\n",
                t->desc.width, t->desc.height, t->desc.format, t->desc.flags, region->x, region->y, region->width,
                region->height, region->depth, static_cast<unsigned long long>(dst),
                static_cast<long long>(cb ? cb->copy_row_stride : 0), static_cast<long long>(cb ? cb->copy_image_stride : 0));
    record(cmd, cmd::CopyTextureToBuffer{use(cmd, t), view_of(src_view), *region, dst, cb ? cb->copy_row_stride : 0,
                                         cb ? cb->copy_image_stride : 0});
}
// Zancadas del buffer para las copias que se graben después (0: filas y capas compactas).
void nvnCommandBufferSetCopyRowStride(void* cmd, ptrdiff_t stride) {
    if (CommandBuffer* cb = find(cmd)) cb->copy_row_stride = stride;
}
void nvnCommandBufferSetCopyImageStride(void* cmd, ptrdiff_t stride) {
    if (CommandBuffer* cb = find(cmd)) cb->copy_image_stride = stride;
}
ptrdiff_t nvnCommandBufferGetCopyRowStride(const void* cmd) {
    const CommandBuffer* cb = find(cmd);
    return cb ? cb->copy_row_stride : 0;
}
ptrdiff_t nvnCommandBufferGetCopyImageStride(const void* cmd) {
    const CommandBuffer* cb = find(cmd);
    return cb ? cb->copy_image_stride : 0;
}
// Downsample: resolver un multisample (o reducir) src en dst. Los Tiled* hacen lo mismo con la caché por tiles de Maxwell.
static void downsample(void* cmd, const void* src, const void* src_view, const void* dst, const void* dst_view) {
    Texture* s = texture_of(src);
    Texture* d = texture_of(dst);
    if (s && d) record(cmd, cmd::Downsample{use(cmd, s), view_of(src_view), use(cmd, d), view_of(dst_view)});
}
void nvnCommandBufferDownsample(void* cmd, const void* src, const void* dst) { downsample(cmd, src, nullptr, dst, nullptr); }

// --- DLSS (Switch 2): the game renders below the output size and asks the driver to upscale into its output texture
// (MH Stories 3: 1264x712 into 1280x720, the tonemap's input). Without it the output stayed empty and the screen showed
// only the grading LUT's colour for black. Here a filtered blit of the input's subrectangle over the whole output
// (CopyTexture scales with a linear filter), no temporal accumulation: depth, motion vectors, exposure and jitter are kept
// for when a real upscaler (FSR) takes their place.
namespace {
struct DlssParams {
    const void *input = nullptr, *input_view = nullptr, *output = nullptr, *output_view = nullptr;
    int sub_w = 0, sub_h = 0;
    float jitter_x = 0, jitter_y = 0;
};
std::mutex g_dlss_mutex;
std::unordered_map<const void*, DlssParams> g_dlss;
DlssParams& dlss_params(const void* p) { return g_dlss[p]; }
}  // namespace
void nvnDlssParametersSetDefaults(void* p, const void*) {
    std::lock_guard<std::mutex> lock(g_dlss_mutex);
    dlss_params(p) = {};
}
void nvnDlssParametersSetInputColor(void* p, const void* texture, const void* view) {
    std::lock_guard<std::mutex> lock(g_dlss_mutex);
    DlssParams& d = dlss_params(p);
    d.input = texture, d.input_view = view;
}
void nvnDlssParametersSetOutputColor(void* p, const void* texture, const void* view) {
    std::lock_guard<std::mutex> lock(g_dlss_mutex);
    DlssParams& d = dlss_params(p);
    d.output = texture, d.output_view = view;
}
void nvnDlssParametersSetInputSubrectangleSize(void* p, int width, int height) {
    std::lock_guard<std::mutex> lock(g_dlss_mutex);
    DlssParams& d = dlss_params(p);
    d.sub_w = width, d.sub_h = height;
}
void nvnDlssParametersSetDepth(void*, const void*, const void*) {}
void nvnDlssParametersSetMotionVectors(void*, const void*, const void*) {}
void nvnDlssParametersSetExposureTexture(void*, const void*, const void*) {}
void nvnDlssParametersSetHistoryReset(void*, int) {}
void nvnDlssParametersSetJitterOffset(void*, const float*) {}
void nvnCommandBufferEvaluateDlss(void* cmd, const void* /*network*/, const void* params) {
    DlssParams d;
    {
        std::lock_guard<std::mutex> lock(g_dlss_mutex);
        auto it = g_dlss.find(params);
        if (it == g_dlss.end()) return;
        d = it->second;
    }
    Texture* in = texture_of(d.input);
    Texture* out = texture_of(d.output);
    static int logged = 0;  // DEPURACIÓN
    if (nvn::first_times(logged, 12))
        NVN_LOG("EvaluateDlss: %dx%d (subrect %dx%d) formato 0x%x -> %dx%d formato 0x%x%s\n", in ? in->desc.width : 0,
                in ? in->desc.height : 0, d.sub_w, d.sub_h, in ? in->desc.format : 0, out ? out->desc.width : 0,
                out ? out->desc.height : 0, out ? out->desc.format : 0, in && in == out ? " (la misma: nada)" : "");
    if (!in || !out || in == out) return;
    const int sw = d.sub_w > 0 ? std::min(d.sub_w, in->desc.width) : in->desc.width;
    const int sh = d.sub_h > 0 ? std::min(d.sub_h, in->desc.height) : in->desc.height;
    const CopyRegion src{0, 0, 0, sw, sh, 1}, dst{0, 0, 0, out->desc.width, out->desc.height, 1};
    record(cmd, cmd::CopyTexture{use(cmd, in), view_of(d.input_view), src, use(cmd, out), view_of(d.output_view), dst});
}
void nvnCommandBufferDownsampleTextureView(void* cmd, const void* src, const void* src_view, const void* dst,
                                           const void* dst_view) {
    downsample(cmd, src, src_view, dst, dst_view);
}
void nvnCommandBufferTiledDownsample(void* cmd, const void* src, const void* dst) { downsample(cmd, src, nullptr, dst, nullptr); }
void nvnCommandBufferTiledDownsampleTextureView(void* cmd, const void* src, const void* src_view, const void* dst,
                                                const void* dst_view) {
    downsample(cmd, src, src_view, dst, dst_view);
}
// Descartar un target: su contenido queda indefinido. Un borrado es un contenido válido de "indefinido" y le dice al
// ejecutor que no hace falta cargarlo (como en el port de MHGU).
void nvnCommandBufferDiscardColor(void* cmd, int index) { record(cmd, cmd::ClearColor{index, {0, 0, 0, 0}, 0xF}); }
void nvnCommandBufferDiscardDepthStencil(void* cmd) { record(cmd, cmd::ClearDepthStencil{1.0f, true, 0, 0xFF}); }
// DrawTexture (NV_draw_texture: un rectángulo con una textura, sin programa): el dispositivo dice que no lo tiene
// (GetInteger SUPPORTS_DRAW_TEXTURE = 0) y el ejecutor no tiene una pipeline para eso. Se avisa.
void nvnCommandBufferDrawTexture(void*, uint64_t, const void*, const void*) {
    static std::atomic<int> logged{0};
    if (nvn::first_times(logged, 4)) NVN_LOG("DrawTexture sin soporte: no se dibuja\n");
}
void nvnCommandBufferBarrier(void* cmd, int bits) { record(cmd, cmd::Barrier{bits}); }
void nvnCommandBufferSetBlendColor(void* cmd, const float* color) {
    cmd::BlendColor c;
    memcpy(c.color, color, sizeof c.color);
    record(cmd, c);
}
void nvnCommandBufferSetRenderEnable(void* cmd, nvn::Boolean enable) { record(cmd, cmd::RenderEnable{enable != 0}); }
// Descarte de rasterización: no sale ningún fragmento. Va como un RenderEnable con modo kRasterizerDiscard (estado
// aparte en el ejecutor: no toca el render enable). Xenoblade lo pone alrededor de su transform feedback.
void nvnCommandBufferSetRasterizerDiscard(void* cmd, nvn::Boolean discard) {
    record(cmd, cmd::RenderEnable{discard != 0, cmd::kRasterizerDiscard});
}
// Condicional a un informe de contador (oclusión): se dibuja siempre (los contadores de muestras ya miden de verdad,
// ver ResetCounter, pero el condicional no los mira todavía).
void nvnCommandBufferSetRenderEnableConditional(void* cmd, int mode, uint64_t counters) {
    record(cmd, cmd::RenderEnable{true, mode, counters});
}
void nvnCommandBufferReportValue(void* cmd, uint32_t value, uint64_t address) {
    record(cmd, cmd::ReportValue{value, address});
}
// Pone a cero un contador de la GPU. Xenoblade lo hace con SAMPLES_PASSED antes de cada medida (el histograma de la
// autoexposición, las consultas de oclusión, nubes, IBL): el ejecutor empieza ahí una consulta de oclusión de Vulkan.
void nvnCommandBufferResetCounter(void* cmd, int type) {
    cmd::ReportCounter r{type, 0};
    r.reset = true;
    record(cmd, std::move(r));
}

// Transform feedback: el Adreno no tiene VK_EXT_transform_feedback. Se emula: los vertex shaders de captura (escriben
// genéricos y no la posición) guardan además sus salidas en un SSBO (nvnshader::kXfbBank) que el ejecutor enlaza al
// buffer de captura 0 mientras está activo. Xenoblade deforma así con el viento la hierba alta del campo (draws de puntos
// con el rasterizador descartado) y la dibuja leyendo lo capturado como stream de vértices; sin captura leía lo último
// que dejó el skinning en ese buffer (matrices) y salían pinchos negros. DrawTransformFeedback dibuja lo capturado: el
// ejecutor apunta los bytes escritos por buffer de control al acabar o pausar (Xenoblade 3 lo usa desde la intro).
static void warn_transform_feedback(const char* what) {
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 8) NVN_LOG("transform feedback sin soporte: %s\n", what);
}
void nvnCommandBufferBindTransformFeedbackBuffers(void* cmd, int first, int count, const BufferRange* ranges) {
    for (int k = 0; k < count; k++)
        record(cmd, cmd::TransformFeedback{cmd::TransformFeedback::Bind, first + k, ranges[k]});
}
void nvnCommandBufferBindTransformFeedbackBuffer(void* cmd, int index, uint64_t address, size_t size) {
    record(cmd, cmd::TransformFeedback{cmd::TransformFeedback::Bind, index, {address, size}});
}
void nvnCommandBufferBeginTransformFeedback(void* cmd, uint64_t control) {
    record(cmd, cmd::TransformFeedback{cmd::TransformFeedback::Begin, 0, {}, control});
}
void nvnCommandBufferEndTransformFeedback(void* cmd, uint64_t control) {
    record(cmd, cmd::TransformFeedback{cmd::TransformFeedback::End, 0, {}, control});
}
void nvnCommandBufferPauseTransformFeedback(void* cmd, uint64_t control) {
    record(cmd, cmd::TransformFeedback{cmd::TransformFeedback::Pause, 0, {}, control});
}
void nvnCommandBufferResumeTransformFeedback(void* cmd, uint64_t control) {
    record(cmd, cmd::TransformFeedback{cmd::TransformFeedback::Resume, 0, {}, control});
}
void nvnCommandBufferDrawTransformFeedback(void* cmd, int primitive, uint64_t control) {
    if (NVN_FLAG("sin_dibujar_xfb")) return warn_transform_feedback("DrawTransformFeedback (sin_dibujar_xfb)");
    record(cmd, cmd::TransformFeedback{cmd::TransformFeedback::Draw, primitive, {}, control});
}

// Swizzle de viewport (NV_viewport_swizzle, para dibujar las caras de un cubo de una vez): Vulkan no lo tiene en el
// Adreno. La identidad (+X, +Y, +Z, +W = 0, 2, 4, 6) no cambia nada; otra se avisa.
void nvnCommandBufferSetViewportSwizzles(void*, int first, int count, const int* swizzles) {
    static std::atomic<int> logged{0};
    for (int k = 0; k < count; k++) {
        const int* s = swizzles + 4 * k;
        if ((s[0] != 0 || s[1] != 2 || s[2] != 4 || s[3] != 6) && logged.fetch_add(1) < 8)
            NVN_LOG("swizzle de viewport %d sin soporte: %d %d %d %d\n", first + k, s[0], s[1], s[2], s[3]);
    }
}

// Resolver la profundidad multisample del target: sin MSAA en el port, no hay nada que resolver.
void nvnCommandBufferResolveDepthBuffer(void*) {
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 4) NVN_LOG("ResolveDepthBuffer sin efecto\n");
}
// Compresión de color por reducción (optimización interna de Maxwell): nada que hacer.
void nvnCommandBufferSetColorReductionEnable(void*, nvn::Boolean) {}
void nvnCommandBufferSetColorReductionThresholds(void*, int, const void*) {}

// CallCommands: las listas ya grabadas (sus handles son CommandList*) se copian en la que se graba. Los datos en línea
// y lo que no cupo en los comandos siguen siendo de la lista llamada: el juego la mantiene viva mientras la use (la
// misma regla que en NVN para la memoria de comandos de un handle llamado).
void nvnCommandBufferCallCommands(void* cmd, int count, const uint64_t* handles) {
    CommandList* list = recording(cmd);
    if (!list || !handles) return;
    for (int k = 0; k < count; k++) {
        const auto* called = reinterpret_cast<const CommandList*>(handles[k]);
        if (!called) continue;
        if (called->cpu_capture) {  // la lista llamada pinta la textura de captura: la que la llama, también
            list->cpu_capture = true;
            if (NVN_FLAG("diag_miniatura")) NVN_LOG("captura llamada desde otra lista\n");
        }
        // The GUI's UpdateBuffer pair goes along: this list, the one submitted, fills its copies (gui_staging_fill).
        if (called->gui_update >= 0 && list->gui_update < 0)
            list->gui_update = static_cast<int>(list->commands.size()) + called->gui_update;
        for (CommandList::GuiRecord r : called->gui_rec) {
            r.cmd += static_cast<uint32_t>(list->commands.size());
            list->gui_rec.push_back(std::move(r));
        }
        for (CommandList::GuiDraw g : called->gui_draws) {
            g.cmd += static_cast<uint32_t>(list->commands.size());
            list->gui_draws.push_back(g);
        }
        for (const Command& c : called->commands) {
            if (list->commands.size() == list->commands.capacity()) [[unlikely]]
                grow(*list);
            list->commands.push_back(c);
        }
        // Reproducción en diferido: los comandos copiados nombran las mismas texturas, y la lista llamada no se envía
        // nunca: sus menciones pasan a esta, que es la que llega a la cola (al enviarse les pone su ticket). Disco Elysium
        // lleva los graphics jobs de Unity encendidos (boot.config: gfx-enable-native-gfx-jobs=1): cada job graba en el
        // command buffer de su hilo (main+0x950d18 a main+0x950da4) y el principal llama a sus listas una a una
        // (main+0x950bf4), así que casi todos los SetRenderTargets del frame llegan por aquí. Sin esto, sus texturas
        // contaban la lista llamada como "grabada sin enviar" hasta que el juego reciclaba su memoria de control (4 frames
        // después: el anillo de main+0x98dfd4) y ningún envío les ponía ticket: una finalizada entraba al limbo y solo la
        // regla del frame la tenía viva hasta reproducirse. <datos>/sin_refs_llamadas (en vivo): como antes.
        if (!called->texture_refs.empty() && !NVN_FLAG("sin_refs_llamadas")) {
            auto* from = const_cast<CommandList*>(called);  // es nuestra: el handle del juego es el puntero a la lista
            for (Texture* t : from->texture_refs) {
                list->texture_refs.push_back(t);
                // Si la llamada aún la contaba, la cuenta pasa tal cual; si ya no (enviada o llamada antes), una nueva.
                if (from->submitted) __atomic_fetch_add(&t->open_refs, 1, __ATOMIC_RELAXED);
            }
            from->submitted = true;
        }
    }
}
// CopyCommands copia los comandos de los handles en la lista (CallCommands salta a ellos): con nuestras listas, lo mismo.
void nvnCommandBufferCopyCommands(void* cmd, int count, const uint64_t* handles) {
    nvnCommandBufferCallCommands(cmd, count, handles);
}
void nvnCommandBufferClearBuffer(void* cmd, uint64_t address, size_t size, uint32_t value) {
    record(cmd, cmd::ClearBuffer{address, size, value});
}
void nvnCommandBufferFenceSync(void* cmd, void* sync, int, int) { record(cmd, cmd::FenceSync{sync}); }
// La cola espera a un sync: solo los señala un FenceSync de esta misma cola, que va antes en el orden (como
// nvnQueueWaitSync), así que no hay nada que esperar.
void nvnCommandBufferWaitSync(void*, const void*) {}
// Eventos: la señal escribe o suma el valor al reproducir, en su sitio del orden (como ReportValue); la espera para la
// reproducción hasta que el valor cumple la condición (lo cambia la CPU con nvnEventSignal o una señal anterior).
void nvnCommandBufferSignalEvent(void* cmd, const void* event, int mode, int location, int flags, uint32_t value) {
    uint32_t* p = nvn::event_value(event);
    if (p) record(cmd, cmd::Event{p, mode, value, false});
}
void nvnCommandBufferWaitEvent(void* cmd, const void* event, int mode, uint32_t value) {
    uint32_t* p = nvn::event_value(event);
    if (p) record(cmd, cmd::Event{p, mode, value, true});
}
// Constantes en línea (las de cada draw en MH Rise): los bytes se copian ahora a la lista y se escriben en
// buffer + offset al reproducir, entre los comandos de antes y los de después (ver el ejecutor).
void nvnCommandBufferUpdateUniformBuffer(void* cmd, uint64_t buffer, size_t buffer_size, int64_t offset, size_t size,
                                         const void* data) {
    CommandList* list = recording(cmd);
    if (!list || !buffer || !data || !size) return;
    if (offset < 0 || static_cast<size_t>(offset) > buffer_size || size > buffer_size - static_cast<size_t>(offset)) {
        static int logged = 0;
        if (nvn::first_times(logged, 8))
            NVN_LOG("UpdateUniformBuffer fuera del buffer: +%lld (%zu bytes) en %zu\n", static_cast<long long>(offset), size,
                    buffer_size);
        if (offset < 0 || static_cast<size_t>(offset) >= buffer_size) return;
        size = buffer_size - static_cast<size_t>(offset);
    }
    void* copy = list->inline_data(size);
    if (!nvn::gui_constants(data, size, copy)) memcpy(copy, data, size);
    add(*list, cmd::UpdateBuffer{buffer + static_cast<uint64_t>(offset), static_cast<uint32_t>(size), copy});
}
void nvnCommandBufferClearTexture(void* cmd, const void* texture, const void* view, const CopyRegion* region,
                                  const float* color, int mask) {
    clear_texture(cmd, texture, view, region, color, mask);
}
void nvnCommandBufferClearTexturei(void* cmd, const void* texture, const void* view, const CopyRegion* region,
                                   const int* color, int mask) {
    clear_texture(cmd, texture, view, region, color, mask);
}
void nvnCommandBufferClearTextureui(void* cmd, const void* texture, const void* view, const CopyRegion* region,
                                    const uint32_t* color, int mask) {
    clear_texture(cmd, texture, view, region, color, mask);
}

// --- Depuración: marcas y grupos. Son para herramientas de depuración de GPU; sin VK_EXT_debug_utils en el Adreno no hay
// quien las lea. ---

nvn::Boolean nvnCommandBufferIsRecording(const void* cmd) { return recording(const_cast<void*>(cmd)) != nullptr; }
void nvnCommandBufferSetDebugLabel(void*, const char*) {}
void nvnCommandBufferInsertDebugMarker(void*, const char*) {}
void nvnCommandBufferInsertDebugMarkerStatic(void*, uint32_t, const char*) {}
void nvnCommandBufferInsertDebugMarkerDynamic(void*, uint32_t, const char*) {}
void nvnCommandBufferPushDebugGroup(void*, const char*) {}
void nvnCommandBufferPushDebugGroupStatic(void*, uint32_t, const char*) {}
void nvnCommandBufferPushDebugGroupDynamic(void*, uint32_t, const char*) {}
void nvnCommandBufferPopDebugGroup(void*) {}
void nvnCommandBufferPopDebugGroupId(void*, uint32_t) {}
void nvnCommandBufferReportCounter(void* cmd, int type, uint64_t address) {
    record(cmd, cmd::ReportCounter{type, address});
}

}  // extern "C"

// NVN2 push constants (Monster Hunter Stories 3): (command buffer, block, offset in the block, size, data). Graphics has
// six blocks of 0x100 bytes: 0 shared by every stage (bank c[24] in the shaders) and 1 + stage index each stage's own
// (c[25 + stage]: the game pushes 5, the pixel stage's c[29], at main+0x2f061c); compute has two, which its shaders read
// in c0 (main+0x2ebbc0 pushes 0 and 1; Translated::nvn2_c0). As Asterwake's nvn_push.h. Recorded with their bytes and
// written into the replay's push state in order (cmd::PushConstants). <datos>/sin_push_constants: not applied.
static void push_constants(void* cmd, bool compute, uint32_t block, uint32_t offset, uint32_t size, const void* data) {
    static const bool off = NVN_FLAG("sin_push_constants");
    const uint32_t blocks = compute ? 2 : nvnshader::kNvn2GraphicsPushBlocks;
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 16 && data && size >= 4) {
        const auto* w = static_cast<const uint32_t*>(data);
        NVN_LOG("push constants (%s): bloque %u, +%u, %u bytes: %08x %08x %08x %08x%s\n", compute ? "compute" : "gráficos",
                block, offset, size, w[0], size >= 8 ? w[1] : 0, size >= 12 ? w[2] : 0, size >= 16 ? w[3] : 0,
                off ? " (sin aplicar)" : "");
    }
    if (off || !data || !size || block >= blocks || offset > nvnshader::kNvn2PushBlock ||
        size > nvnshader::kNvn2PushBlock - offset)
        return;
    CommandList* list = recording(cmd);
    if (!list) return;
    void* copy = list->inline_data(size);
    memcpy(copy, data, size);
    add(*list, cmd::PushConstants{compute, static_cast<uint16_t>(block * nvnshader::kNvn2PushBlock + offset),
                                  static_cast<uint16_t>(size), copy});
}
extern "C" void nvnCommandBufferPushGraphicsConstants(void* cmd, uint32_t block, uint32_t offset, uint32_t size, const void* data) {
    push_constants(cmd, false, block, offset, size, data);
}
extern "C" void nvnCommandBufferPushComputeConstants(void* cmd, uint32_t block, uint32_t offset, uint32_t size, const void* data) {
    push_constants(cmd, true, block, offset, size, data);
}
NVN_PROC(nvnCommandBufferPushGraphicsConstants);
NVN_PROC(nvnCommandBufferPushComputeConstants);
NVN_PROC(nvnCommandBufferInitialize);
NVN_PROC(nvnCommandBufferFinalize);
NVN_PROC(nvnCommandBufferAddCommandMemory);
NVN_PROC(nvnCommandBufferAddControlMemory);
NVN_PROC(nvnCommandBufferGetCommandMemoryFree);
NVN_PROC(nvnCommandBufferGetControlMemoryFree);
NVN_PROC(nvnCommandBufferGetCommandMemoryUsed);
NVN_PROC(nvnCommandBufferGetControlMemoryUsed);
NVN_PROC(nvnCommandBufferSetMemoryCallback);
NVN_PROC(nvnCommandBufferSetMemoryCallbackData);
NVN_PROC(nvnCommandBufferSetRecordingMode);
NVN_PROC(nvnCommandBufferBeginRecording);
NVN_PROC(nvnCommandBufferEndRecording);
NVN_PROC(nvnCommandBufferSetRenderTargets);
NVN_PROC(nvnCommandBufferClearColor);
NVN_PROC(nvnCommandBufferClearColori);
NVN_PROC(nvnCommandBufferClearColorui);
NVN_PROC(nvnCommandBufferBindTextures);
NVN_PROC(nvnCommandBufferBindSeparateTextures);
NVN_PROC(nvnCommandBufferBindSeparateSamplers);
NVN_PROC(nvnCommandBufferSetRasterizerDiscard);
NVN_PROC(nvnCommandBufferBindTransformFeedbackBuffers);
NVN_PROC(nvnCommandBufferBindTransformFeedbackBuffer);
NVN_PROC(nvnCommandBufferBeginTransformFeedback);
NVN_PROC(nvnCommandBufferEndTransformFeedback);
NVN_PROC(nvnCommandBufferPauseTransformFeedback);
NVN_PROC(nvnCommandBufferResumeTransformFeedback);
NVN_PROC(nvnCommandBufferDrawTransformFeedback);
NVN_PROC(nvnCommandBufferSetViewportSwizzles);
NVN_PROC(nvnCommandBufferResolveDepthBuffer);
NVN_PROC(nvnCommandBufferSetColorReductionEnable);
NVN_PROC(nvnCommandBufferCallCommands);
NVN_PROC(nvnCommandBufferClearDepthStencil);
NVN_PROC(nvnCommandBufferSetViewport);
NVN_PROC(nvnCommandBufferSetViewports);
NVN_PROC(nvnCommandBufferSetScissor);
NVN_PROC(nvnCommandBufferSetScissors);
NVN_PROC(nvnCommandBufferSetDepthRange);
NVN_PROC(nvnCommandBufferSetDepthRanges);
NVN_PROC(nvnCommandBufferSetPrimitiveRestart);
NVN_PROC(nvnCommandBufferSetConservativeRasterEnable);
NVN_PROC(nvnCommandBufferSetConservativeRasterDilate);
NVN_PROC(nvnCommandBufferSetPointSize);
NVN_PROC(nvnCommandBufferSetLineWidth);
NVN_PROC(nvnCommandBufferSetTiledCacheAction);
NVN_PROC(nvnCommandBufferSetTiledCacheTileSize);
NVN_PROC(nvnCommandBufferSetStencilCullCriteria);
NVN_PROC(nvnCommandBufferSetSubpixelPrecisionBias);
NVN_PROC(nvnCommandBufferSetDepthBounds);
NVN_PROC(nvnCommandBufferSetDepthClamp);
NVN_PROC(nvnCommandBufferSetPolygonOffsetClamp);
NVN_PROC(nvnCommandBufferSetShaderScratchMemory);
NVN_PROC(nvnCommandBufferSaveZCullData);
NVN_PROC(nvnCommandBufferRestoreZCullData);
NVN_PROC(nvnCommandBufferSetStencilRef);
NVN_PROC(nvnCommandBufferSetStencilMask);
NVN_PROC(nvnCommandBufferSetStencilValueMask);
NVN_PROC(nvnCommandBufferBindBlendState);
NVN_PROC(nvnCommandBufferBindColorState);
NVN_PROC(nvnCommandBufferBindChannelMaskState);
NVN_PROC(nvnCommandBufferBindDepthStencilState);
NVN_PROC(nvnCommandBufferBindPolygonState);
NVN_PROC(nvnCommandBufferBindMultisampleState);
NVN_PROC(nvnCommandBufferBindVertexAttribState);
NVN_PROC(nvnCommandBufferBindVertexStreamState);
NVN_PROC(nvnCommandBufferBindProgram);
NVN_PROC(nvnCommandBufferDrawMeshTasksIndirect);
NVN_PROC(nvnCommandBufferBindVertexBuffers);
NVN_PROC(nvnCommandBufferBindVertexBuffer);
NVN_PROC(nvnCommandBufferBindUniformBuffers);
NVN_PROC(nvnCommandBufferBindUniformBuffer);
NVN_PROC(nvnCommandBufferBindStorageBuffer);
NVN_PROC(nvnCommandBufferBindStorageBuffers);
NVN_PROC(nvnCommandBufferBindSeparateTexture);
NVN_PROC(nvnCommandBufferBindTexture);
NVN_PROC(nvnCommandBufferBindSeparateSampler);
NVN_PROC(nvnCommandBufferBindImage);
NVN_PROC(nvnCommandBufferBindImages);
NVN_PROC(nvnCommandBufferSetTexturePool);
NVN_PROC(nvnCommandBufferSetSamplerPool);
NVN_PROC(nvnCommandBufferDrawArrays);
NVN_PROC(nvnCommandBufferDrawElements);
NVN_PROC(nvnCommandBufferDrawElementsBaseVertex);
NVN_PROC(nvnCommandBufferDrawArraysInstanced);
NVN_PROC(nvnCommandBufferDrawElementsInstanced);
NVN_PROC(nvnCommandBufferDispatchCompute);
NVN_PROC(nvnCommandBufferDispatchComputeIndirect);
NVN_PROC(nvnCommandBufferDrawArraysIndirect);
NVN_PROC(nvnCommandBufferDrawElementsIndirect);
NVN_PROC(nvnCommandBufferMultiDrawElementsIndirectCount);
NVN_PROC(nvnCommandBufferMultiDrawArraysIndirectCount);
NVN_PROC(nvnCommandBufferSetBlendColor);
NVN_PROC(nvnCommandBufferSetRenderEnable);
NVN_PROC(nvnCommandBufferSetRenderEnableConditional);
NVN_PROC(nvnCommandBufferReportValue);
NVN_PROC(nvnCommandBufferResetCounter);
NVN_PROC(nvnCommandBufferClearBuffer);
NVN_PROC(nvnCommandBufferFenceSync);
NVN_PROC(nvnCommandBufferUpdateUniformBuffer);
NVN_PROC(nvnCommandBufferClearTexture);
NVN_PROC(nvnCommandBufferClearTexturei);
NVN_PROC(nvnCommandBufferClearTextureui);
NVN_PROC(nvnCommandBufferIsRecording);
NVN_PROC(nvnCommandBufferSetDebugLabel);
NVN_PROC(nvnCommandBufferInsertDebugMarker);
NVN_PROC(nvnCommandBufferInsertDebugMarkerStatic);
NVN_PROC(nvnCommandBufferInsertDebugMarkerDynamic);
NVN_PROC(nvnCommandBufferPushDebugGroup);
NVN_PROC(nvnCommandBufferPushDebugGroupStatic);
NVN_PROC(nvnCommandBufferPushDebugGroupDynamic);
NVN_PROC(nvnCommandBufferPopDebugGroup);
NVN_PROC(nvnCommandBufferPopDebugGroupId);
NVN_PROC(nvnCommandBufferCopyBufferToBuffer);
NVN_PROC(nvnCommandBufferCopyTextureToTexture);
NVN_PROC(nvnCommandBufferCopyBufferToTexture);
NVN_PROC(nvnCommandBufferBarrier);
NVN_PROC(nvnCommandBufferReportCounter);
NVN_PROC(nvnCommandBufferGetCommandMemorySize);
NVN_PROC(nvnCommandBufferGetControlMemorySize);
NVN_PROC(nvnCommandBufferGetMemoryCallback);
NVN_PROC(nvnCommandBufferGetMemoryCallbackData);
NVN_PROC(nvnCommandBufferSetCommandMemoryCallbackEnabled);
NVN_PROC(nvnCommandBufferSetAlphaRef);
NVN_PROC(nvnCommandBufferSetInnerTessellationLevels);
NVN_PROC(nvnCommandBufferSetOuterTessellationLevels);
NVN_PROC(nvnCommandBufferSetPatchSize);
NVN_PROC(nvnCommandBufferSetProgramSubroutines);
NVN_PROC(nvnCommandBufferBindCoverageModulationTable);
NVN_PROC(nvnCommandBufferSetSampleMask);
NVN_PROC(nvnCommandBufferSetColorReductionThresholds);
NVN_PROC(nvnCommandBufferCopyCommands);
NVN_PROC(nvnCommandBufferWaitSync);
NVN_PROC(nvnCommandBufferSignalEvent);
NVN_PROC(nvnCommandBufferWaitEvent);
NVN_PROC(nvnCommandBufferCopyTextureToBuffer);
NVN_PROC(nvnCommandBufferSetCopyRowStride);
NVN_PROC(nvnCommandBufferSetCopyImageStride);
NVN_PROC(nvnCommandBufferGetCopyRowStride);
NVN_PROC(nvnCommandBufferGetCopyImageStride);
NVN_PROC(nvnCommandBufferDownsample);
NVN_PROC(nvnDlssParametersSetDefaults);
NVN_PROC(nvnDlssParametersSetInputColor);
NVN_PROC(nvnDlssParametersSetOutputColor);
NVN_PROC(nvnDlssParametersSetInputSubrectangleSize);
NVN_PROC(nvnDlssParametersSetDepth);
NVN_PROC(nvnDlssParametersSetMotionVectors);
NVN_PROC(nvnDlssParametersSetExposureTexture);
NVN_PROC(nvnDlssParametersSetHistoryReset);
NVN_PROC(nvnDlssParametersSetJitterOffset);
NVN_PROC(nvnCommandBufferEvaluateDlss);
NVN_PROC(nvnCommandBufferDownsampleTextureView);
NVN_PROC(nvnCommandBufferTiledDownsample);
NVN_PROC(nvnCommandBufferTiledDownsampleTextureView);
NVN_PROC(nvnCommandBufferDiscardColor);
NVN_PROC(nvnCommandBufferDiscardDepthStencil);
NVN_PROC(nvnCommandBufferDrawTexture);

// DEPURACIÓN (probe_indices, 0.26w): the game's own objects for the GUI's two buffers (the x19 of their clear at start,
// the same addresses every run): their first 0x100 bytes, then every word in the process that points at one of them, with
// the 12 words before it (an object's vtable in main, its other fields): the GUI renderer that owns them.
static void dump_words(const char* what, uint64_t at, size_t n) {
    std::vector<uint64_t> w(n);
    iovec l{w.data(), n * 8}, r{reinterpret_cast<void*>(at), n * 8};
    if (syscall(SYS_process_vm_readv, getpid(), &l, 1, &r, 1, 0) != static_cast<ssize_t>(n * 8)) {
        NVN_LOG("%s %#llx: no se puede leer\n", what, static_cast<unsigned long long>(at));
        return;
    }
    for (size_t k = 0; k < n; k += 8) {
        std::string row;
        for (size_t j = k; j < std::min(n, k + 8); j++) {
            char b[24];
            snprintf(b, sizeof b, " %llx", static_cast<unsigned long long>(w[j]));
            row += b;
        }
        NVN_LOG("%s %#llx +0x%zx:%s\n", what, static_cast<unsigned long long>(at), k * 8, row.c_str());
    }
}
static void scan_for_gui_owners() {
    {  // 0.26y: the GUI's vertex/index allocator, *(main+0xc03acf8) (main+0x766090 takes its space there)
        const uint64_t slot = reinterpret_cast<uint64_t>(nnsdk::host().main_base) + 0xc03acf8;
        uint64_t alloc = 0;
        iovec l{&alloc, 8}, r{reinterpret_cast<void*>(slot), 8};
        if (syscall(SYS_process_vm_readv, getpid(), &l, 1, &r, 1, 0) == 8 && alloc) dump_words("asignador de la GUI", alloc, 16);
        else NVN_LOG("asignador de la GUI: *(main+0xc03acf8) = %#llx\n", static_cast<unsigned long long>(alloc));
        // 0.26z: the allocator works (0.26y): the GUI writes its vertices and indices into CPU staging buffers (+0x18,
        // +0x30; its constants into +0x48), and its draws read GPU buffers elsewhere. Something must copy staging to GPU
        // each frame; for the constants it happens. Access traps (reads too) on the first page of each staging buffer,
        // 15 times each, 30 ms apart: every reader and writer, with its caller (a copy shows memcpy's pc and its caller's lr).
        // 0.26z.1: on the page of the last bytes used (written last in a frame, so a reader has a chance to come first
        // after a re-arm), vertices and indices only, 12 rounds 25 ms apart. 0.26z's own traps caught the writers
        // (main+0x6edac indices, main+0x6edec vertices, memcpy from main+0x207db8 into the constants) and then crashed on a
        // race between threads, fixed in watch.cpp.
        uint64_t raw[6] = {};  // +0x18 base, +0x20 cap/used (two ints at +0x20, +0x28 is used), ...
        iovec lb{raw, sizeof raw}, rb{reinterpret_cast<void*>(alloc + 0x18), sizeof raw};
        if (alloc && syscall(SYS_process_vm_readv, getpid(), &lb, 1, &rb, 1, 0) == static_cast<ssize_t>(sizeof raw)) {
            const uint64_t vbase = raw[0], ibase = raw[3];
            const uint32_t vused = static_cast<uint32_t>(raw[2]), iused = static_cast<uint32_t>(raw[5]);
            const uint64_t at[2] = {vbase + (vused > 32 ? vused - 32 : 0), ibase + (iused > 32 ? iused - 32 : 0)};
            NVN_LOG("trampa de acceso: vértices %#llx (+%#x usados), índices %#llx (+%#x usados)\n",
                    static_cast<unsigned long long>(vbase), vused, static_cast<unsigned long long>(ibase), iused);
            for (int round = 0; round < (NVN_FLAG("trampas_staging_gui") ? 12 : 0); round++) {  // 0.26z2: only on request
                for (uint64_t x : at)
                    if (x) nnsdk::watch::debug_trap_access(x);
                usleep(25000);
            }
        }
    }
    return;  // 0.26w answered the rest (no owner holds the buffer objects)
    const uint64_t objects[2] = {0x68921c71d0ull, 0x68921c7310ull};  // vertices, indices (0.26u/0.26v: the same every run)
    for (uint64_t o : objects) dump_words("objeto de buffer de la GUI", o, 32);
    FILE* maps = fopen("/proc/self/maps", "r");
    if (!maps) return;
    std::vector<uint64_t> chunk((1u << 20) / 8);
    char line[512];
    int hits = 0;
    while (fgets(line, sizeof line, maps) && hits < 24) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {};
        if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3 || perms[0] != 'r' || perms[1] != 'w') continue;
        if (hi - lo > (8ull << 30) || strstr(line, "/dev/") || strstr(line, ".so")) continue;
        for (uint64_t at = lo; at < hi && hits < 24; at += 1u << 20) {
            const size_t want = static_cast<size_t>(std::min<uint64_t>(hi - at, 1u << 20));
            iovec local{chunk.data(), want}, remote{reinterpret_cast<void*>(at), want};
            const ssize_t got = syscall(SYS_process_vm_readv, getpid(), &local, 1, &remote, 1, 0);
            if (got <= 0) continue;
            const size_t words = static_cast<size_t>(got) / 8;
            for (size_t k = 0; k < words && hits < 24; k++) {
                if (chunk[k] != objects[0] && chunk[k] != objects[1]) continue;
                hits++;
                const uint64_t where = at + k * 8;
                NVN_LOG("dueño de la GUI: %#llx guarda %#llx\n", static_cast<unsigned long long>(where),
                        static_cast<unsigned long long>(chunk[k]));
                dump_words("dueño de la GUI, alrededor", where - 12 * 8, 20);
            }
        }
    }
    fclose(maps);
    NVN_LOG("dueño de la GUI: %d\n", hits);
}

// DEPURACIÓN (probe_indices): every 8-byte aligned word in the process that points into the GUI's index pages (the
// draws' address, +-64 KB) or its vertex buffer (0x680d500000 + 1 MB): the GUI renderer's own records of those buffers,
// with the words around them, to see what CPU pointer the game keeps next to the GPU address it draws from.
[[maybe_unused]] static void scan_for_gui_pointers(uint64_t gpu_address) {
    const uint64_t ilo = 0x680f000000ull, ihi = ilo + (4u << 20);  // the GUI index pool, whole
    const uint64_t vlo = 0x680d400000ull, vhi = vlo + (4u << 20);  // the vertex pool, whole
    FILE* maps = fopen("/proc/self/maps", "r");
    if (!maps) return;
    std::vector<uint64_t> chunk((1u << 20) / 8);
    char line[512];
    int hits = 0;
    while (fgets(line, sizeof line, maps) && hits < 64) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {};
        if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3 || perms[0] != 'r' || perms[1] != 'w') continue;
        if (hi - lo > (8ull << 30) || strstr(line, "/dev/") || strstr(line, ".so")) continue;
        for (uint64_t at = lo; at < hi && hits < 64; at += 1u << 20) {
            const size_t want = static_cast<size_t>(std::min<uint64_t>(hi - at, 1u << 20));
            iovec local{chunk.data(), want}, remote{reinterpret_cast<void*>(at), want};
            const ssize_t got = syscall(SYS_process_vm_readv, getpid(), &local, 1, &remote, 1, 0);
            if (got <= 0) continue;
            const size_t words = static_cast<size_t>(got) / 8;
            for (size_t k = 0; k < words && hits < 64; k++) {
                const uint64_t v = chunk[k];
                if (!((v >= ilo && v < ihi) || (v >= vlo && v < vhi))) continue;
                const uint64_t where = at + k * 8;
                if (where >= 0x680d400000ull && where < 0x6810000000ull) continue;  // inside the buffers themselves
                // The draw records (0.26s: from 0x651885ae48 on, index address, base vertex and a ring constant buffer each):
                // seen; past the first 4 of them, only what is not one.
                static int records = 0;
                if (k >= 3 && chunk[k - 1] == 0x120 && chunk[k - 3] == 0x7200000001ull) continue;
                if (k >= 2 && chunk[k - 2] == 0x100000005ull && records++ >= 4) continue;
                hits++;
                std::string around;
                for (size_t j = k >= 4 ? k - 4 : 0; j < std::min(words, k + 6); j++) {
                    char w[24];
                    snprintf(w, sizeof w, j == k ? " [%llx]" : " %llx", static_cast<unsigned long long>(chunk[j]));
                    around += w;
                }
                NVN_LOG("punteros de la GUI: %#llx guarda %#llx:%s\n", static_cast<unsigned long long>(where),
                        static_cast<unsigned long long>(v), around.c_str());
                // 0.26t: the records are in per-frame memory (0x6519...): a write trap on the pages of the first three draw
                // records (an index address): the next write there shows the code that builds the GUI's draws, which
                // should also be the code that writes (or skips) their geometry.
                static int trapped = 0;
                static uint64_t last_page = 0;
                if (v >= ilo && v < ihi && trapped < 3 && (where & ~0xfffull) != last_page) {
                    trapped++, last_page = where & ~0xfffull;
                    NVN_LOG("punteros de la GUI: trampa en la página de %#llx\n", static_cast<unsigned long long>(where));
                    nnsdk::watch::debug_trap(where, 8);
                }
            }
        }
    }
    fclose(maps);
    NVN_LOG("punteros de la GUI: %d\n", hits);
}

// DEPURACIÓN (probe_indices): the scan of every readable mapping for GUI-like indices, on its own thread.
[[maybe_unused]] static void scan_for_gui_indices(uint64_t gpu_address) {
    static const uint16_t two_quads[9] = {0, 1, 2, 3, 0xffff, 4, 5, 6, 7};
    const auto* pattern = reinterpret_cast<const uint8_t*>(two_quads);
    const size_t plen = sizeof two_quads;
    FILE* maps = fopen("/proc/self/maps", "r");
    if (!maps) return;
    NVN_LOG("busca índices de la GUI: empieza (los de la GPU en %#llx)\n", static_cast<unsigned long long>(gpu_address));
    std::vector<uint8_t> chunk((1u << 20) + plen);
    char line[512];
    int hits = 0;
    uint64_t scanned = 0;
    while (fgets(line, sizeof line, maps) && hits < 24) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {};
        if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3 || perms[0] != 'r') continue;
        if (hi - lo > (8ull << 30)) continue;  // reserved spans
        if (strstr(line, "[vvar]") || strstr(line, "/dev/") || strstr(line, ".so") || strstr(line, ".apk")) continue;
        for (uint64_t at = lo; at < hi && hits < 24; at += 1u << 20) {
            const size_t want = static_cast<size_t>(std::min<uint64_t>(hi - at, (1u << 20) + plen));
            iovec local{chunk.data(), want}, remote{reinterpret_cast<void*>(at), want};
            const ssize_t got = syscall(SYS_process_vm_readv, getpid(), &local, 1, &remote, 1, 0);
            if (got < static_cast<ssize_t>(plen)) continue;
            scanned += static_cast<uint64_t>(got);
            for (const uint8_t* q = chunk.data(); hits < 24;) {
                q = static_cast<const uint8_t*>(memmem(q, static_cast<size_t>(got) - (q - chunk.data()), pattern, plen));
                if (!q || q - chunk.data() >= (1 << 20)) break;
                const uint64_t where = at + static_cast<uint64_t>(q - chunk.data());
                if ((where & 1) == 0) {
                    hits++;
                    if (hits <= 3) {  // the u16 around it, and a write trap on its page: who writes GUI indices there
                        std::string around;
                        const uint8_t* from = q - std::min<ptrdiff_t>(q - chunk.data(), 32);
                        for (const uint8_t* r = from; r + 2 <= q + 48 && r + 2 <= chunk.data() + got; r += 2) {
                            char w[12];
                            snprintf(w, sizeof w, r == q ? " [%x" : " %x", r[0] | (r[1] << 8));
                            around += w;
                        }
                        NVN_LOG("busca índices de la GUI: alrededor de %#llx:%s\n", static_cast<unsigned long long>(where),
                                around.c_str());
                        // (0.26n trapped these: the ring is reused by other code, it caught a -1.0f stamper at main+0x7872e4)
                    }
                    char tail[128];
                    snprintf(tail, sizeof tail, "%s", line);
                    if (char* nl = strchr(tail, '\n')) *nl = 0;
                    NVN_LOG("busca índices de la GUI: %#llx (región %s)\n", static_cast<unsigned long long>(where), tail);
                }
                q += 2;
            }
        }
    }
    fclose(maps);
    NVN_LOG("busca índices de la GUI: %d encontrados en %llu MB leídos\n", hits, static_cast<unsigned long long>(scanned >> 20));
    scan_for_gui_pointers(gpu_address);
}

// DEPURACIÓN: see commands.h.
void nvn::probe_indices(const char* when, uint64_t address, int type, int count, int base_vertex) {
    // 0.26z9: off unless <data>/sonda_indices (its write traps fired on the replay's GUI copies, and the scans and logs are
    // done with).
    static const bool off = !NVN_FLAG("sonda_indices");
    if (off || !address || type < 0 || type > 2) return;
    // Once, at the 3000th recorded indexed draw: where in the whole process do GUI-like indices live? The GUI's index
    // buffers stay 0xffff at their GPU address and no CPU write ever reaches that page (the write trap never fires), so
    // the game may be writing them through another mapping of the same memory. The scan looks for the u16 sequence
    // 0 1 2 3 0xffff 4 5 6 7 (a strip of two quads, as the GUI draws) in every readable mapping and logs the hits.
    static std::atomic<int> recorded{0};
    const int nth = !strcmp(when, "grabado") ? recorded.fetch_add(1) : -1;
    // 0.26u: the index scan is done (a generic quad list, not the GUI's); only the pointer scan now, and earlier, so its
    // record traps have time to fire before the run ends.
    // 0.26v: the records that scan found are this runtime's own (recorded draws in the game's command memory, written
    // from libnnsdk); now the game's objects for the two buffers and who holds them.
    if (nth == 1500) std::thread(scan_for_gui_owners).detach();
    // From the 3000th on (well after the pools' first fill), a write trap on the index page of every 50th draw that
    // still reads the restart value, 8 at most: whether anything at all writes the GUI's indices once the game runs.
    if (nth >= 3000 && nth % 50 == 0 && !NVN_FLAG("sin_trampa_indices")) {
        static std::atomic<int> late{0};
        uint16_t first16 = 0;
        iovec l{&first16, 2}, r{reinterpret_cast<void*>(address), 2};
        if (type == 1 && syscall(SYS_process_vm_readv, getpid(), &l, 1, &r, 1, 0) == 2 && first16 == 0xffff &&
            late.fetch_add(1) < 8) {
            NVN_LOG("sonda índices: trampa tardía (dibujo %d) en la página de %#llx\n", nth, static_cast<unsigned long long>(address));
            nnsdk::watch::debug_trap(address, 2);
        }
    }
    // 24 of each stage: the same draws (the first of the run) are seen grabbed, submitted and replayed.
    static std::mutex m;
    static std::vector<std::pair<std::string, int>> counts;
    {
        std::lock_guard lock(m);
        auto it = std::find_if(counts.begin(), counts.end(), [&](const auto& c) { return c.first == when; });
        if (it == counts.end()) counts.push_back({when, 0}), it = counts.end() - 1;
        if (it->second++ >= 24) return;
    }
    const size_t size = type == 0 ? 1 : type == 1 ? 2 : 4;
    const int n = std::max(1, std::min(count, 8));
    uint8_t bytes[32] = {};
    iovec local{bytes, n * size}, remote{reinterpret_cast<void*>(address), n * size};
    const bool ok = syscall(SYS_process_vm_readv, getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n * size);
    std::string values;
    for (int k = 0; ok && k < n; k++) {
        uint32_t v = 0;
        memcpy(&v, bytes + k * size, size);
        values += " " + std::to_string(v);
    }
    NVN_LOG("sonda índices (%s): %#llx tipo %d n %d base %d:%s\n", when, static_cast<unsigned long long>(address), type,
            count, base_vertex, ok ? values.c_str() : " (no se puede leer)");
    // Still the restart value when the game hands the draw over: a one-shot write trap on the page, so the next write
    // there logs who writes it and when ("[trampa] escritura en ... desde pc ..."), or nothing if the game never does.
    // At most 8 traps a run. <data>/sin_trampa_indices: none.
    static std::atomic<int> traps{0};
    uint32_t first = 0;
    memcpy(&first, bytes, size);
    const uint32_t restart = type == 0 ? 0xffu : type == 1 ? 0xffffu : 0xffffffffu;
    if (ok && first == restart && !strcmp(when, "enviado") && !NVN_FLAG("sin_trampa_indices") && traps.fetch_add(1) < 8) {
        NVN_LOG("sonda índices: trampa de escritura en la página de %#llx\n", static_cast<unsigned long long>(address));
        nnsdk::watch::debug_trap(address, n * size);
    }
}
