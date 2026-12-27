// PS5 host: runs the player's own copy, an extracted game folder or a disc image, from /data/scarface
//   /data/scarface/game/default.xbe with its data folders, or /data/scarface/game.iso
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

extern const char kImageSha1[];  // of the xbe this was recompiled from, written by build.sh

namespace {

const std::filesystem::path kHome = "/data/scarface";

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
    std::ifstream f(kHome / "game" / IMAGE_XBE, std::ios::binary);
    if (f) return {std::istreambuf_iterator<char>(f), {}};
    auto disc = std::make_unique<kernel::Disc>();
    std::string error;
    std::vector<uint8_t> xbe;
    if (!disc->Open(kHome / "game.iso", error)) {
        LOGE("no game: %s/game/%s is missing and game.iso: %s", kHome.string().c_str(), IMAGE_XBE, error.c_str());
        return xbe;
    }
    disc->Load(IMAGE_XBE, xbe);
    if (xbe.empty()) LOGE("no readable %s in game.iso", IMAGE_XBE);
    else kernel::MountDisc(std::move(disc));
    return xbe;
}

}  // namespace

namespace app {
std::filesystem::path ExeDir() { return kHome; }
}

int main() {
    std::error_code ec;
    std::filesystem::create_directories(kHome, ec);
    chdir(kHome.string().c_str());
    logx::Init((kHome / "logs").string(), app::kGame.log);
    std::vector<uint8_t> xbe = LoadXbe();
    if (xbe.empty()) {
        logx::Flush();
        return 1;
    }
    std::string sha = Sha1(xbe);
    if (sha != kImageSha1) {
        LOGE("this build is for another release of the game: default.xbe is %s, the build's is %s", sha.c_str(), kImageSha1);
        logx::Flush();
        return 1;
    }
    if (app::kGame.init) app::kGame.init();
    if (!kernel::Boot(std::move(xbe), IMAGE_XBE, (kHome / "game").string(), (kHome / "hdd").string())) {
        logx::Flush();
        return 1;
    }
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        logx::Flush();
    }
}
