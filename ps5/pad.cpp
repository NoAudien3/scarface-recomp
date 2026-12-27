// up to four signed in users' controllers through libScePad
#include <array>
#include <mutex>

#include "app/app.h"
#include "core/log.h"
#include "pad_map.h"

namespace input {

namespace {
std::mutex g_lock;
std::array<int, 4> g_handles{-1, -1, -1, -1};

void OpenAll() {
    static bool done = false;
    if (done) return;
    done = true;
    sceUserServiceInitialize(nullptr);
    if (int rc = scePadInit()) LOGE("pad: scePadInit failed (%08X)", unsigned(rc));
    int users[4] = {-1, -1, -1, -1};
    sceUserServiceGetLoginUserIdList(users);
    size_t port = 0;
    for (int user : users) {
        if (user < 0) continue;
        int h = scePadOpen(user, 0, 0, nullptr);
        if (h < 0) {
            LOGE("pad: scePadOpen failed (%08X)", unsigned(h));
            continue;
        }
        scePadSetVibrationMode(h, 2);  // two motor strengths, as the console's pad has
        g_handles[port++] = h;
    }
}
}  // namespace

void Init() {
    std::lock_guard<std::mutex> lock(g_lock);
    OpenAll();
}

Pad Poll(int port) {
    Pad p;
    if (port < 0 || port > 3) return p;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        OpenAll();
        ScePadData d{};
        if (g_handles[size_t(port)] >= 0 && !scePadReadState(g_handles[size_t(port)], &d)) p = pad_map::ToXbox(d);
    }
    if (app::kGame.pad) app::kGame.pad(port, p);
    return p;
}

uint16_t HeldOnAnyController() { return 0; }  // the Windows launcher's

void Rumble(int port, uint16_t left, uint16_t right) {
    if (port < 0 || port > 3) return;
    if (app::kGame.rumble) app::kGame.rumble(port, left, right);
    std::lock_guard<std::mutex> lock(g_lock);
    ScePadVibration v{uint8_t(left >> 8), uint8_t(right >> 8)};
    if (g_handles[size_t(port)] >= 0) scePadSetVibration(g_handles[size_t(port)], &v);
}

}  // namespace input
