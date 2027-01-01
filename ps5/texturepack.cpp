// Texture packs and dumps without Windows' image codecs: DDS files alone, read once at the start. The names and keys are
// the Windows app's, so a pack of DDS files works in both. ps5/hd makes one from the player's own disc.
#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "gpu/shaders.h"
#include "gpu/texturedumper.h"

namespace gpu::texturedumper {
namespace {

namespace fs = std::filesystem;

constexpr uint32_t kMaxSide = 4096;
constexpr size_t kKeyDigits = 16;
// byte offsets in a DDS file: "DDS ", DDS_HEADER, then DDS_HEADER_DXT10 when the FourCC is DX10
constexpr size_t kHeaderFlags = 8, kHeight = 12, kWidth = 16, kLinearSize = 20, kMipCount = 28, kPixelSize = 76, kPixelFlags = 80,
                 kFourCC = 84, kBitCount = 88, kRedMask = 92, kCaps = 108, kHeaderBytes = 128, kDx10Bytes = 148;
constexpr uint32_t kFlagMips = 0x20000, kPixelFourCC = 4, kPixelRgb = 0x40, kPixelAlpha = 1;

// textures.pack, every image in one file: this, the count, then key, offset and size of each (make_pack.py's one_file)
constexpr char kOneFile[] = "SCTXPK1\n";

struct Where {
    std::string path;
    uint64_t at = 0, size = 0;  // all of the file when 0
};

struct Pack {
    bool listed = false, dumping = false;
    std::unordered_map<uint64_t, Where> files;  // by key; written once, before the first draw
    fs::path dumps;
    std::once_flag worker;
    std::mutex lock;  // everything below
    std::condition_variable wake;
    std::deque<uint64_t> asked;
    std::unordered_map<uint64_t, std::optional<Image>> loaded;  // no image: still loading
    std::unordered_set<uint64_t> bad, dumped;
};
Pack& P() {
    static Pack* p = new Pack;  // the worker outlives main
    return *p;
}

constexpr uint32_t FourCC(const char (&s)[5]) {
    return uint32_t(uint8_t(s[0])) | uint32_t(uint8_t(s[1])) << 8 | uint32_t(uint8_t(s[2])) << 16 | uint32_t(uint8_t(s[3])) << 24;
}
uint32_t Read32(const std::vector<uint8_t>& b, size_t at) {
    uint32_t v;
    std::memcpy(&v, &b[at], 4);
    return v;
}

// 0: not a format packs use
uint32_t Pitch(DXGI_FORMAT f, uint32_t w) {
    switch (f) {
        case DXGI_FORMAT_BC1_UNORM: return (w + 3) / 4 * 8;
        case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC7_UNORM: return (w + 3) / 4 * 16;
        case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM: return w * 4;
        default: return 0;
    }
}
bool Blocks(DXGI_FORMAT f) { return f != DXGI_FORMAT_B8G8R8A8_UNORM && f != DXGI_FORMAT_R8G8B8A8_UNORM; }

DXGI_FORMAT FileFormat(const std::vector<uint8_t>& f, size_t& data) {
    data = kHeaderBytes;
    uint32_t cc = Read32(f, kFourCC);
    if (Read32(f, kPixelFlags) & kPixelFourCC) {
        if (cc == FourCC("DXT1")) return DXGI_FORMAT_BC1_UNORM;
        if (cc == FourCC("DXT3")) return DXGI_FORMAT_BC2_UNORM;
        if (cc == FourCC("DXT5")) return DXGI_FORMAT_BC3_UNORM;
        if (cc != FourCC("DX10") || f.size() < kDx10Bytes) return DXGI_FORMAT_UNKNOWN;
        data = kDx10Bytes;
        return DXGI_FORMAT(Read32(f, kHeaderBytes));
    }
    if (!(Read32(f, kPixelFlags) & kPixelRgb) || Read32(f, kBitCount) != 32) return DXGI_FORMAT_UNKNOWN;
    return Read32(f, kRedMask) == 0xFF0000 ? DXGI_FORMAT_B8G8R8A8_UNORM : Read32(f, kRedMask) == 0xFF ? DXGI_FORMAT_R8G8B8A8_UNORM
                                                                                                    : DXGI_FORMAT_UNKNOWN;
}

bool ReadDds(const Where& where, Image& img) {
    std::ifstream in(where.path, std::ios::binary | std::ios::ate);
    std::streamoff size = !in ? 0 : where.size ? std::streamoff(where.size) : std::streamoff(in.tellg());
    if (size < std::streamoff(kHeaderBytes) || size > (std::streamoff(1) << 28)) return false;
    std::vector<uint8_t> f(static_cast<size_t>(size));
    in.seekg(std::streamoff(where.at));
    if (!in.read(reinterpret_cast<char*>(f.data()), size) || Read32(f, 0) != FourCC("DDS ")) return false;
    size_t at = 0;
    img.format = FileFormat(f, at), img.width = Read32(f, kWidth), img.height = Read32(f, kHeight);
    if (!Pitch(img.format, 1) || !img.width || !img.height || img.width > kMaxSide || img.height > kMaxSide) return false;
    const bool blocks = Blocks(img.format);
    if (blocks && ((img.width | img.height) & 3)) return false;
    uint32_t levels = Read32(f, kHeaderFlags) & kFlagMips ? std::max(Read32(f, kMipCount), 1u) : 1;
    for (uint32_t l = 0; l < levels && (std::max(img.width, img.height) >> l); l++) {
        uint32_t w = std::max(img.width >> l, 1u), h = std::max(img.height >> l, 1u), pitch = Pitch(img.format, w);
        size_t bytes = size_t(pitch) * (blocks ? (h + 3) / 4 : h);
        if (bytes > f.size() - at) break;  // a short file: the levels it holds
        img.levels.push_back({std::vector<uint8_t>(f.begin() + long(at), f.begin() + long(at + bytes)), pitch});
        at += bytes;
    }
    if (!blocks && !(Read32(f, kPixelFlags) & (kPixelAlpha | kPixelFourCC)))
        for (Level& l : img.levels)
            for (size_t i = 3; i < l.px.size(); i += 4) l.px[i] = 255;
    return !img.levels.empty();
}

void Work() {
    Pack& p = P();
    for (;;) {
        uint64_t key;
        {
            std::unique_lock l(p.lock);
            p.wake.wait(l, [&] { return !p.asked.empty(); });
            key = p.asked.front(), p.asked.pop_front();
        }
        const Where& where = p.files.at(key);
        Image img;
        bool ok = ReadDds(where, img);
        if (!ok) LOGE("texture pack: %016llx in %s did not load", (unsigned long long)key, where.path.c_str());
        std::lock_guard l(p.lock);
        if (ok) p.loaded[key] = std::move(img);
        else p.loaded.erase(key), p.bad.insert(key);
    }
}

// the 16 hex digit part of a name such as 256x256_0123456789abcdef_DXT1, 0 without one
uint64_t KeyInName(const std::string& stem) {
    for (size_t start = 0; start < stem.size();) {
        size_t end = std::min(stem.find('_', start), stem.size());
        std::string part = stem.substr(start, end - start);
        if (part.size() == kKeyDigits && part.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos)
            return std::strtoull(part.c_str(), nullptr, 16);
        start = end + 1;
    }
    return 0;
}

void WriteDds(const fs::path& path, const Image& img) {
    std::vector<uint8_t> h(kHeaderBytes);
    auto put = [&](size_t at, uint32_t v) { std::memcpy(&h[at], &v, 4); };
    const bool blocks = Blocks(img.format);
    put(0, FourCC("DDS ")), put(4, 124), put(kHeaderFlags, 0x1007 | kFlagMips | (blocks ? 0x80000 : 8));
    put(kHeight, img.height), put(kWidth, img.width), put(kLinearSize, blocks ? uint32_t(img.levels[0].px.size()) : img.levels[0].pitch);
    put(kMipCount, uint32_t(img.levels.size())), put(kPixelSize, 32), put(kCaps, 0x1000 | (img.levels.size() > 1 ? 0x400008 : 0));
    if (blocks) {
        put(kPixelFlags, kPixelFourCC);
        put(kFourCC, img.format == DXGI_FORMAT_BC1_UNORM ? FourCC("DXT1") : img.format == DXGI_FORMAT_BC2_UNORM ? FourCC("DXT3") : FourCC("DXT5"));
    } else {
        put(kPixelFlags, kPixelRgb | kPixelAlpha), put(kBitCount, 32);
        put(kRedMask, 0xFF0000), put(kRedMask + 4, 0xFF00), put(kRedMask + 8, 0xFF), put(kRedMask + 12, 0xFF000000);
    }
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(h.data()), std::streamsize(h.size()));
    for (const Level& l : img.levels) out.write(reinterpret_cast<const char*>(l.px.data()), std::streamsize(l.px.size()));
    if (!out) LOGE("texture dump: %s not written", path.string().c_str());
}

DXGI_FORMAT UploadFormat(Host h) {
    switch (h) {
        case Host::BGRA8: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case Host::BC1: return DXGI_FORMAT_BC1_UNORM;
        case Host::BC2: return DXGI_FORMAT_BC2_UNORM;
        case Host::BC3: return DXGI_FORMAT_BC3_UNORM;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

}  // namespace

// false when there is no such file, or it was not copied whole
bool ReadOneFile(const fs::path& path, std::unordered_map<uint64_t, Where>& files) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const uint64_t size = uint64_t(std::streamoff(in.tellg()));
    char mark[8];
    uint64_t count = 0;
    in.seekg(0);
    in.read(mark, 8), in.read(reinterpret_cast<char*>(&count), 8);
    bool ok = in && !std::memcmp(mark, kOneFile, 8) && count <= (size - 16) / 24;
    std::vector<uint64_t> table(ok ? size_t(count) * 3 : 0);
    if (ok) ok = bool(in.read(reinterpret_cast<char*>(table.data()), std::streamsize(table.size() * 8)));
    for (size_t i = 0; ok && i < table.size(); i += 3) ok = table[i + 2] && table[i + 1] <= size && table[i + 2] <= size - table[i + 1];
    if (!ok) {
        LOGE("texture pack: %s is damaged or was not copied whole", path.string().c_str());
        return false;
    }
    for (size_t i = 0; i < table.size(); i += 3) files[table[i]] = {path.string(), table[i + 1], table[i + 2]};
    LOGR("texture pack: %zu images in %s", files.size(), path.string().c_str());
    return true;
}

// textures.pack, in the title's own folder or beside the game, before the loose files in textures/replacement. A file or
// folder named notextures beside the game turns both off. A folder textures/dumps, when there is one, gets each texture once
bool Update() {
    Pack& p = P();
    if (p.listed) return false;
    p.listed = true;
    fs::path root = app::ExeDir() / "textures";
    std::error_code ec;
    const bool off = fs::exists(app::ExeDir() / "notextures", ec);
    if (off) LOGR("texture pack: turned off by notextures");
#ifdef XBE_PS5_TITLE
    const bool one = !off && (ReadOneFile("/app0/textures.pack", p.files) || ReadOneFile(app::ExeDir() / "textures.pack", p.files));
#else
    const bool one = !off && ReadOneFile(app::ExeDir() / "textures.pack", p.files);
#endif
    p.dumps = root / "dumps", p.dumping = fs::is_directory(p.dumps, ec);
    if (!off && !one) {
        for (fs::recursive_directory_iterator it(root / "replacement", ec), end; !ec && it != end; it.increment(ec)) {
            const fs::path& f = it->path();
            std::string ext = f.extension().string();
            for (char& c : ext) c = char(std::tolower(uint8_t(c)));
            if (ext != ".dds") continue;
            // a button made by ps5/hd goes before any other picture of the same texture, such as one left from an older pack
            if (uint64_t key = KeyInName(f.stem().string()))
                if (auto [at, added] = p.files.emplace(key, Where{f.string()}); !added && f.parent_path().filename() == "buttons") at->second = {f.string()};
        }
    }
    if (!p.files.empty() && !one) LOGR("texture pack: %zu images", p.files.size());
    if (p.dumping) LOGR("texture dump: into %s", p.dumps.string().c_str());
    return true;
}

uint32_t Generation() { return 1; }
bool Replacing() { return !P().files.empty(); }
void SetControllerGlyphOverride(bool) {}
uint64_t ControllerGlyphOverrideKey(uint64_t) { return 0; }

uint64_t Key(const TextureDesc& d, const FormatInfo& fi, const uint8_t* guest, const uint32_t* palette) {
    if (!Replacing() && !P().dumping) return 0;
    if (d.cube || d.depth > 1 || d.linear || UploadFormat(fi.host) == DXGI_FORMAT_UNKNOWN) return 0;
    uint32_t shape[] = {d.format, d.width, d.height};
    uint64_t key = Hash(guest, LevelSize(d, 0), Hash(shape, sizeof(shape)));
    if (palette) key = Hash(palette, 256 * 4, key);
    return key ? key : 1;
}

void Dump(uint64_t key, const TextureDesc& d, const uint8_t* guest, const uint32_t* palette) {
    Pack& p = P();
    if (!key || !p.dumping || p.files.count(key) || !p.dumped.insert(key).second) return;
    Image img{UploadFormat(Format(d.format).host), d.width, d.height, {}};
    img.levels.resize(d.levels);
    for (uint32_t l = 0; l < d.levels; l++) DecodeLevel(d, l, 0, guest, palette, img.levels[l].px, img.levels[l].pitch);
    char name[96];
    snprintf(name, sizeof(name), "%ux%u_%016llx_%s.dds", d.width, d.height, (unsigned long long)key, Format(d.format).name);
    std::error_code ec;
    if (!fs::exists(p.dumps / name, ec)) WriteDds(p.dumps / name, img);
}

// an image taken is given away: a texture made again later loads it again
Lookup Take(uint64_t key, Image& out) {
    Pack& p = P();
    if (!p.files.count(key)) return Lookup::None;
    std::call_once(p.worker, [] { std::thread(Work).detach(); });
    std::lock_guard l(p.lock);
    if (p.bad.count(key)) return Lookup::None;
    auto it = p.loaded.find(key);
    if (it == p.loaded.end()) {
        // images no texture came back for
        if (p.loaded.size() > 256) std::erase_if(p.loaded, [](const auto& e) { return e.second.has_value(); });
        p.loaded.emplace(key, std::nullopt);
        p.asked.push_back(key);
        p.wake.notify_one();
        return Lookup::Loading;
    }
    if (!it->second) return Lookup::Loading;
    out = std::move(*it->second);
    p.loaded.erase(it);
    return Lookup::Ready;
}

}  // namespace gpu::texturedumper
