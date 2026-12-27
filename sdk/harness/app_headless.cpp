// the host side without a window: settings at their defaults, the run folder as the exe folder
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <thread>

#include "app/app.h"

namespace app {

Settings& Get() {
    static Settings s;
    return s;
}
void Load() {}
void Save() {}
void ApplyDisplay() {}
Mode Desktop() { return {1280, 720}; }
Mode Output() { return Desktop(); }
float RenderScale(uint32_t) { return 1.0f; }
bool Widescreen() { return true; }

#ifndef XBE_HOST_EXE_DIR  // a host with a fixed folder defines this and its own
std::filesystem::path ExeDir() {
    static const std::filesystem::path dir = std::filesystem::current_path();
    return dir;
}
#endif
int Instance() {
    static const int n = [] {
        const char* e = std::getenv("INSTANCE");
        return e ? std::atoi(e) : 0;
    }();
    return n;
}
void* Window() { return nullptr; }

bool OpenSplash() { return false; }
void SplashFirstFrame() {}
void CloseSplash() {}
void OpenGameWindow(bool) {}
bool StartHandover() { return false; }
bool HandingOver() { return false; }
void FinishHandover() {}

std::recursive_mutex& UiLock() {
    static std::recursive_mutex m;
    return m;
}

// The display paces the 60 fps mode. This only keeps frames from coming early, as the game's animations count any frame
// as 16 ms at least and so gain time on a shorter one. The least is a little under the display's 16.68 ms, so that a late
// wake-up here does not miss a picture there.
void Pace() {
    using clock = std::chrono::steady_clock;
    constexpr auto kLeast = std::chrono::microseconds(16400), kSpin = std::chrono::microseconds(1000);
    static clock::time_point last = clock::now();
    if (!Get().experimental_60fps) return;
    std::this_thread::sleep_until(last + kLeast - kSpin);
    while (clock::now() < last + kLeast) std::this_thread::yield();
    last = clock::now();
}

}  // namespace app
