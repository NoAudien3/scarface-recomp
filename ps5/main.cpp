// PS5 host: runs the player's own copy, an extracted game folder or a disc image, from /data/scarface, or as an
// installed title also from its own folder
//   /data/scarface/game/default.xbe with its data folders, or /data/scarface/game.iso
//   /data/scarface/30fps, a file or folder with anything in it or nothing, keeps the title to the console's 30 fps
//   /data/scarface/logs has a log for each start, and beside it a _crash.txt when that one ended in a fault
//   and a _stuck.txt when a loading screen did not end
//   /data/scarface/logs and /data/scarface/hdd (saves) are made here
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <thread>

#include "app/app.h"
#include "core/log.h"
#include "image_symbols.h"
#include "kernel/crypto.h"
#include "kernel/disc.h"
#include "kernel/kernel.h"
#include <xmmintrin.h>
#include "sce.h"
#ifdef XBE_PS5_TITLE
#include "cpu/x86_ops.h"
#include "crash.h"
#include "title.h"
#endif

extern const char kImageSha1[];  // of the xbe this was recompiled from, written by build.sh

namespace {

bool HasGame(const std::filesystem::path& dir) {
    return std::ifstream(dir / "game" / IMAGE_XBE).good() || std::ifstream(dir / "game.iso").good();
}

const std::filesystem::path& Home() {
    static const std::filesystem::path home = [] {
#ifdef XBE_PS5_TITLE
        std::error_code ec;
        std::filesystem::create_directories("/data/scarface/logs", ec);
        // also when the shared folder is out of reach, so that there is a log somewhere
        if (ec || (!HasGame("/data/scarface") && HasGame("/app0"))) return "/app0";
#endif
        return "/data/scarface";
    }();
    return home;
}

std::string Sha1(const std::vector<uint8_t>& data) {
    alignas(8) uint8_t ctx[128];
    uint8_t digest[20];
    crypto::ShaInit(ctx);
    crypto::ShaUpdate(ctx, data.data(), data.size());
    crypto::ShaFinal(ctx, digest);
    std::string s;
    for (uint8_t b : digest) s += "0123456789abcdef"[b >> 4], s += "0123456789abcdef"[b & 15];
    return s;
}

// an extracted folder first, then a disc image, which is mounted as D:
std::vector<uint8_t> LoadXbe() {
    std::ifstream f(Home() / "game" / IMAGE_XBE, std::ios::binary);
    if (f) return {std::istreambuf_iterator<char>(f), {}};
    auto disc = std::make_unique<kernel::Disc>();
    std::string error;
    std::vector<uint8_t> xbe;
    if (!disc->Open(Home() / "game.iso", error)) {
        LOGE("no game: %s/game/%s is missing and game.iso: %s", Home().string().c_str(), IMAGE_XBE, error.c_str());
        return xbe;
    }
    disc->Load(IMAGE_XBE, xbe);
    if (xbe.empty()) LOGE("no readable %s in game.iso", IMAGE_XBE);
    else kernel::MountDisc(std::move(disc));
    return xbe;
}

}  // namespace

namespace app {
std::filesystem::path ExeDir() { return Home(); }
}

// the log is out of sight on a console: what stops the game from starting is also shown on the screen
int Fail(const char* text) {
    struct {
        char unused[45], message[3075];
    } note{};
    std::snprintf(note.message, sizeof(note.message), "Scarface-The World is Yours: %s", text);
    sceKernelSendNotificationRequest(0, &note, sizeof(note), 0);
    logx::Flush();
    return 1;
}

int main() {
    _mm_setcsr(0x1F80);  // the console starts programs with denormals flushed to zero, the game expects them
#ifdef XBE_PS5_TITLE
    title::Start();
#endif
    std::error_code ec;
    std::filesystem::create_directories(Home(), ec);
    chdir(Home().string().c_str());
    logx::Init((Home() / "logs").string(), app::kGame.log);
#ifdef XBE_PS5_TITLE
    crash::Install(std::filesystem::path(logx::Path()).replace_extension().string() + "_crash.txt", X86FuncMappings);
    title::Share((Home() / "logs").string());
    title::Share((Home() / "hdd").string());
    // 60 fps unless there is a file or folder named 30fps beside the game
    app::Get().experimental_60fps = !std::filesystem::exists(Home() / "30fps", ec);
    LOGR("frame rate: up to %d fps", app::Get().experimental_60fps ? 60 : 30);
    // and a better picture than the console's, each part with a file or folder that turns it off or on
    auto there = [&ec](const char* name) { return std::filesystem::exists(Home() / name, ec); };
    app::Get().aniso = 16;
    app::Get().antialiasing = there("noantialiasing") ? app::AntiAliasing::Off : app::AntiAliasing::Fxaa;
    app::Get().view_distance = there("normalview") ? 1.0f : there("farview") ? 2.0f : 1.5f;
    app::Get().render_percent = there("supersampling") ? 150 : 100;
    LOGR("picture: view distance x%.1f, edges %s, drawn at %u%%", app::Get().view_distance,
         app::Get().antialiasing == app::AntiAliasing::Fxaa ? "smoothed" : "as they are", app::Get().render_percent);
#endif
    std::vector<uint8_t> xbe = LoadXbe();
    if (xbe.empty()) return Fail("no game found. Copy it to /data/scarface/game.iso");
    std::string sha = Sha1(xbe);
    if (sha != kImageSha1) {
        LOGE("this build is for another release of the game: default.xbe is %s, the build's is %s", sha.c_str(), kImageSha1);
        return Fail("game.iso is not the release this was built from");
    }
    if (app::kGame.init) app::kGame.init();
    if (!kernel::Boot(std::move(xbe), IMAGE_XBE, (Home() / "game").string(), (Home() / "hdd").string()))
        return Fail("could not start. See the log in /data/scarface/logs");
    for (unsigned second = 1;; second++) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
#ifdef XBE_PS5_TITLE
        if (second % 10 == 0) crash::Memory();
        crash::Watch();
#endif
        logx::Flush();
    }
}
