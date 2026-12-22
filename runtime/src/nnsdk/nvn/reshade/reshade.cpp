// ReShade on Android (see reshade.h): the settings, an image loader on AImageDecoder, and one engine for the game's
// frames and one for frame generation's.

#include "nnsdk/nvn/reshade/reshade.h"

#include <android/bitmap.h>
#include <android/imagedecoder.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <memory>
#include <mutex>
#include <string>

#include "nnsdk/ini.h"
#include "nnsdk/nvn/nvn.h"
#include "nnsdk/nvn/reshade/engine.h"

namespace nvn::reshade {

namespace {

struct Settings {
    bool on = false;
    std::string preset;     // its full path ("" without one)
    long long preset_time = 0;  // its last change (an edit reloads it)
    bool operator==(const Settings& o) const { return on == o.on && preset == o.preset && preset_time == o.preset_time; }
};

std::string root() { return nnsdk::ini::data_dir() + "/reshade"; }

long long modified(const std::string& path) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return 0;
    return static_cast<long long>(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
}

// Looked at once a second; the ini only when it changed
Settings settings() {
    static std::mutex m;
    static Settings current;
    static long long stamp_seen = -1;
    static std::chrono::steady_clock::time_point checked{};
    std::lock_guard lock(m);
    const auto now = std::chrono::steady_clock::now();
    if (checked != std::chrono::steady_clock::time_point{} && now - checked < std::chrono::seconds(1)) return current;
    checked = now;
    const long long stamp = nnsdk::ini::stamp();
    if (stamp != stamp_seen) {
        stamp_seen = stamp;
        const nnsdk::ini::Values values = nnsdk::ini::read();
        auto get = [&](const char* name) {
            const auto it = values.find(name);
            return it == values.end() ? std::string() : nnsdk::ini::trim(it->second);
        };
        const std::string on = get("reshade");
        current.on = on == "1" || on == "on" || on == "true" || on == "yes";
        const std::string name = get("reshade_preset");
        current.preset = name.empty() ? std::string() : root() + "/presets/" + name;
    }
    current.preset_time = current.preset.empty() ? 0 : modified(current.preset);
    return current;
}

bool decode(const std::string& path, uint32_t width, uint32_t height, std::vector<uint8_t>& rgba) {
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    AImageDecoder* dec = nullptr;
    bool ok = AImageDecoder_createFromFd(fd, &dec) == ANDROID_IMAGE_DECODER_SUCCESS && dec;
    if (ok) {
        AImageDecoder_setAndroidBitmapFormat(dec, ANDROID_BITMAP_FORMAT_RGBA_8888);
        AImageDecoder_setUnpremultipliedRequired(dec, true);
        ok = AImageDecoder_setTargetSize(dec, static_cast<int32_t>(width), static_cast<int32_t>(height)) ==
             ANDROID_IMAGE_DECODER_SUCCESS;
    }
    if (ok) {
        rgba.assign(size_t(width) * height * 4, 0);
        ok = AImageDecoder_decodeImage(dec, rgba.data(), size_t(width) * 4, rgba.size()) == ANDROID_IMAGE_DECODER_SUCCESS;
    }
    if (dec) AImageDecoder_delete(dec);
    close(fd);
    return ok;
}

void write_status(const std::string& text) {
    const std::string path = root() + "/status.txt";
    if (FILE* f = fopen(path.c_str(), "w")) {
        fputs(text.c_str(), f);
        fputc('\n', f);
        fclose(f);
    }
}

class Runner {
public:
    explicit Runner(bool reports) : reports_(reports) {}

    bool apply(VkCommandBuffer cmd, VkFormat format, VkExtent2D extent, VkImage& image, VkImageView& view) {
        const Settings now = settings();
        if (!now.on || now.preset.empty()) {
            if (engine_ && engine_->loaded()) {
                engine_->reset();
                if (reports_) write_status("off");
            }
            loaded_for_ = {};
            return false;
        }
        if (format != VK_FORMAT_R8G8B8A8_UNORM && format != VK_FORMAT_R8G8B8A8_SRGB) return false;
        if (!extent.width || !extent.height || !image) return false;
        VkContext* c = vk();
        if (!c) return false;
        if (!engine_) engine_ = std::make_unique<Engine>(Gpu{c->gpu, c->device});
        if (!(now == loaded_for_) || engine_->width() != extent.width || engine_->height() != extent.height) {
            loaded_for_ = now;
            Options o;
            o.preset = now.preset;
            o.library = root() + "/library";
            o.load_image = decode;
            o.log = [this](const std::string& line) {
                if (reports_) NVN_LOG("%s\n", line.c_str());
            };
            const auto start = std::chrono::steady_clock::now();
            engine_->load(o, extent.width, extent.height);
            if (reports_) {
                const double ms =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                NVN_LOG("reshade: loaded in %.0f ms\n", ms);
                write_status(engine_->summary());
            }
            last_ = {};
        }
        if (!engine_->loaded()) return false;
        const auto t = std::chrono::steady_clock::now();
        const float frame_ms =
            last_ == std::chrono::steady_clock::time_point{} ? 16.7f
                                                             : std::chrono::duration<float, std::milli>(t - last_).count();
        last_ = t;
        return engine_->record(cmd, image, image, view, frame_ms);
    }

private:
    bool reports_;
    std::unique_ptr<Engine> engine_;
    Settings loaded_for_;
    std::chrono::steady_clock::time_point last_{};
};

Runner g_real(true), g_generated(false);

}  // namespace

bool apply(VkCommandBuffer cmd, VkImageView, VkFormat format, VkExtent2D extent, VkImage& image, VkImageView& view) {
    return g_real.apply(cmd, format, extent, image, view);
}

bool apply_generated(VkCommandBuffer cmd, VkImageView, VkFormat format, VkExtent2D extent, VkImage& image,
                     VkImageView& view) {
    return g_generated.apply(cmd, format, extent, image, view);
}

}  // namespace nvn::reshade
