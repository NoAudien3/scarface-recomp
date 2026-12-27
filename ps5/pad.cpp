// up to four signed in users' controllers through libScePad
#include <algorithm>
#include <array>
#include <chrono>
#include <mutex>

#include "app/app.h"
#include "core/log.h"
#include "pad_map.h"

namespace input {

namespace {
std::mutex g_lock;
struct Player {
    int user = -1, handle = -1;
};
std::array<Player, 4> g_players;  // the first is the user who started the game

int Open(int user) {
    int h = scePadOpen(user, 0, 0, nullptr);
    if (h >= 0) scePadSetVibrationMode(h, 2);  // two motor strengths, as the console's pad has
    return h;
}

// once a second: opens the pads of users who signed in, and of those whose pad did not open before
void Scan() {
    using Clock = std::chrono::steady_clock;
    static Clock::time_point next;
    if (Clock::now() < next) return;
    if (next == Clock::time_point{}) {
        sceUserServiceInitialize(nullptr);
        sceUserServiceGetInitialUser(&g_players[0].user);
        if (int rc = scePadInit()) LOGE("pad: scePadInit failed (%08X)", unsigned(rc));
    }
    next = Clock::now() + std::chrono::seconds(1);
    int users[4] = {-1, -1, -1, -1};
    if (sceUserServiceGetLoginUserIdList(users) < 0) return;
    for (Player& p : g_players) {
        if (&p == &g_players[0] || p.user < 0 || std::ranges::count(users, p.user)) continue;
        if (p.handle >= 0) scePadClose(p.handle);
        p = {};
    }
    for (int user : users) {
        if (user < 0 || std::ranges::count(g_players, user, &Player::user)) continue;
        auto free = std::ranges::find(g_players, -1, &Player::user);
        if (free != g_players.end()) free->user = user;
    }
    for (Player& p : g_players) {
        if (p.user < 0 || p.handle >= 0) continue;
        p.handle = Open(p.user);
        static int said = 0;
        if (p.handle < 0 && said++ < 4) LOGE("pad: scePadOpen failed (%08X)", unsigned(p.handle));
    }
}
}  // namespace

void Init() {
    std::lock_guard<std::mutex> lock(g_lock);
    Scan();
}

Pad Poll(int port) {
    Pad p;
    if (port < 0 || port > 3) return p;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        Scan();
        ScePadData d{};
        if (g_players[size_t(port)].handle >= 0 && !scePadReadState(g_players[size_t(port)].handle, &d)) p = pad_map::ToXbox(d);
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
    if (g_players[size_t(port)].handle >= 0) scePadSetVibration(g_players[size_t(port)].handle, &v);
}

}  // namespace input
