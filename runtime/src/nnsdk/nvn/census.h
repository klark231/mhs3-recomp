#pragma once
// Pass census: every render pass of one frame of the game (log.txt, "[census n]" lines): the size of its attachments,
// the format of the first colour and of the depth, the rectangle its draws can touch and the viewport when it begins.
// Once at presented frame 900 and 90 presented frames after census_after_change (time for the game to remake its
// targets after a change of its scene's size). Says which passes are the 3D scene's and which the final picture's. At
// most 160 lines per census (executor.cpp, census_pass).

#include <atomic>

namespace nvn::census {

inline std::atomic<int> countdown{900};  // presented frames to go; <0: none
inline std::atomic<bool> wanted{false};  // the next frame of the game is counted
inline std::atomic<int> number{0};

// From the presenting thread, once a presented frame (window.cpp)
inline void tick() {
    const int left = countdown.load(std::memory_order_relaxed);
    if (left < 0) return;
    if (left == 0) {
        wanted.store(true);
        countdown.store(-1);
    } else {
        countdown.store(left - 1, std::memory_order_relaxed);
    }
}
// After the game's scene changed size: another census once its targets are remade
inline void after_change() { countdown.store(90); }

}  // namespace nvn::census
