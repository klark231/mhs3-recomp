// Turbo: the game itself runs faster (or slower), not the port. Unreal Engine takes all its time from
// nn::os::GetSystemTick (FPlatformTime on the console): its frame time is the ticks that passed since the last frame,
// clamped by the engine's maximum step. So Turbo runs that tick percent/100 as fast (os.cpp, set_game_speed: continuous,
// never backwards; its sleeps shortened alike): the engine lets frames out sooner (the pacing goes up by as much,
// nvn/window.cpp) and each step is longer.
//
// On and off with host().input->turbo (the touch controls' Turbo button and the controller hotkey, both in the loader);
// how fast is mhs3.ini turbo_speed, in percent (200 when not set; 10 to 1000), read again when the file changes.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

#include "nnsdk/host.h"
#include "nnsdk/ini.h"
#include "nnsdk/runtime.h"

namespace {

int turbo_percent() {
    static long long stamp_seen = -1;
    static int percent = 200;
    const long long stamp = nnsdk::ini::stamp();
    if (stamp != stamp_seen) {
        stamp_seen = stamp;
        const nnsdk::ini::Values values = nnsdk::ini::read();
        const auto it = values.find("turbo_speed");
        const int v = it == values.end() ? 200 : atoi(it->second.c_str());
        percent = v >= 10 && v <= 1000 ? v : 200;
    }
    return percent;
}

void speed_thread() {
    NnsdkInput* in = nnsdk::host().input;
    if (!in) return;
    bool was_on = false;
    int logged = 0;
    for (;;) {
        const bool on = in->turbo.load(std::memory_order_relaxed) != 0;
        const int percent = on ? turbo_percent() : 100;
        if (on != was_on || (on && percent != logged)) {
            nnsdk::set_game_speed(static_cast<double>(percent) / 100.0);
            printf("[turbo] %s (%d %%)\n", on ? "on" : "off", percent);
            logged = percent;
            was_on = on;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(33));
    }
}

}  // namespace

namespace nnsdk {
void start_game_speed() {
    static std::once_flag once;
    std::call_once(once, [] { std::thread(speed_thread).detach(); });
}
}  // namespace nnsdk
