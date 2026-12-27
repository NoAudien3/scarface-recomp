// The harness's CPU renderer shown on the TV. It draws the title correctly enough to see and debug, far below full
// speed; a GPU renderer replaces this file behind the same gpu::Backend interface.
#include <chrono>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "reference_renderer.h"
#include "video.h"

namespace gpu {

namespace {

class CpuBackend final : public Backend {
public:
    bool Init(uint32_t w, uint32_t h) override {
        LOGI("renderer: cpu %ux%u", w, h);
        reference::BeginFrame();
        return video::Open();
    }
    void Clear(const State& s, uint32_t n, const uint8_t* rects, uint32_t flags, uint32_t color, float z, uint32_t stencil) override {
        reference::Clear(s, n, rects, flags, color, z, stencil);
    }
    void Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) override {
        reference::Draw(s, prim, start, count, indices);
    }
    void Copy(const Surface& src, const Surface& dst, uint32_t n, uint32_t rects, uint32_t points, float, float) override {
        reference::Copy(src, dst, n, rects, points);
    }
    void Present(const Surface& front) override {
        uint32_t w = 0, h = 0;
        if (reference::ReadRgba(front, px_, w, h)) video::Show(px_.data(), w, h, app::Widescreen());
        reference::BeginFrame();
        if (++frames_ % 60 == 0) {
            auto now = std::chrono::steady_clock::now();
            LOGR("renderer: frame %llu, %.2f fps", frames_, 60 / std::chrono::duration<double>(now - since_).count());
            since_ = now;
        }
    }
    // everything is drawn into guest memory at once, so there is nothing to wait for
    void Sync(uint32_t, uint32_t) override {}
    void SyncLate(uint32_t) override {}
    void Flush() override {}
    void SetGamma(const uint8_t*) override {}

private:
    std::vector<uint32_t> px_;
    unsigned long long frames_ = 0;
    std::chrono::steady_clock::time_point since_ = std::chrono::steady_clock::now();
};

}  // namespace

std::unique_ptr<Backend> CreateBackend() { return std::make_unique<CpuBackend>(); }

}  // namespace gpu
