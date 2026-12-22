// nn::bcat: la caché de entregas (BCAT), por donde Capcom manda contenido gratuito (las actualizaciones de título
// "TU_verNNN" desbloquean el DLC gratuito) y noticias. Sin conexión no se descarga nada, pero la caché que dejó una
// consola (o la que se comparte para emuladores) se sirve tal cual: el juego (main+0x843900 en 1.5.2) recorre las
// carpetas, abre cada una, lee sus entradas (0x38 bytes: nombre, tamaño, digest) y pasa cada archivo a su lector.
// Es la misma API en 1.5.2 y 1.6.1, y los datos no dependen de la versión del juego.
//
// De dónde sale: <datos>/bcat con el formato de los emuladores (directories/<carpeta>/files/<archivo> y, si está,
// directories/<carpeta>/files.meta para el digest), o si no hay, las cuatro carpetas del DLC gratuito (TU_ver121 a
// TU_ver151) que Nintendo servía, integradas. Siempre activa (sin interruptor ni ajuste). Sincronizar termina
// enseguida: con caché, bien (el juego la lee); sin caché, con el error que da el SDK sin internet.
//
// Los objetos los reserva el juego. DeliveryCacheFile/Directory son en el SDK un puntero al objeto IPC (nulo =
// cerrado): aquí apuntan a la carpeta o el archivo servido. DeliveryCacheProgress (0x258 bytes) guarda en +0x58 el
// estado que lee GetStatus y detrás el resto del progreso: se mantiene ese layout.

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "nnsdk/ini.h"
#include "nnsdk/nvn/flags.h"
#include "nnsdk/types.h"

namespace nn::bcat {

struct FileName {
    char value[32];
};
struct DirectoryName {
    bool IsValid() const;
    char value[32];
};
struct DeliveryCacheDirectoryEntry {
    FileName name;
    int64_t size;
    uint8_t digest[16];
};
static_assert(sizeof(DeliveryCacheDirectoryEntry) == 0x38);

enum DeliveryCacheProgressStatus {
    DeliveryCacheProgressStatus_Queued = 0,
    DeliveryCacheProgressStatus_Done = 9,
};

namespace {

// Módulo bcat (122), con los mismos códigos que pone el SDK en el lado del cliente: 1 nombre no válido,
// 4 ya montado, 5 sin montar, 6 ya abierto, 7 sin abrir, 8 ninguna petición de internet aceptada.
// 2 es el "no existe" del servicio.
constexpr Result kResultInvalidArgument{122 | (1 << 9)};
constexpr Result kResultNotFound{122 | (2 << 9)};
constexpr Result kResultAlreadyMounted{122 | (4 << 9)};
constexpr Result kResultNotMounted{122 | (5 << 9)};
constexpr Result kResultAlreadyOpen{122 | (6 << 9)};
constexpr Result kResultNotOpen{122 | (7 << 9)};
constexpr Result kResultInternetRequestNotAccepted{122 | (8 << 9)};

std::atomic<bool> g_mounted{false};

struct CacheFile {
    std::string name;
    std::vector<uint8_t> data;
    uint8_t digest[16] = {};
};
struct CacheDir {
    std::string name;
    std::vector<CacheFile> files;
};
std::vector<CacheDir> g_cache;
std::once_flag g_cache_once;

uint8_t hex_digit(char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; }

// The free DLC set, as Nintendo's server delivered it (file contents and the digests of its files.meta)
void builtin_cache() {
    static const struct {
        const char *dir, *file, *data, *digest;
    } kFree[] = {
        {"TU_ver121", "TU121", "110\r\n", "17e3da061bb9efb7675a3b06f688f6e1"},
        {"TU_ver131", "TU131", "210\r\n", "3670f6f559955b82c3f1d4f0e7123e4d"},
        {"TU_ver141", "TU141", "310\r\n", "397a078410572f669d4bb4482e62eea7"},
        {"TU_ver151", "TU151", "410\r\n", "27de9766f0a9697478b56ababe65cae7"},
    };
    for (const auto& e : kFree) {
        CacheFile f;
        f.name = e.file;
        f.data.assign(e.data, e.data + strlen(e.data));
        for (int k = 0; k < 16; k++) f.digest[k] = static_cast<uint8_t>(hex_digit(e.digest[2 * k]) << 4 | hex_digit(e.digest[2 * k + 1]));
        g_cache.push_back({e.dir, {std::move(f)}});
    }
}

// <datos>/bcat/directories/<dir>/files/<file> (+ files.meta: u32 count, then 0x80-byte entries: name[32], data id,
// size, digest[16])
bool folder_cache() {
    const std::string root = nnsdk::ini::data_dir() + "/bcat/directories";
    DIR* d = opendir(root.c_str());
    if (!d) return false;
    while (const dirent* e = readdir(d)) {
        if (e->d_name[0] == '.' || strlen(e->d_name) >= 32) continue;
        CacheDir dir{e->d_name, {}};
        const std::string files = root + "/" + e->d_name + "/files";
        std::vector<uint8_t> meta;
        if (FILE* m = fopen((root + "/" + e->d_name + "/files.meta").c_str(), "rb")) {
            uint8_t buf[4096];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, m)) > 0) meta.insert(meta.end(), buf, buf + n);
            fclose(m);
        }
        if (DIR* fd = opendir(files.c_str())) {
            while (const dirent* fe = readdir(fd)) {
                if (fe->d_name[0] == '.' || strlen(fe->d_name) >= 32) continue;
                CacheFile f;
                f.name = fe->d_name;
                if (FILE* fp = fopen((files + "/" + fe->d_name).c_str(), "rb")) {
                    uint8_t buf[4096];
                    size_t n;
                    while ((n = fread(buf, 1, sizeof buf, fp)) > 0) f.data.insert(f.data.end(), buf, buf + n);
                    fclose(fp);
                } else {
                    continue;
                }
                for (size_t at = 4; at + 0x40 <= meta.size(); at += 0x80) {
                    if (strncmp(reinterpret_cast<const char*>(&meta[at]), fe->d_name, 32) == 0) {
                        memcpy(f.digest, &meta[at + 0x30], 16);
                        break;
                    }
                }
                dir.files.push_back(std::move(f));
            }
            closedir(fd);
        }
        if (!dir.files.empty()) g_cache.push_back(std::move(dir));
    }
    closedir(d);
    return !g_cache.empty();
}

void load_cache() {
    std::call_once(g_cache_once, [] {
        if (folder_cache()) {
            printf("[bcat] delivery cache from the data folder's bcat: %zu folder(s)\n", g_cache.size());
        } else {
            builtin_cache();
            printf("[bcat] delivery cache: the free DLC set (TU_ver121-151), built in\n");
        }
    });
}

const CacheDir* find_dir(const char* name) {
    for (const CacheDir& d : g_cache)
        if (strncmp(d.name.c_str(), name, 32) == 0) return &d;
    return nullptr;
}

}  // namespace

class DeliveryCacheFile {
public:
    DeliveryCacheFile();
    ~DeliveryCacheFile();
    Result Open(const char* path);
    Result Open(const DirectoryName& directory, const FileName& file);
    Result Read(size_t* read, int64_t offset, void* buffer, size_t size);
    int64_t GetSize();
    void Close();

private:
    void* handle_;
};

class DeliveryCacheDirectory {
public:
    DeliveryCacheDirectory();
    ~DeliveryCacheDirectory();
    Result Open(const DirectoryName& name);
    Result Read(int* count, DeliveryCacheDirectoryEntry* entries, int max);
    void Close();

private:
    void* handle_;
};

class DeliveryCacheProgress {
public:
    DeliveryCacheProgress();
    ~DeliveryCacheProgress();
    void Update();
    DeliveryCacheProgressStatus GetStatus() const;
    Result GetResult() const;

private:
    friend Result RequestSyncDeliveryCache(DeliveryCacheProgress* progress);

    [[maybe_unused]] uint8_t mutex_[0x20];
    [[maybe_unused]] void* handle_;              // +0x20: el objeto IPC del progreso
    [[maybe_unused]] uint8_t event_[0x28];       // +0x28
    [[maybe_unused]] bool event_attached_;       // +0x50
    [[maybe_unused]] uint8_t pad_[7];
    int32_t status_;                             // +0x58: DeliveryCacheProgressImpl (0x200 bytes)
    uint32_t result_;                            // +0x5c
    [[maybe_unused]] uint8_t impl_rest_[0x1f8];  // carpeta y archivo actuales, bytes bajados…
};
static_assert(sizeof(DeliveryCacheProgress) == 0x258);

void Initialize() {}

Result MountDeliveryCacheStorage() {
    load_cache();
    if (g_mounted.exchange(true)) return kResultAlreadyMounted;
    return ResultSuccess;
}

void UnmountDeliveryCacheStorage() { g_mounted = false; }

Result EnumerateDeliveryCacheDirectory(int* count, DirectoryName* names, int max) {
    if (!g_mounted) return kResultNotMounted;
    int n = 0;
    for (const CacheDir& d : g_cache) {
        if (n >= max) break;
        memset(names[n].value, 0, sizeof names[n].value);
        memcpy(names[n].value, d.name.data(), std::min<size_t>(d.name.size(), 31));
        n++;
    }
    *count = n;
    return ResultSuccess;
}

// El SDK mira nifm antes de pedir nada y devuelve 8 sin tocar el progreso. Aquí además el progreso
// queda terminado con ese error, por si el juego lo consultara igualmente: nunca se queda esperando.
Result RequestSyncDeliveryCache(DeliveryCacheProgress* progress) {
    load_cache();
    progress->status_ = DeliveryCacheProgressStatus_Done;
    if (!g_cache.empty()) {  // (the cache there is: what a sync would leave)
        progress->result_ = 0;
        return ResultSuccess;
    }
    progress->result_ = kResultInternetRequestNotAccepted.value;
    return kResultInternetRequestNotAccepted;
}

DeliveryCacheProgress::DeliveryCacheProgress() { memset(this, 0, sizeof *this); }
DeliveryCacheProgress::~DeliveryCacheProgress() {}
void DeliveryCacheProgress::Update() {}  // no hay descarga que avance
DeliveryCacheProgressStatus DeliveryCacheProgress::GetStatus() const {
    return static_cast<DeliveryCacheProgressStatus>(status_);
}
Result DeliveryCacheProgress::GetResult() const { return {result_}; }

DeliveryCacheFile::DeliveryCacheFile() : handle_(nullptr) {}
DeliveryCacheFile::~DeliveryCacheFile() {}

// "carpeta/archivo", con la carpeta de 1 a 32 caracteres, como valida el SDK antes de llamar al servicio.
Result DeliveryCacheFile::Open(const char* path) {
    const char* slash = path ? strchr(path, '/') : nullptr;
    if (!slash || slash == path || slash - path > 32 || !slash[1]) return kResultInvalidArgument;
    if (handle_) return kResultAlreadyOpen;
    if (!g_mounted) return kResultNotMounted;
    const std::string dir(path, slash - path);
    if (const CacheDir* d = find_dir(dir.c_str()))
        for (const CacheFile& f : d->files)
            if (strncmp(f.name.c_str(), slash + 1, 32) == 0) {
                handle_ = const_cast<CacheFile*>(&f);
                return ResultSuccess;
            }
    return kResultNotFound;
}

// La forma de SDK 9 (MH Stories 2): carpeta y archivo por separado. No hay caché de entrega: no existe.
Result DeliveryCacheFile::Open(const DirectoryName& directory, const FileName& file) {
    if (!directory.value[0] || !file.value[0]) return kResultInvalidArgument;
    if (handle_) return kResultAlreadyOpen;
    if (!g_mounted) return kResultNotMounted;
    if (const CacheDir* d = find_dir(directory.value))
        for (const CacheFile& f : d->files)
            if (strncmp(f.name.c_str(), file.value, 32) == 0) {
                handle_ = const_cast<CacheFile*>(&f);
                return ResultSuccess;
            }
    return kResultNotFound;
}

// Como valida el SDK: 1 a 32 caracteres de [A-Za-z0-9_-].
bool DirectoryName::IsValid() const {
    size_t n = 0;
    while (n < sizeof value && value[n]) {
        const char c = value[n++];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    return n > 0 && n < sizeof value;
}

Result DeliveryCacheFile::Read(size_t* read, int64_t offset, void* buffer, size_t size) {
    *read = 0;
    if (!handle_) return kResultNotOpen;
    const CacheFile& f = *static_cast<const CacheFile*>(handle_);
    if (offset < 0 || static_cast<size_t>(offset) >= f.data.size()) return ResultSuccess;
    const size_t n = std::min(size, f.data.size() - static_cast<size_t>(offset));
    memcpy(buffer, f.data.data() + offset, n);
    *read = n;
    return ResultSuccess;
}

// El SDK aborta si no está abierto; el juego solo la llama tras abrir con éxito (main+0x6c3eb1c).
int64_t DeliveryCacheFile::GetSize() {
    return handle_ ? static_cast<int64_t>(static_cast<const CacheFile*>(handle_)->data.size()) : 0;
}

void DeliveryCacheFile::Close() { handle_ = nullptr; }

DeliveryCacheDirectory::DeliveryCacheDirectory() : handle_(nullptr) {}
DeliveryCacheDirectory::~DeliveryCacheDirectory() {}

Result DeliveryCacheDirectory::Open(const DirectoryName& name) {
    if (!name.value[0]) return kResultInvalidArgument;
    if (handle_) return kResultAlreadyOpen;
    if (!g_mounted) return kResultNotMounted;
    if (const CacheDir* d = find_dir(name.value)) {
        handle_ = const_cast<CacheDir*>(d);
        return ResultSuccess;
    }
    return kResultNotFound;
}

void DeliveryCacheDirectory::Close() { handle_ = nullptr; }

Result DeliveryCacheDirectory::Read(int* count, DeliveryCacheDirectoryEntry* entries, int max) {
    *count = 0;
    if (!handle_) return kResultNotOpen;
    const CacheDir& d = *static_cast<const CacheDir*>(handle_);
    int n = 0;
    for (const CacheFile& f : d.files) {
        if (n >= max) break;
        DeliveryCacheDirectoryEntry& e = entries[n++];
        memset(&e, 0, sizeof e);
        memcpy(e.name.value, f.name.data(), std::min<size_t>(f.name.size(), 31));
        e.size = static_cast<int64_t>(f.data.size());
        memcpy(e.digest, f.digest, 16);
    }
    *count = n;
    return ResultSuccess;
}

}  // namespace nn::bcat
