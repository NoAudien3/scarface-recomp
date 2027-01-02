// The Vulkan renderer: sdk/runtime/gpu/d3d12.cpp's way of drawing the title's calls, on Vulkan 1.3. Shaders are the
// runtime's own HLSL, compiled to SPIR-V as they are met (spirv.cpp) and kept in shadercache beside the logs.
#include "vulkan.h"

#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_map>

#include "app/app.h"
#include "draw_state.h"
#include "gpu/backend.h"
#include "gpu/texturedumper.h"
#include "pass_shaders.h"
#include "spirv.h"
#include "vk_api.h"
#ifdef XBE_PS5_TITLE
#include "crash.h"
#endif

#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#define VMA_VULKAN_VERSION 1003000
#include "vk_mem_alloc.h"

#ifdef __PROSPERO__
extern "C" PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance, const char*);  // the linked in driver's
#else
#include <dlfcn.h>
#endif

namespace gpu {

namespace {

constexpr int kFrames = 3;
constexpr uint64_t kStaleFrames = 8;  // frames a target may go unused and still be read back
constexpr uint64_t kUploadSize = 64ull << 20;
constexpr uint64_t kUploadReserve = 8ull << 20;  // room one draw may need
constexpr uint32_t kQueries = 8192;              // occlusion queries in flight, several frames of counted draws
constexpr uint32_t kNoQuery = UINT32_MAX;
constexpr VkFormat kBgra = VK_FORMAT_B8G8R8A8_UNORM;
// reversed: 1 at the near clip, 0 at the far one
constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;

std::atomic<uint32_t> g_validation_errors{0};

VKAPI_ATTR VkBool32 VKAPI_CALL OnMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
                                         const VkDebugUtilsMessengerCallbackDataEXT* d, void*) {
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) g_validation_errors++;
    LOG_FIRST(40, "vulkan: %s", d->pMessage);
    return VK_FALSE;
}

bool Check(VkResult r, const char* what) {
    if (r >= 0) return true;
    LOG_FIRST(40, "vulkan: %s failed (%d)", what, int(r));
    return false;
}

struct Image {
    VkImage img = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;    // sampled: of a depth image its depth alone
    VkImageView attach = VK_NULL_HANDLE;  // drawn to; the sampled one where they are the same
    VmaAllocation mem = VK_NULL_HANDLE;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, h = 0, depth = 1, levels = 1, layers = 1;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool solid = false;  // sampled with an alpha of 1, whatever it holds
    explicit operator bool() const { return img != VK_NULL_HANDLE; }
};

struct Buffer {
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation mem = VK_NULL_HANDLE;
    uint8_t* map = nullptr;
};

// a console surface the renderer draws into
struct Target {
    Image img;
    bool depth = false;
    uint32_t gw = 0, gh = 0;
    uint32_t data = 0, bytes = 0;
    uint64_t epoch = 0, sig = 0;  // last lock seen, guest memory as last matched
    bool drawn = false;           // the GPU wrote it since the last readback
    std::vector<uint8_t> read;    // what Sync left in guest memory
    Image fb;                     // copy read by draws that sample the target they render to
};

struct Tex {
    Image img;
    TextureDesc d;
    uint64_t sig = 0, frame = 0;
    uint64_t palette = 0;  // hash of the colours a P8 texture was decoded with
    uint64_t pack_size = 0;
    uint64_t pack_key = 0;  // its texture pack image is still to come
    Image pack;             // drawn in its place
    bool solid = false;     // the console's has no alpha, so its pack image must not either: walls would vanish
};

struct Shader {
    VkShaderModule module = VK_NULL_HANDLE;
    uint64_t hash = 0;
};

// what a pipeline is made for; depth, stencil, culling and the like are dynamic
struct PsoKey {
    uint64_t vs, ps;
    uint32_t regs;
    uint32_t topo;
    uint32_t sprite;
    uint32_t has_rt, has_ds;
    uint32_t rtfmt;
    uint32_t elements[16];  // per register: DXGI format, buffer << 8, offset << 16
    uint32_t blend, src, dst, op, wmask;
    uint32_t fill;
};

// the dynamic state of a draw
struct DrawDynamics {
    VkViewport viewport;
    VkRect2D scissor;
    float blend[4];
    uint32_t stencil_ref, stencil_mask, stencil_write;
    VkStencilOp sfail, szfail, spass;
    VkCompareOp sfunc, zfunc;
    uint32_t sten, zen, zwrite;
    uint32_t cull;
    VkFrontFace front;
    float slope;
    VkPrimitiveTopology topology;
};

struct Bindings {
    VkDescriptorBufferInfo buffers[2];
    VkDescriptorImageInfo images[4];
    VkDescriptorImageInfo samplers[4];
};

struct BlitOptions {
    bool gamma = false;   // through the gamma lookup
    bool alpha = false;   // the source's alpha, else 1
    uint32_t taps = 1;    // n x n box filter per pixel
    float mul = 1;        // colour scale
    bool over = false;    // premultiplied over the target, which keeps its alpha
    bool fxaa = false;
};

VkFormat HostFormat(Host h) {
    switch (h) {
        case Host::BC1: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case Host::BC2: return VK_FORMAT_BC2_UNORM_BLOCK;
        case Host::BC3: return VK_FORMAT_BC3_UNORM_BLOCK;
        case Host::R32F: return VK_FORMAT_D32_SFLOAT;  // the same floats, in a format comparisons may sample
        default: return kBgra;
    }
}

VkFormat VertexFormat(uint8_t f) {
    switch (f) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case DXGI_FORMAT_R32G32B32_FLOAT: return VK_FORMAT_R32G32B32_SFLOAT;
        case DXGI_FORMAT_R32G32_FLOAT: return VK_FORMAT_R32G32_SFLOAT;
        case DXGI_FORMAT_R32_FLOAT: return VK_FORMAT_R32_SFLOAT;
        case DXGI_FORMAT_R32_UINT: return VK_FORMAT_R32_UINT;
        case DXGI_FORMAT_R16G16B16A16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
        case DXGI_FORMAT_R16G16B16A16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
        case DXGI_FORMAT_R16G16_SNORM: return VK_FORMAT_R16G16_SNORM;
        case DXGI_FORMAT_R16G16_SINT: return VK_FORMAT_R16G16_SINT;
        case DXGI_FORMAT_R16_SNORM: return VK_FORMAT_R16_SNORM;
        case DXGI_FORMAT_R16_SINT: return VK_FORMAT_R16_SINT;
        case DXGI_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R8G8_UNORM: return VK_FORMAT_R8G8_UNORM;
        case DXGI_FORMAT_R8_UNORM: return VK_FORMAT_R8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM: return kBgra;
        default: LOGE("vulkan: vertex format %u", f); return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

// D3DBLEND, the console uses GL values; Vulkan's colour factors read alpha where they blend alpha
VkBlendFactor Blend(uint32_t v) {
    switch (v) {
        case 0: return VK_BLEND_FACTOR_ZERO;
        case 1: return VK_BLEND_FACTOR_ONE;
        case 0x300: return VK_BLEND_FACTOR_SRC_COLOR;
        case 0x301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 0x302: return VK_BLEND_FACTOR_SRC_ALPHA;
        case 0x303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 0x304: return VK_BLEND_FACTOR_DST_ALPHA;
        case 0x305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 0x306: return VK_BLEND_FACTOR_DST_COLOR;
        case 0x307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 0x308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case 0x8001: case 0x8003: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case 0x8002: case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        default: return VK_BLEND_FACTOR_ONE;
    }
}

VkBlendOp BlendOp(uint32_t v) {
    switch (v) {
        case 0x800A: return VK_BLEND_OP_SUBTRACT;
        case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case 0x8007: return VK_BLEND_OP_MIN;
        case 0x8008: return VK_BLEND_OP_MAX;
        default: return VK_BLEND_OP_ADD;
    }
}

VkStencilOp StencilOp(uint32_t v) {
    switch (v) {
        case 0: return VK_STENCIL_OP_ZERO;
        case 0x1E01: return VK_STENCIL_OP_REPLACE;
        case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
        case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
        case 0x150A: return VK_STENCIL_OP_INVERT;
        case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
        case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
        default: return VK_STENCIL_OP_KEEP;
    }
}

// a D3DCMP test on reversed depth: less and greater trade places
VkCompareOp ReversedCmp(uint32_t v) {
    static const uint8_t mirror[8] = {0, 4, 2, 6, 1, 5, 3, 7};
    return VkCompareOp(mirror[Cmp(v)]);
}

// D3DTADDRESS: 1 wrap, 2 mirror, 3 clamp, 4 border, 5 clamp to edge
VkSamplerAddressMode Address(uint32_t v) {
    switch (v) {
        case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 3: case 5: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

VkPrimitiveTopology PrimitiveTopology(const Assembled& a) {
    if (a.topology == Topology::Points) return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    if (a.topology == Topology::Lines) return a.strip ? VK_PRIMITIVE_TOPOLOGY_LINE_STRIP : VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    return a.strip ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

// who touches an image in a layout, for the barriers in and out of it
struct Use {
    VkPipelineStageFlags2 stage;
    VkAccessFlags2 access;
};
Use UseOf(VkImageLayout l) {
    switch (l) {
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            return {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
            return {VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            return {VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return {VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT};
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return {VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT};
        // the acquired picture comes in and leaves through the submit's semaphores, which wait at the colour output
        case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR: return {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0};
        default: return {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0};
    }
}

// MemSig samples a big surface and misses small writes (XFONT text): after a Sync every byte is compared
bool Changed(const Target& t) {
    if (t.drawn || t.read.empty()) return false;
    uint32_t row = t.gw * 4, pitch = GuestPitch(t.gw);
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
    for (uint32_t y = 0; y < t.gh; y++)
        if (std::memcmp(p + size_t(y) * pitch, &t.read[size_t(y) * row], row)) return true;
    return false;
}

// a lock alone proves nothing, reads lock too: only changed bytes mean the CPU wrote it
bool LatchCpuWrite(Target& t) {
    uint64_t e = DirtyEpoch(t.data);
    if (e <= t.epoch) return false;
    t.epoch = e;
    uint64_t sig = MemSig(t.data, t.bytes);
    if (sig == t.sig && !Changed(t)) return false;
    t.sig = sig;
    return true;
}

// the pixels the CPU changed since the last Sync, opaque, the rest 0; t.read takes them
std::vector<uint8_t> LatchCpuChanges(Target& t) {
    std::vector<uint8_t> px(t.read.size(), 0);
    const uint8_t* guest = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
    for (uint32_t y = 0; y < t.gh; y++) {
        for (uint32_t x = 0; x < t.gw; x++) {
            const uint8_t* c = guest + size_t(y) * GuestPitch(t.gw) + x * 4;
            size_t i = (size_t(y) * t.gw + x) * 4;
            if (!std::memcmp(c, &t.read[i], 4)) continue;
            std::memcpy(&t.read[i], c, 4);
            std::memcpy(&px[i], c, 3);
            px[i + 3] = 255;
        }
    }
    return px;
}

bool SameTexture(const Tex& tx, const TextureDesc& d) {
    return tx.img && tx.d.format == d.format && tx.d.width == d.width && tx.d.height == d.height && tx.d.depth == d.depth &&
           tx.d.levels == d.levels && tx.d.cube == d.cube && tx.d.pitch == d.pitch;
}

// a guest rect scaled to the target and clamped to it
VkRect2D ScaledRect(const Target& t, int x0, int y0, int x1, int y1) {
    float sc = float(t.img.w) / t.gw;
    int w = int(t.img.w), h = int(t.img.h);
    int l = std::clamp(int(x0 * sc), 0, w), u = std::clamp(int(y0 * sc), 0, h);
    int r = std::clamp(int(x1 * sc), 0, w), b = std::clamp(int(y1 * sc), 0, h);
    return {{l, u}, {uint32_t(std::max(r - l, 0)), uint32_t(std::max(b - u, 0))}};
}

class VulkanBackend final : public Backend {
public:
    bool Init(uint32_t width, uint32_t height) override;
    void Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
               uint32_t stencil) override;
    void Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) override;
    void Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects, uint32_t dst_points, float src_kx,
              float src_ky) override;
    void Present(const Surface& front) override;
    void Sync(uint32_t data, uint32_t size) override;
    void SyncLate(uint32_t data) override {
        if (!DeliverLate(data)) Sync(data, 0);
        RecordLate(data);
    }
    bool DeliverLate(uint32_t data) override;
    void RecordLate(uint32_t data) override;
    void Flush() override { Submit(true); }
    void SetGamma(const uint8_t* ramp) override {
        std::memcpy(ramp_, ramp, sizeof(ramp_));
        ramp_dirty_ = true;
    }
    void ClearReport() override { counted_.clear(); }
    // done once the commands being recorded, the next fence value, have run
    void GetReport(uint32_t report) override { reports_.push_back({report, counted_, fence_value_ + 1}); }
    void WaitGpuFrame(uint64_t n) override { WaitGpu(present_fence_[n % (kFrames + 1)].load()); }

    bool ReadScreen(std::vector<uint8_t>& px, uint32_t& w, uint32_t& h);

private:
    struct Alloc {
        VkBuffer buf;
        uint64_t off;
        uint8_t* cpu;
    };
    struct Frame {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer early = VK_NULL_HANDLE, cb = VK_NULL_HANDLE;
        Buffer upload;
        uint64_t used = 0, fence = 0;
        VkSemaphore acquired = VK_NULL_HANDLE;
        std::vector<Image> images;  // released once the GPU is past the frame
        std::vector<Buffer> buffers;
        std::vector<VkSampler> samplers;
    };

    // setup
    bool CreateDevice();
    bool OpenDisplay();
    bool CreateSwapchain();
    bool CreateLayouts();
    bool CreateFrames();
    void LoadCaches();
    void SavePipelineCache();
    // resources
    bool CreateImage(Image& i, VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage, uint32_t levels = 1,
                     uint32_t depth = 1, bool cube = false, bool solid = false);
    VkImageView CreateView(const Image& i, VkImageViewType type, VkImageAspectFlags aspect);
    void Destroy(Image& i);
    void Release(Image& i) {
        if (i) CurrentFrame().images.push_back(i);
        i = {};
    }
    bool CreateBuffer(Buffer& b, uint64_t size, VkBufferUsageFlags usage, bool readback);
    Alloc Upload(uint64_t size, uint64_t align);
    // commands
    Frame& CurrentFrame() { return frames_[frame_ % kFrames]; }
    void Begin();
    void Submit(bool wait, bool screen = false);
    void ResetFrame(Frame& f);
    void WaitGpu(uint64_t value);
    uint64_t DoneFence() const {
        uint64_t v = 0;
        vkGetSemaphoreCounterValue(dev_, fence_, &v);
        return v;
    }
    void Barrier(VkCommandBuffer cb, Image& i, VkImageLayout want);
    void To(Image& i, VkImageLayout want) {
        if (i.layout == want) return;
        EndPass();
        Barrier(cb_, i, want);
    }
    void BeginPass(Image* color, Image* depth);
    void EndPass() {
        if (in_pass_) vkCmdEndRendering(cb_);
        in_pass_ = false;
    }
    void CopyToBuffer(Image& src, VkBuffer buf);
    void CopyToImage(VkCommandBuffer cb, Image& i, uint32_t level, uint32_t layer, const std::vector<uint8_t>& px, uint32_t pitch,
                     bool blocks);
    // shaders and pipelines
    Shader Compile(const std::string& hlsl, const char* entry, spirv::Stage stage);
    VkPipeline MakePipeline(const Shader& vs, const Shader* gs, const Shader& ps, const PsoKey& k, bool pass);
    VkPipeline EnsurePipeline(const PsoKey& k, const Shader& vs, const Shader& ps);
    VkPipeline EnsurePass(const char* hlsl, VkFormat fmt, uint32_t mask, bool over);
    // full screen passes: the caller begins the pass on the target
    void SetViewport(float x, float y, float w, float h, const VkRect2D& scissor);
    void DrawFullScreen(VkPipeline p, const void* constants, size_t size, Image* a, Image* b);
    void Blit(Image& src, Image& dst, const float uvrect[4], const BlitOptions& o, const VkViewport* vp = nullptr,
              const VkRect2D* scissor = nullptr);
    // targets
    uint64_t SizedTargetKey(uint32_t data, bool depth, uint32_t gw, uint32_t gh) const;
    Target* FindTarget(const Surface& s, bool depth);
    Target* EnsureTarget(const Surface& s, bool depth);
    bool BindTargets(const State& s);
    void UploadTarget(Target& t, const Surface& s);
    bool DepthCopy(const State& s);
    bool TargetStale(uint32_t data) const {
        auto it = target_used_.find(data);
        return frame_ - (it == target_used_.end() ? 0 : it->second) > kStaleFrames;
    }
    // the target as a guest sized BGRA picture in the transfer source layout
    Image* CopySource(Target& t, Image& down);
    // textures
    Image* BindTexture(const State& s, int stage, StageTextures& stages);
    Image* BindTargetTexture(const State& s, int stage, const TextureDesc& d, Target& t, StageTextures& stages);
    Image* BindGuestTexture(const State& s, int stage, const TextureDesc& d, const FormatInfo& fi, StageTextures& stages);
    VkSampler StageSampler(const State& s, int i, const StageTextures& stages, bool clamp, bool fixed);
    VkSampler EnsureSampler(const VkSamplerCreateInfo& info, const float border[4]);
    void ReleaseOldTextures();
    void LatchPackImage(Tex& tx);
    void ReleasePack(Tex& tx);
    // draws
    void UploadConstants(const State& s, const DrawShaders& sh, const Assembled& a, const StageTextures& stages, GuestExtent size);
    void SetDynamics(const State& s, const Assembled& a, bool expanded, uint32_t gw);
    void SetBindings(const Bindings& b);
    void DrawGeometry(const Assembled& a);
    uint32_t BeginCountedDraw(const State& s);
    void DeliverReports();
    // frames
    void UploadGammaRamp();
    void ApplySettings();

    VkInstance inst_ = VK_NULL_HANDLE;
    VkPhysicalDevice phys_ = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props_{};
    VkDevice dev_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    uint32_t family_ = 0;
    VmaAllocator vma_ = VK_NULL_HANDLE;
    bool border_colours_ = false, precise_queries_ = false;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkSwapchainKHR swap_ = VK_NULL_HANDLE;
    std::vector<Image> screens_;            // the swapchain's, or one of our own off screen
    std::vector<VkSemaphore> drawn_;        // per swapchain picture: ready to show
    uint32_t screen_ = 0;
    uint32_t out_w_ = 1280, out_h_ = 720;
    VkSemaphore fence_ = VK_NULL_HANDLE;  // timeline
    uint64_t fence_value_ = 0;
    Frame frames_[kFrames];
    uint64_t frame_ = 0;
    VkCommandBuffer cb_ = VK_NULL_HANDLE, early_ = VK_NULL_HANDLE;  // early: texture uploads, run before cb
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipelineCache cache_ = VK_NULL_HANDLE;
    size_t cache_saved_ = 0;    // pipelines made when it was last written
    size_t pipelines_made_ = 0;
    std::filesystem::path cache_dir_;
    std::unordered_map<uint64_t, Shader> modules_;       // by source
    std::unordered_map<uint64_t, uint64_t> shader_src_;  // vertex and pixel program keys to source hash
    std::unordered_map<uint64_t, VkPipeline> psos_, passes_;
    std::unordered_map<uint64_t, VkSampler> samplers_;
    VkSampler linear_ = VK_NULL_HANDLE, point_ = VK_NULL_HANDLE;
    Image none_[4];  // black, by TexKind: a stage without a texture
    // the pass being recorded, and what is set in it
    bool in_pass_ = false;
    Image *pass_color_ = nullptr, *pass_depth_ = nullptr;
    VkPipeline bound_pso_ = VK_NULL_HANDLE;
    bool dynamics_set_ = false, bindings_set_ = false;
    DrawDynamics dynamics_{};
    Bindings bindings_{};
    // the constants last uploaded in this command buffer, reused while a draw's are the same
    decltype(State::vsc) last_vsc_{};
    DrawConstants last_dc_{};
    VkDescriptorBufferInfo vsc_{}, dc_{};
    std::unordered_map<uint64_t, Target> targets_;
    std::unordered_map<uint32_t, uint64_t> target_used_;  // target address to the frame it was last used
    uint64_t pack_bytes_ = 0, pack_frame_ = 0;            // texture pack images on the GPU, uploaded this frame
    std::unordered_map<uint64_t, Tex> textures_;          // by data address, a P8 texture's with its palette's above
    Target *rt_ = nullptr, *ds_ = nullptr;                // the draw's
    Image lut_;
    uint8_t ramp_[768] = {};
    bool ramp_dirty_ = false, gamma_ = false;
    uint32_t guest_w_ = 640, guest_h_ = 480;
    float scale_ = 1;
    Assembled asm_;  // kept between draws for its buffers
    // surfaces locked without a wait: copies in flight, the newest finished one goes to guest memory
    struct Late {
        Buffer rb[kFrames];
        Image down;
        uint64_t fence[kFrames] = {}, frame[kFrames] = {};
        uint64_t delivered = 0;
        uint32_t gw = 0, gh = 0, next = 0;
    };
    std::unordered_map<uint32_t, Late> late_;
    std::mutex late_lock_;  // DeliverLate runs on the title's thread
    std::atomic<uint64_t> presents_seen_{0};
    std::atomic<uint64_t> present_fence_[kFrames + 1] = {};
    // visibility tests: an occlusion query per counted draw, summed into report memory once the GPU is done
    struct Query {
        uint32_t index;
        float samples_per_pixel;  // host samples one console pixel covers
    };
    struct Report {
        uint32_t va;
        std::vector<Query> queries;
        uint64_t fence;
    };
    VkQueryPool queries_ = VK_NULL_HANDLE;
    std::vector<uint64_t> query_fence_;  // the fence value that finishes each slot's last use
    uint32_t query_next_ = 0;
    std::vector<Query> counted_;  // since the last ClearReport
    std::deque<Report> reports_;
    uint64_t presents_ = 0;
    uint64_t draws_ = 0, draws_seen_ = 0;
    std::chrono::steady_clock::time_point fps_t_ = std::chrono::steady_clock::now();
};

VulkanBackend* g_backend = nullptr;

// setup

PFN_vkGetInstanceProcAddr DriverEntry() {
#ifdef __PROSPERO__
    return vk_icdGetInstanceProcAddr;
#else
    void* lib = dlopen("libvulkan.so.1", RTLD_NOW);
    return lib ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr")) : nullptr;
#endif
}

template <class List>
bool Has(const List& have, const char* name) {
    for (const VkExtensionProperties& e : have)
        if (!std::strcmp(e.extensionName, name)) return true;
    return false;
}

bool VulkanBackend::CreateDevice() {
    PFN_vkGetInstanceProcAddr get = DriverEntry();
    if (!get) {
        LOGE("vulkan: no driver");
        return false;
    }
#define VK_LOAD(name) vk##name = reinterpret_cast<PFN_vk##name>(get(inst_, "vk" #name));
#define VK_NEED(name) VK_LOAD(name) if (!vk##name) { LOGE("vulkan: no vk" #name); return false; }
    VK_GLOBAL_FUNCTIONS(VK_NEED)
    uint32_t n = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> have(n);
    vkEnumerateInstanceExtensionProperties(nullptr, &n, have.data());
    const bool debug = std::getenv("XBE_VK_DEBUG");
    std::vector<const char*> ext;
    for (const char* e : {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME})
        if (Has(have, e)) ext.push_back(e);
    if (debug) ext.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ii.pApplicationInfo = &app;
    const char* layer = "VK_LAYER_KHRONOS_validation";
    ii.enabledLayerCount = debug, ii.ppEnabledLayerNames = &layer;
    ii.enabledExtensionCount = uint32_t(ext.size()), ii.ppEnabledExtensionNames = ext.data();
    // XBE_VK_DEBUG=2 checks the barriers too
    VkValidationFeatureEnableEXT sync = VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT;
    VkValidationFeaturesEXT vf{VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT};
    vf.enabledValidationFeatureCount = 1, vf.pEnabledValidationFeatures = &sync;
    if (debug && std::atoi(std::getenv("XBE_VK_DEBUG")) > 1) ii.pNext = &vf;
    if (!Check(vkCreateInstance(&ii, nullptr, &inst_), "instance")) return false;
    VK_INSTANCE_FUNCTIONS(VK_NEED)
    VK_OPTIONAL_INSTANCE_FUNCTIONS(VK_LOAD)
#undef VK_LOAD
#undef VK_NEED
    if (debug) {
        VkDebugUtilsMessengerCreateInfoEXT mi{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        mi.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
        mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
        mi.pfnUserCallback = OnMessage;
        VkDebugUtilsMessengerEXT m;
        vkCreateDebugUtilsMessengerEXT(inst_, &mi, nullptr, &m);
    }

    vkEnumeratePhysicalDevices(inst_, &n, nullptr);
    std::vector<VkPhysicalDevice> devices(n);
    vkEnumeratePhysicalDevices(inst_, &n, devices.data());
    // a real GPU before a software one
    int best = -1;
    for (VkPhysicalDevice d : devices) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(d, &p);
        if (p.apiVersion < VK_API_VERSION_1_3) continue;
        int rank = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? 0 : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : 1;
        if (rank > best) best = rank, phys_ = d, props_ = p;
    }
    if (!phys_) {
        LOGE("vulkan: no Vulkan 1.3 device among %u", n);
        return false;
    }
    LOGR("Vulkan device: %s", props_.deviceName);
    vkGetPhysicalDeviceQueueFamilyProperties(phys_, &n, nullptr);
    std::vector<VkQueueFamilyProperties> families(n);
    vkGetPhysicalDeviceQueueFamilyProperties(phys_, &n, families.data());
    while (family_ < n && !(families[family_].queueFlags & VK_QUEUE_GRAPHICS_BIT)) family_++;
    if (family_ == n) return false;

    vkEnumerateDeviceExtensionProperties(phys_, nullptr, &n, nullptr);
    have.resize(n);
    vkEnumerateDeviceExtensionProperties(phys_, nullptr, &n, have.data());
    ext = {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
    if (!Has(have, ext[0])) {
        LOGE("vulkan: no push descriptors");
        return false;
    }
    if (Has(have, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) ext.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    VkPhysicalDeviceCustomBorderColorFeaturesEXT border{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f.pNext = &f12, f12.pNext = &f13;
    if (Has(have, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME)) f13.pNext = &border;
    vkGetPhysicalDeviceFeatures2(phys_, &f);
    border_colours_ = border.customBorderColors && border.customBorderColorWithoutFormat;
    const VkPhysicalDeviceFeatures& c = f.features;
    const std::pair<VkBool32, const char*> need[] = {
        {f13.dynamicRendering, "dynamicRendering"}, {f13.synchronization2, "synchronization2"},
        {f12.timelineSemaphore, "timelineSemaphore"}, {f12.hostQueryReset, "hostQueryReset"},
        {c.geometryShader, "geometryShader"}, {c.fillModeNonSolid, "fillModeNonSolid"},
        {c.textureCompressionBC, "textureCompressionBC"}, {c.samplerAnisotropy, "samplerAnisotropy"}};
    for (auto& [on, name] : need) {
        if (on) continue;
        LOGE("vulkan: no %s", name);
        return false;
    }
    // ask for only what is used
    VkPhysicalDeviceFeatures2 want{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    want.features.geometryShader = want.features.fillModeNonSolid = want.features.textureCompressionBC =
        want.features.samplerAnisotropy = VK_TRUE;
    want.features.occlusionQueryPrecise = c.occlusionQueryPrecise;
    precise_queries_ = c.occlusionQueryPrecise;
    want.features.robustBufferAccess = VK_TRUE;  // a title's indices may reach past its vertices
    VkPhysicalDeviceVulkan13Features w13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features w12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    w13.dynamicRendering = w13.synchronization2 = w12.timelineSemaphore = w12.hostQueryReset = VK_TRUE;
    want.pNext = &w12, w12.pNext = &w13;
    if (border_colours_) {
        ext.push_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
        border.pNext = nullptr;
        w13.pNext = &border;
    }
    float priority = 1;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = family_, qi.queueCount = 1, qi.pQueuePriorities = &priority;
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    di.pNext = &want;
    di.queueCreateInfoCount = 1, di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = uint32_t(ext.size()), di.ppEnabledExtensionNames = ext.data();
    if (!Check(vkCreateDevice(phys_, &di, nullptr, &dev_), "device")) return false;
#define VK_LOAD(name) vk##name = reinterpret_cast<PFN_vk##name>(vkGetDeviceProcAddr(dev_, "vk" #name));
#define VK_NEED(name) VK_LOAD(name) if (!vk##name) { LOGE("vulkan: no vk" #name); return false; }
    VK_DEVICE_FUNCTIONS(VK_NEED)
    VK_OPTIONAL_DEVICE_FUNCTIONS(VK_LOAD)
#undef VK_LOAD
#undef VK_NEED
    vkGetDeviceQueue(dev_, family_, 0, &queue_);
    VmaVulkanFunctions vfn{};
    vfn.vkGetInstanceProcAddr = get;
    vfn.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
    VmaAllocatorCreateInfo ai{};
    ai.physicalDevice = phys_, ai.device = dev_, ai.instance = inst_;
    ai.vulkanApiVersion = VK_API_VERSION_1_3;
    ai.pVulkanFunctions = &vfn;
    return Check(vmaCreateAllocator(&ai, &vma_), "allocator");
}

// the first connected display at its largest mode, driven directly: the console's TV, or a Linux console without a
// window system
bool VulkanBackend::OpenDisplay() {
    if (std::getenv("XBE_VK_OFFSCREEN") || !vkGetPhysicalDeviceDisplayPropertiesKHR || !vkCreateSwapchainKHR) return false;
    uint32_t n = 0;
    vkGetPhysicalDeviceDisplayPropertiesKHR(phys_, &n, nullptr);
    std::vector<VkDisplayPropertiesKHR> displays(n);
    vkGetPhysicalDeviceDisplayPropertiesKHR(phys_, &n, displays.data());
    if (displays.empty()) return false;
    VkDisplayKHR display = displays[0].display;
    vkGetDisplayModePropertiesKHR(phys_, display, &n, nullptr);
    std::vector<VkDisplayModePropertiesKHR> modes(n);
    vkGetDisplayModePropertiesKHR(phys_, display, &n, modes.data());
    if (modes.empty()) return false;
    // XBE_VK_HEIGHT: at most this many lines
    const char* cap = std::getenv("XBE_VK_HEIGHT");
    const uint32_t lines = cap ? uint32_t(std::atoi(cap)) : UINT32_MAX;
    VkDisplayModePropertiesKHR mode = modes[0];
    for (const auto& m : modes) {
        auto rank = [&](const VkDisplayModePropertiesKHR& x) {
            const auto& r = x.parameters;
            return std::tuple(r.visibleRegion.height <= lines, uint64_t(r.visibleRegion.width) * r.visibleRegion.height, r.refreshRate);
        };
        if (rank(m) > rank(mode)) mode = m;
    }
    vkGetPhysicalDeviceDisplayPlanePropertiesKHR(phys_, &n, nullptr);
    std::vector<VkDisplayPlanePropertiesKHR> planes(n);
    vkGetPhysicalDeviceDisplayPlanePropertiesKHR(phys_, &n, planes.data());
    for (uint32_t p = 0; p < planes.size(); p++) {
        if (planes[p].currentDisplay && planes[p].currentDisplay != display) continue;
        vkGetDisplayPlaneSupportedDisplaysKHR(phys_, p, &n, nullptr);
        std::vector<VkDisplayKHR> on(n);
        vkGetDisplayPlaneSupportedDisplaysKHR(phys_, p, &n, on.data());
        if (std::find(on.begin(), on.end(), display) == on.end()) continue;
        VkDisplaySurfaceCreateInfoKHR si{VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR};
        si.displayMode = mode.displayMode, si.planeIndex = p, si.planeStackIndex = planes[p].currentStackIndex;
        si.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, si.globalAlpha = 1;
        si.alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
        si.imageExtent = mode.parameters.visibleRegion;
        if (!Check(vkCreateDisplayPlaneSurfaceKHR(inst_, &si, nullptr, &surface_), "display surface")) continue;
        VkBool32 ok = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(phys_, family_, surface_, &ok);
        if (ok && CreateSwapchain()) {
            LOGR("Vulkan display: %s, %ux%u at %u mHz", displays[0].displayName ? displays[0].displayName : "?", out_w_, out_h_,
                 mode.parameters.refreshRate);
            return true;
        }
        vkDestroySurfaceKHR(inst_, surface_, nullptr);
        surface_ = VK_NULL_HANDLE;
    }
    return false;
}

bool VulkanBackend::CreateSwapchain() {
    if (swap_) vkDeviceWaitIdle(dev_);
    VkSurfaceCapabilitiesKHR caps{};
    if (!Check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys_, surface_, &caps), "surface capabilities")) return false;
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys_, surface_, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(n);
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys_, surface_, &n, formats.data());
    if (formats.empty()) return false;
    VkSurfaceFormatKHR format = formats[0];
    for (const auto& f : formats) {
        if (f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR && (f.format == kBgra || f.format == VK_FORMAT_R8G8B8A8_UNORM)) {
            format = f;
            break;
        }
    }
    if (caps.currentExtent.width != UINT32_MAX) out_w_ = caps.currentExtent.width, out_h_ = caps.currentExtent.height;
    VkSwapchainCreateInfoKHR si{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    si.surface = surface_;
    si.minImageCount = std::max(caps.minImageCount, 3u);
    if (caps.maxImageCount) si.minImageCount = std::min(si.minImageCount, caps.maxImageCount);
    si.imageFormat = format.format, si.imageColorSpace = format.colorSpace;
    si.imageExtent = {out_w_, out_h_}, si.imageArrayLayers = 1;
    si.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    si.preTransform = caps.currentTransform;
    si.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    si.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    si.clipped = VK_TRUE;
    si.oldSwapchain = swap_;
    VkSwapchainKHR made;
    if (!Check(vkCreateSwapchainKHR(dev_, &si, nullptr, &made), "swapchain")) return false;
    for (Image& i : screens_) vkDestroyImageView(dev_, i.attach, nullptr);
    if (swap_) vkDestroySwapchainKHR(dev_, swap_, nullptr);
    swap_ = made;
    vkGetSwapchainImagesKHR(dev_, swap_, &n, nullptr);
    std::vector<VkImage> images(n);
    vkGetSwapchainImagesKHR(dev_, swap_, &n, images.data());
    screens_.assign(n, {});
    VkSemaphoreCreateInfo sem{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    while (drawn_.size() < n) vkCreateSemaphore(dev_, &sem, nullptr, &drawn_.emplace_back());
    for (uint32_t i = 0; i < n; i++) {
        screens_[i].img = images[i], screens_[i].fmt = format.format;
        screens_[i].w = out_w_, screens_[i].h = out_h_;
        screens_[i].attach = CreateView(screens_[i], VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    return true;
}

// one set for every shader, as the D3D12 root signature: two constant buffers, four textures, four samplers
bool VulkanBackend::CreateLayouts() {
    VkDescriptorSetLayoutBinding b[spirv::kBindings] = {};
    for (uint32_t i = 0; i < spirv::kBindings; i++) {
        b[i].binding = i, b[i].descriptorCount = 1;
        b[i].descriptorType = i < spirv::kTextures ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                              : i < spirv::kSamplers ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER;
        b[i].stageFlags = i < spirv::kTextures ? VK_SHADER_STAGE_ALL_GRAPHICS : VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo si{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    si.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    si.bindingCount = spirv::kBindings, si.pBindings = b;
    if (!Check(vkCreateDescriptorSetLayout(dev_, &si, nullptr, &set_layout_), "set layout")) return false;
    VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    li.setLayoutCount = 1, li.pSetLayouts = &set_layout_;
    return Check(vkCreatePipelineLayout(dev_, &li, nullptr, &layout_), "pipeline layout");
}

bool VulkanBackend::CreateFrames() {
    VkSemaphoreTypeCreateInfo ti{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    si.pNext = &ti;
    if (!Check(vkCreateSemaphore(dev_, &si, nullptr, &fence_), "timeline")) return false;
    si.pNext = nullptr;
    for (Frame& f : frames_) {
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.queueFamilyIndex = family_;
        VkCommandBuffer cbs[2];
        if (!Check(vkCreateCommandPool(dev_, &pi, nullptr, &f.pool), "command pool")) return false;
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = f.pool, ai.commandBufferCount = 2;
        if (!Check(vkAllocateCommandBuffers(dev_, &ai, cbs), "command buffers")) return false;
        f.early = cbs[0], f.cb = cbs[1];
        vkCreateSemaphore(dev_, &si, nullptr, &f.acquired);
        if (!CreateBuffer(f.upload, kUploadSize,
                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                              VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, false))
            return false;
    }
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_OCCLUSION, qi.queryCount = kQueries;
    query_fence_.assign(kQueries, 0);
    return Check(vkCreateQueryPool(dev_, &qi, nullptr, &queries_), "query pool");
}

std::vector<char> ReadFile(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

// through a second file, so a run cut short leaves no half written one
void WriteFile(const std::filesystem::path& p, const void* data, size_t size) {
    std::filesystem::path part = p;
    part += ".part";
    {
        std::ofstream f(part, std::ios::binary);
        if (!f.write(static_cast<const char*>(data), std::streamsize(size))) return;
    }
    std::error_code ec;
    std::filesystem::rename(part, p, ec);
}

void VulkanBackend::LoadCaches() {
    texturedumper::Update();
    cache_dir_ = app::ExeDir() / "shadercache";
    std::error_code ec;
    std::filesystem::create_directories(cache_dir_, ec);
    std::vector<char> data = ReadFile(cache_dir_ / "pipelines.bin");  // the driver checks it is its own
    VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    ci.initialDataSize = data.size(), ci.pInitialData = data.data();
    if (vkCreatePipelineCache(dev_, &ci, nullptr, &cache_) != VK_SUCCESS) {
        ci.initialDataSize = 0;
        vkCreatePipelineCache(dev_, &ci, nullptr, &cache_);
    }
}

void VulkanBackend::SavePipelineCache() {
    if (pipelines_made_ == cache_saved_) return;
    cache_saved_ = pipelines_made_;
    size_t size = 0;
    vkGetPipelineCacheData(dev_, cache_, &size, nullptr);
    std::vector<char> data(size);
    if (size && vkGetPipelineCacheData(dev_, cache_, &size, data.data()) == VK_SUCCESS)
        WriteFile(cache_dir_ / "pipelines.bin", data.data(), size);
}

bool VulkanBackend::Init(uint32_t width, uint32_t height) {
    g_reversed_depth = true;
    g_draws_wounds = true;
    guest_w_ = width, guest_h_ = height;
    if (!CreateDevice() || !CreateLayouts() || !CreateFrames()) return false;
    if (!OpenDisplay()) {
        LOGR("Vulkan: off screen, %ux%u", out_w_, out_h_);
        if (!CreateImage(screens_.emplace_back(), kBgra, out_w_, out_h_,
                         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
            return false;
    }
    LoadCaches();
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = VK_LOD_CLAMP_NONE;
    vkCreateSampler(dev_, &si, nullptr, &point_);
    si.magFilter = si.minFilter = VK_FILTER_LINEAR, si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    vkCreateSampler(dev_, &si, nullptr, &linear_);
    Begin();
    const VkImageUsageFlags sampled = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const std::vector<uint8_t> black(4, 0);
    CreateImage(lut_, kBgra, 256, 1, sampled);
    for (int k : {kTex2D, kTex3D, kTexCube}) {
        // a 3D view needs a 3D image, which one slice does not make by itself
        if (!CreateImage(none_[k], kBgra, 1, 1, sampled, 1, k == kTex3D ? 2 : 1, k == kTexCube)) return false;
        const std::vector<uint8_t> slices(4 * none_[k].depth, 0);
        for (uint32_t l = 0; l < none_[k].layers; l++) CopyToImage(early_, none_[k], 0, l, slices, 4, false);
        Barrier(early_, none_[k], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    none_[kTexNone] = none_[kTex2D];
    UploadGammaRamp();
    gamma_ = false;
    ApplySettings();
    g_backend = this;
    LOGI("vulkan: %ux%u guest, %ux%u output, render scale %.3f", width, height, out_w_, out_h_, scale_);
    return true;
}

// resources

VkImageView VulkanBackend::CreateView(const Image& i, VkImageViewType type, VkImageAspectFlags aspect) {
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = i.img, vi.viewType = type, vi.format = i.fmt;
    if (i.solid) vi.components.a = VK_COMPONENT_SWIZZLE_ONE;
    vi.subresourceRange = {aspect, 0, i.levels, 0, i.layers};
    VkImageView v = VK_NULL_HANDLE;
    Check(vkCreateImageView(dev_, &vi, nullptr, &v), "image view");
    return v;
}

bool VulkanBackend::CreateImage(Image& i, VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage, uint32_t levels,
                                uint32_t depth, bool cube, bool solid) {
    i = {};
    i.solid = solid;
    i.fmt = fmt, i.w = w, i.h = h, i.depth = depth, i.layers = cube ? 6 : 1;
    i.levels = std::min(levels, uint32_t(std::bit_width(std::max({w, h, depth}))));
    i.aspect = fmt == kDepthFormat ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT
               : fmt == VK_FORMAT_D32_SFLOAT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    ii.imageType = depth > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ii.format = fmt, ii.extent = {w, h, depth}, ii.mipLevels = i.levels, ii.arrayLayers = i.layers;
    ii.samples = VK_SAMPLE_COUNT_1_BIT, ii.usage = usage;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO;
    if (!Check(vmaCreateImage(vma_, &ii, &ai, &i.img, &i.mem, nullptr), "image")) return false;
    if (usage & VK_IMAGE_USAGE_SAMPLED_BIT)
        i.view = CreateView(i, cube ? VK_IMAGE_VIEW_TYPE_CUBE : depth > 1 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D,
                            i.aspect & ~VK_IMAGE_ASPECT_STENCIL_BIT);
    if (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))
        i.attach = CreateView(i, VK_IMAGE_VIEW_TYPE_2D, i.aspect);
    return true;
}

void VulkanBackend::Destroy(Image& i) {
    if (i.view) vkDestroyImageView(dev_, i.view, nullptr);
    if (i.attach) vkDestroyImageView(dev_, i.attach, nullptr);
    if (i.img) vmaDestroyImage(vma_, i.img, i.mem);
    i = {};
}

bool VulkanBackend::CreateBuffer(Buffer& b, uint64_t size, VkBufferUsageFlags usage, bool readback) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size, bi.usage = usage;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO;
    ai.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | (readback ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
                                                            : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
    ai.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VmaAllocationInfo info{};
    if (!Check(vmaCreateBuffer(vma_, &bi, &ai, &b.buf, &b.mem, &info), "buffer")) return false;
    b.map = static_cast<uint8_t*>(info.pMappedData);
    return true;
}

VulkanBackend::Alloc VulkanBackend::Upload(uint64_t size, uint64_t align) {
    Frame& f = CurrentFrame();
    uint64_t o = (f.used + align - 1) & ~(align - 1);
    if (o + size <= kUploadSize) {
        f.used = o + size;
        return {f.upload.buf, o, f.upload.map + o};
    }
    // too big for the ring: a buffer of its own, released with the frame
    Buffer b;
    if (!CreateBuffer(b, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                   VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, false)) {
        LOGE("vulkan: out of memory for an upload of %llu bytes", (unsigned long long)size);
        logx::Flush();
        std::abort();
    }
    f.buffers.push_back(b);
    return {b.buf, 0, b.map};
}

// commands

void VulkanBackend::Begin() {
    Frame& f = CurrentFrame();
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(f.early, &bi);
    vkBeginCommandBuffer(f.cb, &bi);
    early_ = f.early, cb_ = f.cb;
    in_pass_ = false;
    bound_pso_ = VK_NULL_HANDLE;
    dynamics_set_ = bindings_set_ = false;
    vsc_ = dc_ = {};
}

// screen: the frame drew the acquired picture, shown next
void VulkanBackend::Submit(bool wait, bool screen) {
    EndPass();
    vkEndCommandBuffer(early_);
    vkEndCommandBuffer(cb_);
    Frame& f = CurrentFrame();
    VkCommandBufferSubmitInfo cbs[2] = {{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}};
    cbs[0].commandBuffer = early_, cbs[1].commandBuffer = cb_;
    VkSemaphoreSubmitInfo acquired{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    VkSemaphoreSubmitInfo signal[2] = {{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}};
    signal[0].semaphore = fence_, signal[0].value = ++fence_value_, signal[0].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    if (screen) {
        acquired.semaphore = f.acquired, acquired.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        signal[1].semaphore = drawn_[screen_], signal[1].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    }
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 2, si.pCommandBufferInfos = cbs;
    si.waitSemaphoreInfoCount = screen, si.pWaitSemaphoreInfos = &acquired;
    si.signalSemaphoreInfoCount = 1 + screen, si.pSignalSemaphoreInfos = signal;
    if (!Check(vkQueueSubmit2(queue_, 1, &si, VK_NULL_HANDLE), "submit")) {
        // the value would never come: a lost device cannot go on
        LOGE("vulkan: the GPU stopped");
        logx::Flush();
        std::abort();
    }
    f.fence = fence_value_;
    if (wait) {
        ResetFrame(f);
        Begin();
    }
}

void VulkanBackend::WaitGpu(uint64_t value) {
    if (!value) return;
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1, wi.pSemaphores = &fence_, wi.pValues = &value;
    vkWaitSemaphores(dev_, &wi, UINT64_MAX);
}

// waits for the frame's last use and gives back what it held
void VulkanBackend::ResetFrame(Frame& f) {
    WaitGpu(f.fence);
    vkResetCommandPool(dev_, f.pool, 0);
    for (Image& i : f.images) Destroy(i);
    for (Buffer& b : f.buffers) vmaDestroyBuffer(vma_, b.buf, b.mem);
    for (VkSampler s : f.samplers) vkDestroySampler(dev_, s, nullptr);
    f.images.clear(), f.buffers.clear(), f.samplers.clear();
    f.used = 0;
}

void VulkanBackend::Barrier(VkCommandBuffer cb, Image& i, VkImageLayout want) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    Use from = UseOf(i.layout), to = UseOf(want);
    // an image new in memory another one left: that one's use was waited for
    b.srcStageMask = from.stage, b.srcAccessMask = from.access;
    b.dstStageMask = to.stage, b.dstAccessMask = to.access;
    b.oldLayout = i.layout, b.newLayout = want;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = i.img;
    b.subresourceRange = {i.aspect, 0, i.levels, 0, i.layers};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1, di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cb, &di);
    i.layout = want;
}

// draws go to these until EndPass; kept when they are bound already
void VulkanBackend::BeginPass(Image* color, Image* depth) {
    if (in_pass_ && pass_color_ == color && pass_depth_ == depth) return;
    EndPass();
    for (Image* i : {color, depth}) {
        if (!i) continue;
        // also when the layout stays: this pass follows the writes of the last one
        Barrier(cb_, *i, i == color ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    }
    VkRenderingAttachmentInfo c{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, d = c;
    c.loadOp = d.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    c.storeOp = d.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    const Image& any = color ? *color : *depth;
    ri.renderArea = {{0, 0}, {any.w, any.h}};
    ri.layerCount = 1;
    if (color) {
        c.imageView = color->attach, c.imageLayout = color->layout;
        ri.colorAttachmentCount = 1, ri.pColorAttachments = &c;
    }
    if (depth) {
        d.imageView = depth->attach, d.imageLayout = depth->layout;
        ri.pDepthAttachment = ri.pStencilAttachment = &d;
    }
    vkCmdBeginRendering(cb_, &ri);
    in_pass_ = true;
    pass_color_ = color, pass_depth_ = depth;
}

// level 0 to the start of buf, rows packed
void VulkanBackend::CopyToBuffer(Image& src, VkBuffer buf) {
    To(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy r{};
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {src.w, src.h, 1};
    VkMemoryBarrier2 m{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    m.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, m.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    m.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, m.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1, di.pMemoryBarriers = &m;
    vkCmdPipelineBarrier2(cb_, &di);  // after the copy before into the same memory
    vkCmdCopyImageToBuffer(cb_, src.img, src.layout, buf, 1, &r);
    m.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, m.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    vkCmdPipelineBarrier2(cb_, &di);
}

// a level's rows, pitch apart; what the source is short of the image is 0. The image is left a transfer destination
void VulkanBackend::CopyToImage(VkCommandBuffer cb, Image& i, uint32_t level, uint32_t layer, const std::vector<uint8_t>& px,
                                uint32_t pitch, bool blocks) {
    if (i.layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) Barrier(cb, i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    uint32_t w = std::max(i.w >> level, 1u), h = std::max(i.h >> level, 1u), z = std::max(i.depth >> level, 1u);
    uint32_t rows = blocks ? (h + 3) / 4 : h;
    uint32_t row = blocks ? (w + 3) / 4 * (i.fmt == VK_FORMAT_BC1_RGBA_UNORM_BLOCK ? 8 : 16) : w * 4;
    Alloc a = Upload(uint64_t(row) * rows * z, 16);
    size_t src_rows = pitch ? px.size() / pitch / z : 0;
    for (uint32_t s = 0; s < z; s++) {
        for (uint32_t y = 0; y < rows; y++) {
            uint8_t* dst = a.cpu + (size_t(s) * rows + y) * row;
            uint32_t n = y < src_rows ? std::min(pitch, row) : 0;
            if (n) std::memcpy(dst, &px[(size_t(s) * src_rows + y) * pitch], n);
            std::memset(dst + n, 0, row - n);
        }
    }
    VkBufferImageCopy r{};
    r.bufferOffset = a.off;
    r.imageSubresource = {i.aspect, level, layer, 1};
    r.imageExtent = {w, h, z};
    vkCmdCopyBufferToImage(cb, a.buf, i.img, i.layout, 1, &r);
}

// shaders and pipelines

Shader VulkanBackend::Compile(const std::string& src, const char* entry, spirv::Stage stage) {
    constexpr uint32_t kSpirvMagic = 0x07230203;
    constexpr uint64_t kVersion = 1;  // raised when spirv.cpp makes other code from the same source
    uint64_t hash = Hash(src.data(), src.size(), Hash(entry, std::strlen(entry), kVersion << 8 | uint64_t(stage)));
    auto it = modules_.find(hash);
    if (it != modules_.end()) return it->second;
    char name[32];
    snprintf(name, sizeof(name), "%016llx.spv", (unsigned long long)hash);
    std::vector<char> file = ReadFile(cache_dir_ / name);
    std::vector<uint32_t> code(file.size() / 4);
    std::memcpy(code.data(), file.data(), code.size() * 4);
    if (code.empty() || code[0] != kSpirvMagic) {
        code = spirv::Compile(src, entry, stage);
        if (!code.empty()) WriteFile(cache_dir_ / name, code.data(), code.size() * 4);
    }
    Shader s;
    s.hash = hash;
    if (!code.empty()) {
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = code.size() * 4, mi.pCode = code.data();
        Check(vkCreateShaderModule(dev_, &mi, nullptr, &s.module), "shader");
    }
    return modules_[hash] = s;
}

// pass: a full screen pass, which tests no depth unless k has a depth target alone
VkPipeline VulkanBackend::MakePipeline(const Shader& vs, const Shader* gs, const Shader& ps, const PsoKey& k, bool pass) {
    VkPipelineShaderStageCreateInfo stages[3] = {};
    uint32_t n = 0;
    auto stage = [&](const Shader& s, VkShaderStageFlagBits bit, const char* entry) {
        stages[n] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        stages[n].stage = bit, stages[n].module = s.module, stages[n].pName = entry;
        n++;
    };
    stage(vs, VK_SHADER_STAGE_VERTEX_BIT, pass ? "vs" : "main");
    if (gs) stage(*gs, VK_SHADER_STAGE_GEOMETRY_BIT, "main");
    stage(ps, VK_SHADER_STAGE_FRAGMENT_BIT, pass ? "psmain" : "main");

    VkVertexInputAttributeDescription at[16];
    VkVertexInputBindingDescription bd[16];
    uint32_t attributes = 0, buffers = 0, seen = 0;
    for (uint32_t r = 0; r < 16; r++) {
        if (!((k.regs >> r) & 1)) continue;
        uint32_t e = k.elements[r], buffer = (e >> 8) & 0xFF;
        at[attributes] = {attributes, buffer, VertexFormat(uint8_t(e)), e >> 16};  // locations follow the registers present
        attributes++;
        if (!((seen >> buffer) & 1)) bd[buffers++] = {buffer, 0, VK_VERTEX_INPUT_RATE_VERTEX};
        seen |= 1u << buffer;
    }
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexAttributeDescriptionCount = attributes, vi.pVertexAttributeDescriptions = at;
    vi.vertexBindingDescriptionCount = buffers, vi.pVertexBindingDescriptions = bd;
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = k.topo == uint32_t(Topology::Points)  ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
                  : k.topo == uint32_t(Topology::Lines) ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    constexpr uint32_t kFillWireframe = 0x1B01;  // D3DFILL_WIREFRAME
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = !gs && k.fill == kFillWireframe ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    rs.depthBiasEnable = !pass;
    rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    if (pass && k.has_ds) {
        ds.depthTestEnable = ds.depthWriteEnable = VK_TRUE;
        ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    }
    VkPipelineColorBlendAttachmentState ba{};
    ba.blendEnable = k.blend != 0;
    ba.srcColorBlendFactor = ba.srcAlphaBlendFactor = Blend(k.src);
    ba.dstColorBlendFactor = ba.dstAlphaBlendFactor = Blend(k.dst);
    ba.colorBlendOp = ba.alphaBlendOp = BlendOp(k.op);
    if (pass) ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    ba.colorWriteMask = k.wmask;
    VkPipelineColorBlendStateCreateInfo bs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    bs.attachmentCount = k.has_rt, bs.pAttachments = &ba;
    static const VkDynamicState dyn[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_OP,
        VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
        VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = pass ? 2 : uint32_t(std::size(dyn)) - (attributes ? 0 : 1), dy.pDynamicStates = dyn;
    VkFormat color = VkFormat(k.rtfmt);
    VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = k.has_rt, ri.pColorAttachmentFormats = &color;
    ri.depthAttachmentFormat = ri.stencilAttachmentFormat = k.has_ds ? kDepthFormat : VK_FORMAT_UNDEFINED;
    VkGraphicsPipelineCreateInfo pi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pi.pNext = &ri;
    pi.stageCount = n, pi.pStages = stages;
    pi.pVertexInputState = &vi, pi.pInputAssemblyState = &ia, pi.pViewportState = &vp, pi.pRasterizationState = &rs;
    pi.pMultisampleState = &ms, pi.pDepthStencilState = &ds, pi.pColorBlendState = &bs, pi.pDynamicState = &dy;
    pi.layout = layout_;
    VkPipeline p = VK_NULL_HANDLE;
    Check(vkCreateGraphicsPipelines(dev_, cache_, 1, &pi, nullptr, &p), "pipeline");
    pipelines_made_++;
    return p;
}

VkPipeline VulkanBackend::EnsurePipeline(const PsoKey& k, const Shader& vs, const Shader& ps) {
    uint64_t h = Hash(&k, sizeof(k));
    auto it = psos_.find(h);
    if (it != psos_.end()) return it->second;
    // a point is drawn as its whole console pixel, or a sprite as its square, by a geometry shader
    Shader gs;
    bool points = k.topo == uint32_t(Topology::Points);
    if (points) gs = Compile(k.sprite ? SpriteHlsl() : PointHlsl(), "main", spirv::Stage::Geometry);
    if (points && !gs.module) return psos_[h] = VK_NULL_HANDLE;
    return psos_[h] = MakePipeline(vs, points ? &gs : nullptr, ps, k, false);
}

// a full screen pass's pipeline for the target format; mask 0 writes depth
VkPipeline VulkanBackend::EnsurePass(const char* hlsl, VkFormat fmt, uint32_t mask, bool over) {
    uint64_t key = Hash(hlsl, std::strlen(hlsl), uint64_t(fmt) << 8 | mask << 1 | uint32_t(over));
    auto it = passes_.find(key);
    if (it != passes_.end()) return it->second;
    Shader vs = Compile(hlsl, "vs", spirv::Stage::Vertex), ps = Compile(hlsl, "psmain", spirv::Stage::Pixel);
    if (!vs.module || !ps.module) return passes_[key] = VK_NULL_HANDLE;
    PsoKey k{};
    k.topo = uint32_t(Topology::Triangles);
    k.has_rt = mask != 0, k.has_ds = mask == 0, k.rtfmt = uint32_t(fmt), k.wmask = mask;
    k.blend = over, k.src = 1, k.dst = 0x303;
    return passes_[key] = MakePipeline(vs, nullptr, ps, k, true);
}

// Direct3D's clip space has y up: a viewport of negative height turns Vulkan's over
void VulkanBackend::SetViewport(float x, float y, float w, float h, const VkRect2D& scissor) {
    VkViewport vp{x, y + h, w, -h, 0, 1};
    vkCmdSetViewport(cb_, 0, 1, &vp);
    vkCmdSetScissor(cb_, 0, 1, &scissor);
    dynamics_set_ = false;
}

void VulkanBackend::DrawFullScreen(VkPipeline p, const void* constants, size_t size, Image* a, Image* b) {
    if (!p) return;
    Alloc cb = Upload(256, 256);
    std::memcpy(cb.cpu, constants, size);
    Bindings bind{};
    for (auto& i : bind.buffers) i = {cb.buf, cb.off, 256};
    for (int i = 0; i < 4; i++) {
        Image* t = i == 0 && a ? a : i == 1 && b ? b : &none_[kTex2D];
        bind.images[i] = {VK_NULL_HANDLE, t->view, t->layout};
        bind.samplers[i] = {i ? point_ : linear_, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
    }
    vkCmdBindPipeline(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    bound_pso_ = p;
    dynamics_set_ = false;
    SetBindings(bind);
    vkCmdDraw(cb_, 3, 1, 0, 0);
}

// src over dst's viewport, all of it without one
void VulkanBackend::Blit(Image& src, Image& dst, const float uvrect[4], const BlitOptions& o, const VkViewport* vp,
                         const VkRect2D* scissor) {
    To(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    BeginPass(&dst, nullptr);
    VkRect2D whole{{0, 0}, {dst.w, dst.h}};
    if (vp) SetViewport(vp->x, vp->y, vp->width, vp->height, scissor ? *scissor : whole);
    else SetViewport(0, 0, float(dst.w), float(dst.h), whole);
    float c[12] = {uvrect[0], uvrect[1], uvrect[2], uvrect[3], o.gamma ? 1.0f : 0.0f, o.alpha ? 1.0f : 0.0f, float(o.taps), o.mul,
                   o.fxaa ? 1.0f : 0.0f};
    DrawFullScreen(EnsurePass(kBlitHlsl, dst.fmt, 0xF, o.over), c, sizeof(c), &src, &lut_);
}

// targets

// a surface's colour or depth target; a smaller depth surface laid on the depth buffer's memory is a target of its own
uint64_t VulkanBackend::SizedTargetKey(uint32_t data, bool depth, uint32_t gw, uint32_t gh) const {
    uint64_t key = uint64_t(data) << 1 | (depth ? 1 : 0);
    if (!depth || (gw == guest_w_ && gh == guest_h_)) return key;
    return key | uint64_t(gw) << 34 | uint64_t(gh) << 48;
}

// the surface's target at its size, null when there is none
Target* VulkanBackend::FindTarget(const Surface& s, bool depth) {
    if (!s.header) return nullptr;
    uint32_t data = mem::VirtualFromPhysical(s.data), gw, gh;
    SurfaceSize(s, gw, gh);
    auto it = targets_.find(SizedTargetKey(data, depth, gw, gh));
    if (it == targets_.end() || it->second.gw != gw || it->second.gh != gh) return nullptr;
    target_used_[data] = frame_;
    return &it->second;
}

// the surface's target, made again at its size when that changed
Target* VulkanBackend::EnsureTarget(const Surface& s, bool depth) {
    if (!s.header) return nullptr;
    if (Target* t = FindTarget(s, depth)) return t;
    Target t;
    t.depth = depth;
    t.data = mem::VirtualFromPhysical(s.data);
    SurfaceSize(s, t.gw, t.gh);
    uint64_t key = SizedTargetKey(t.data, depth, t.gw, t.gh);
    target_used_[t.data] = frame_;
    EndPass();
    auto it = targets_.find(key);
    if (it != targets_.end()) {
        Release(it->second.img);
        Release(it->second.fb);
        targets_.erase(it);
    }
    uint32_t w = std::max(1u, uint32_t(std::lround(t.gw * scale_))), h = std::max(1u, uint32_t(std::lround(t.gh * scale_)));
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                              (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    if (!CreateImage(t.img, depth ? kDepthFormat : kBgra, w, h, usage)) return nullptr;
    t.bytes = depth ? t.gw * t.gh * 4 : GuestPitch(t.gw) * t.gh;
    t.epoch = DirtyEpoch(t.data);
    t.sig = MemSig(t.data, t.bytes);
    Target* made = &(targets_[key] = std::move(t));
    // new ones are cleared: black, or the far end
    BeginPass(depth ? nullptr : &made->img, depth ? &made->img : nullptr);
    VkClearAttachment ca{};
    ca.aspectMask = made->img.aspect;
    VkClearRect r{{{0, 0}, {w, h}}, 0, 1};
    vkCmdClearAttachments(cb_, 1, &ca, 1, &r);
    return made;
}

// the draw's targets with the CPU's pixels in them; Draw begins their pass once its textures are bound
bool VulkanBackend::BindTargets(const State& s) {
    rt_ = EnsureTarget(s.rt, false);
    ds_ = s.rs[kRsZEnable] || s.rs[kRsStencilEnable] ? EnsureTarget(s.zs, true) : nullptr;
    if (rt_ && ds_ && (rt_->img.w != ds_->img.w || rt_->img.h != ds_->img.h)) ds_ = nullptr;
    if (rt_) {
        if (LatchCpuWrite(*rt_)) UploadTarget(*rt_, s.rt);
        rt_->drawn = true;
    }
    if (ds_) ds_->drawn = true;
    return rt_ || ds_;
}

// CPU pixels of a colour surface into its host target, scaled
void VulkanBackend::UploadTarget(Target& t, const Surface& s) {
    TextureDesc d;
    if (!Describe(s.header, d) || Format(d.format).depth || Format(d.format).compressed) return;
    std::vector<uint8_t> px;
    uint32_t pitch;
    // after a Sync only the pixels the CPU changed go over the picture, which stays at render scale
    bool over = !t.drawn && d.width == t.gw && d.height == t.gh && t.read.size() == size_t(t.gw) * t.gh * 4;
    if (over) {
        pitch = t.gw * 4;
        px = LatchCpuChanges(t);
    } else {
        DecodeLevel(d, 0, 0, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), nullptr, px, pitch);
    }
    Image tex;
    if (!CreateImage(tex, kBgra, d.width, d.height, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return;
    CopyToImage(early_, tex, 0, 0, px, pitch, false);
    Barrier(early_, tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    float uv[4] = {0, 0, 1, 1};
    Blit(tex, t.img, uv, {.alpha = true, .over = over});
    Release(tex);
    t.epoch = DirtyEpoch(t.data);
    t.sig = MemSig(t.data, t.bytes);
}

// a depth buffer drawn as colour into another depth buffer's memory: copied as depth
bool VulkanBackend::DepthCopy(const State& s) {
    TextureDesc d;
    if (!s.rt.header || !s.textures[0] || !Describe(s.textures[0], d) || Format(d.format).depth || d.cube || d.depth != 1) return false;
    uint32_t gw, gh;
    SurfaceSize(s.rt, gw, gh);
    auto di = targets_.find(SizedTargetKey(mem::VirtualFromPhysical(s.rt.data), true, gw, gh));
    auto si = targets_.find(SizedTargetKey(d.data, true, d.width, d.height));
    if (di == targets_.end() || si == targets_.end() || di == si) return false;
    Image &src = si->second.img, &dst = di->second.img;
    VkPipeline p = EnsurePass(kDepthHlsl, VK_FORMAT_UNDEFINED, 0, false);
    if (!p) return false;
    To(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    BeginPass(nullptr, &dst);
    SetViewport(0, 0, float(dst.w), float(dst.h), {{0, 0}, {dst.w, dst.h}});
    DrawFullScreen(p, "", 1, &src, nullptr);
    di->second.drawn = true;
    return true;
}

// textures

Image* VulkanBackend::BindTargetTexture(const State& s, int stage, const TextureDesc& d, Target& t, StageTextures& stages) {
    constexpr float kUpscaledMin = 1.01f;  // host texels per console texel past rounding: the target is upscaled
    TexInfo& info = stages.info[stage];
    if (&t == ds_) return nullptr;
    stages.rt[stage] = true;
    info.flags |= kTexTarget;
    if (!t.depth && LatchCpuWrite(t)) {
        Surface su;
        su.header = s.textures[size_t(stage)];
        UploadTarget(t, su);
    }
    info.kind = kTex2D;
    // a pass shrinking it averages each tap over a console texel, else upscaled taps skip texels and ghost
    float k = float(t.img.w) / t.gw;
    if (!t.depth && k > kUpscaledMin && rt_ && rt_ != &t && (t.gw > rt_->gw || t.gh > rt_->gh)) {
        stages.wide[stage] = k;
        info.flags |= kTexWide;
    }
    if (&t == rt_) {
        // the console reads the pixels it is about to overwrite: give the draw a copy
        if (!t.fb && !CreateImage(t.fb, t.img.fmt, t.img.w, t.img.h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
            return nullptr;
        To(t.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        To(t.fb, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy r{};
        r.srcSubresource = r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.extent = {t.img.w, t.img.h, 1};
        vkCmdCopyImage(cb_, t.img.img, t.img.layout, t.fb.img, t.fb.layout, 1, &r);
        To(t.fb, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        return &t.fb;
    }
    To(t.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (t.depth) info.shadow = ShadowDepthKind(d.format);
    return &t.img;
}

// a texture in guest memory: made again when its layout changed, uploaded again when its bytes did
Image* VulkanBackend::BindGuestTexture(const State& s, int stage, const TextureDesc& d, const FormatInfo& fi, StageTextures& stages) {
    StagePalette palette;
    ReadStagePalette(s, stage, d, palette);
    const uint64_t key = uint64_t(palette.va) << 32 | d.data;
    Tex& tx = textures_[key];
    // uploads run ahead of the frame's draws, unless one of them has read this texture already
    const bool same = SameTexture(tx, d), used = tx.frame == presents_ + 1;
    if (!same) {
        Release(tx.img);
        ReleasePack(tx);
        tx = {};
        tx.d = d;
        uint32_t w = d.width, h = d.height, levels = d.levels;
        if (fi.compressed && ((w | h) & 3)) w = (w + 3) & ~3u, h = (h + 3) & ~3u, levels = 1;
        if (!CreateImage(tx.img, HostFormat(fi.host), w, h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, levels,
                         d.depth, d.cube)) {
            textures_.erase(key);
            return nullptr;
        }
    }
    // cheap change check once per frame: lock epochs plus a sample of the bytes
    if (!used || !same || tx.palette != palette.hash) {
        tx.frame = presents_ + 1;
        tx.palette = palette.hash;
        const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
        uint64_t sig = MemSig(d.data, TotalSize(d)) ^ DirtyEpoch(d.data) ^ palette.hash;
        if (sig != tx.sig || !same) {
            tx.sig = sig;
            const bool late = same && used;
            if (late) EndPass();
            VkCommandBuffer cb = late ? cb_ : early_;
            std::vector<uint8_t> px;
            uint32_t pitch;
            for (uint32_t f = 0; f < tx.img.layers; f++) {
                for (uint32_t l = 0; l < tx.img.levels; l++) {
                    DecodeLevel(d, l, f, p, palette.va ? palette.colours : nullptr, px, pitch);
                    CopyToImage(cb, tx.img, l, f, px, pitch, fi.compressed);
                }
            }
            Barrier(cb, tx.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            const uint32_t* colours = palette.va ? palette.colours : nullptr;
            ReleasePack(tx);
            uint64_t name = texturedumper::Key(d, fi, p, colours);
            texturedumper::Dump(name, d, p, colours);
            tx.pack_key = texturedumper::Replacing() ? name : 0;
            tx.solid = tx.pack_key && Opaque(d, p, colours);
        }
    }
    if (tx.pack_key) LatchPackImage(tx);
    if (tx.pack) return &tx.pack;
    if (fi.depth) stages.info[stage].shadow = ShadowDepthKind(d.format);
    return &tx.img;
}

// the texture pack's image for tx once it has loaded; the console's is drawn until then, and when memory runs short
void VulkanBackend::LatchPackImage(Tex& tx) {
    constexpr uint64_t kMostBytes = 2ull << 30, kMostPerFrame = 24ull << 20;
    if (pack_bytes_ > kMostBytes || pack_frame_ > kMostPerFrame) return;
    texturedumper::Image img;
    texturedumper::Lookup got = texturedumper::Take(tx.pack_key, img);
    if (got == texturedumper::Lookup::Loading) return;
    tx.pack_key = 0;
    if (got == texturedumper::Lookup::None) return;
    VkFormat fmt = kBgra;
    switch (img.format) {
        case DXGI_FORMAT_BC1_UNORM: fmt = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; break;
        case DXGI_FORMAT_BC2_UNORM: fmt = VK_FORMAT_BC2_UNORM_BLOCK; break;
        case DXGI_FORMAT_BC3_UNORM: fmt = VK_FORMAT_BC3_UNORM_BLOCK; break;
        case DXGI_FORMAT_BC7_UNORM: fmt = VK_FORMAT_BC7_UNORM_BLOCK; break;
        case DXGI_FORMAT_R8G8B8A8_UNORM: fmt = VK_FORMAT_R8G8B8A8_UNORM; break;
        default: break;
    }
    if (!CreateImage(tx.pack, fmt, img.width, img.height, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                     uint32_t(img.levels.size()), 1, false, tx.solid)) {
        tx.pack = {};
        return;
    }
    // nothing has read it yet, so its upload runs ahead of the frame's draws
    for (uint32_t l = 0; l < tx.pack.levels; l++) {
        CopyToImage(early_, tx.pack, l, 0, img.levels[l].px, img.levels[l].pitch, fmt != kBgra && fmt != VK_FORMAT_R8G8B8A8_UNORM);
        tx.pack_size += img.levels[l].px.size();
    }
    Barrier(early_, tx.pack, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    pack_bytes_ += tx.pack_size, pack_frame_ += tx.pack_size;
}

void VulkanBackend::ReleasePack(Tex& tx) {
    Release(tx.pack);
    pack_bytes_ -= tx.pack_size;
    tx.pack_size = tx.pack_key = 0;
}

Image* VulkanBackend::BindTexture(const State& s, int stage, StageTextures& stages) {
    TextureDesc d;
    if (!s.textures[size_t(stage)] || !Describe(s.textures[size_t(stage)], d)) return nullptr;
    const FormatInfo& fi = Format(d.format);
    stages.info[stage].kind = TextureKind(d);
    stages.info[stage].rect = d.linear;
    // rendered by the GPU: sample the target itself; DXT data loaded over a target's memory is not it
    auto t = targets_.find(SizedTargetKey(d.data, fi.depth, d.width, d.height));
    Image* i = t != targets_.end() && !d.cube && d.depth == 1 && !fi.compressed ? BindTargetTexture(s, stage, d, t->second, stages)
                                                                                : BindGuestTexture(s, stage, d, fi, stages);
    if (i) stages.levels[stage] = i->levels;
    return i;
}

VkSampler VulkanBackend::EnsureSampler(const VkSamplerCreateInfo& info, const float border[4]) {
    constexpr size_t kMostSamplers = 2000;  // drivers allow 4000 or more
    VkSamplerCreateInfo si = info;
    VkSamplerCustomBorderColorCreateInfoEXT custom{VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    auto edge = [](VkSamplerAddressMode m) { return m == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER; };
    if (edge(si.addressModeU) || edge(si.addressModeV) || edge(si.addressModeW)) {
        bool black = !border[0] && !border[1] && !border[2], white = border[0] == 1 && border[1] == 1 && border[2] == 1 && border[3] == 1;
        if (black && !border[3]) si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        else if (black && border[3] == 1) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        else if (white) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        else if (border_colours_) {
            si.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
            std::memcpy(custom.customBorderColor.float32, border, sizeof(float) * 4);
        }
    }
    si.pNext = nullptr;
    uint64_t key = Hash(&si, sizeof(si), Hash(&custom.customBorderColor, sizeof(custom.customBorderColor)));
    auto it = samplers_.find(key);
    if (it != samplers_.end()) return it->second;
    if (samplers_.size() >= kMostSamplers) {
        for (auto& [k, v] : samplers_) CurrentFrame().samplers.push_back(v);
        samplers_.clear();
    }
    if (si.borderColor == VK_BORDER_COLOR_FLOAT_CUSTOM_EXT) si.pNext = &custom;
    VkSampler s = VK_NULL_HANDLE;
    if (!Check(vkCreateSampler(dev_, &si, nullptr, &s), "sampler")) return point_;
    return samplers_[key] = s;
}

VkSampler VulkanBackend::StageSampler(const State& s, int i, const StageTextures& stages, bool clamp, bool fixed) {
    // D3DTEXF: 1 point, 2 linear, 3 anisotropic
    constexpr uint32_t kLinear = 2, kAnisotropic = 3;
    const auto& t = s.tss[size_t(i)];
    uint32_t mag = t[kTssMagFilter], min = t[kTssMinFilter], mip = t[kTssMipFilter];
    VkSamplerCreateInfo si;
    std::memset(&si, 0, sizeof(si));  // hashed, padding included
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = mag >= kLinear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.minFilter = min >= kLinear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = mip == kLinear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    uint32_t an = min == kAnisotropic || mag == kAnisotropic ? std::max<uint32_t>(t[kTssMaxAnisotropy], 1) : 1;
    // forced only where the title filters across mip levels and the texture has them
    uint32_t forced = app::Get().aniso;
    if (forced && min >= kLinear && mip && stages.levels[i] > 1 && !stages.info[i].shadow) an = forced;
    if (an > 1 && !stages.info[i].shadow) {
        si.anisotropyEnable = VK_TRUE;
        si.maxAnisotropy = std::min(float(an), props_.limits.maxSamplerAnisotropy);
        // Direct3D's anisotropic filter is linear throughout
        si.magFilter = si.minFilter = VK_FILTER_LINEAR, si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    }
    // clamp: the draw's coordinates all lie in 0..1 (UnitTexcoords), so wrap is read as clamp, unless the fixed
    // function moves this stage's out of that range with a texture matrix or generates them
    if (fixed && ((t[kTssTexCoordIndex] >> 16 & 7) || (t[kTssTextureTransformFlags] & 7))) clamp = false;
    si.addressModeU = Address(clamp && t[kTssAddressU] == kTaddressWrap ? kTaddressClamp : t[kTssAddressU]);
    si.addressModeV = Address(clamp && t[kTssAddressV] == kTaddressWrap ? kTaddressClamp : t[kTssAddressV]);
    si.addressModeW = Address(t[kTssAddressW]);
    float bias = Bits(t[kTssMipLodBias]), most = props_.limits.maxSamplerLodBias;
    si.mipLodBias = bias == bias ? std::clamp(bias, -most, most) : 0;
    si.minLod = float(t[kTssMaxMipLevel]);
    si.maxLod = mip ? std::max(VK_LOD_CLAMP_NONE, si.minLod) : si.minLod;
    if (stages.info[i].shadow) {
        // the console tests texel OP r, Vulkan tests r OP texel; with both reversed (g_reversed_depth) it is the same OP
        si.magFilter = si.minFilter = min >= kLinear || mag >= kLinear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.compareEnable = VK_TRUE;
        si.compareOp = VkCompareOp(Cmp(s.rs[kRsShadowFunc]));
    }
    float border[4];
    Color(t[kTssBorderColor], border);
    return EnsureSampler(si, border);
}

// draws

void VulkanBackend::UploadConstants(const State& s, const DrawShaders& sh, const Assembled& a, const StageTextures& stages,
                                    GuestExtent size) {
    // a wounded character's follow the constants
    const bool wounds = sh.prog && !s.vs->wounds.empty();
    if (wounds || !vsc_.buffer || std::memcmp(last_vsc_.data(), s.vsc.data(), sizeof(s.vsc))) {
        const size_t extra = wounds ? s.vs->wounds.size() * sizeof(s.vs->wounds[0]) : 0;
        Alloc u = Upload(sizeof(s.vsc) + extra, 256);
        std::memcpy(u.cpu, s.vsc.data(), sizeof(s.vsc));
        if (wounds) std::memcpy(u.cpu + sizeof(s.vsc), s.vs->wounds.data(), extra);
        last_vsc_ = s.vsc;
        vsc_ = {u.buf, u.off, sizeof(s.vsc) + extra};
    }
    DrawConstants c{};
    const Target& t = rt_ ? *rt_ : *ds_;
    const float scale = float(t.img.w) / float(t.gw);
    FillSurfaceConstants(s, size, c);
    // points: host pixels per console pixel, also keeps them off the far edge pull out of screen passes
    if (a.topology == Topology::Points) c.surf[3] = scale;
    FillFogConstants(s, sh.prog, c);
    FillCombinerConstants(s, c);
    FillDepthConstants(s, sh, a.topology, c);
    // the XDK's screen space offset puts the console's positions half a pixel right and down of the host's, unless a
    // program writes them without c-37; render target reads move back that far (TexUv)
    FillTextureConstants(s, !sh.prog || ReadsViewportOffset(s.vs->program) ? -0.5f * scale : 0.0f, stages, c);
    if (sh.fixed_transform) {
        FillTransformConstants(s, size, c);
        FillLightConstants(s, sh.fk, c);
    }
    if (dc_.buffer && !std::memcmp(&last_dc_, &c, sizeof(c))) return;
    Alloc u = Upload(sizeof(c), 256);
    std::memcpy(u.cpu, &c, sizeof(c));
    last_dc_ = c;
    dc_ = {u.buf, u.off, sizeof(c)};
}

void VulkanBackend::SetDynamics(const State& s, const Assembled& a, bool expanded, uint32_t gw) {
    constexpr uint32_t kCullCw = 0x900;  // D3DCULL_CW
    const Target& t = rt_ ? *rt_ : *ds_;
    DrawDynamics d;
    std::memset(&d, 0, sizeof(d));
    // the viewport covers the target, the guest viewport is in the shader; the scissor clips to it
    int w = int(t.img.w), h = int(t.img.h);
    d.viewport = {0, float(h), float(w), -float(h), 0, 1};
    float sc = float(w) / gw;
    int x0 = int(s.viewport.x * sc), y0 = int(s.viewport.y * sc);
    int x1 = int((s.viewport.x + s.viewport.w) * sc), y1 = int((s.viewport.y + s.viewport.h) * sc);
    if (s.scissor_count) {
        x0 = std::max(x0, int(s.scissors[0] * sc)), y0 = std::max(y0, int(s.scissors[1] * sc));
        x1 = std::min(x1, int(s.scissors[2] * sc)), y1 = std::min(y1, int(s.scissors[3] * sc));
    }
    x0 = std::clamp(x0, 0, w), y0 = std::clamp(y0, 0, h);
    d.scissor = {{x0, y0}, {uint32_t(std::max(std::clamp(x1, 0, w) - x0, 0)), uint32_t(std::max(std::clamp(y1, 0, h) - y0, 0))}};
    Color(SimpleState(s, kMBlendColor), d.blend);
    d.stencil_ref = SimpleState(s, kMStencilRef) & 0xFF;
    if (ds_ && s.rs[kRsZEnable]) {
        d.zen = 1;
        d.zwrite = SimpleState(s, kMZWriteEnable) != 0;
        d.zfunc = ReversedCmp(SimpleState(s, kMZFunc));
    }
    if (ds_ && s.rs[kRsStencilEnable]) {
        d.sten = 1;
        d.sfunc = VkCompareOp(Cmp(SimpleState(s, kMStencilFunc)));
        d.stencil_mask = SimpleState(s, kMStencilMask) & 0xFF;
        d.stencil_write = SimpleState(s, kMStencilWriteMask) & 0xFF;
        d.sfail = StencilOp(s.rs[kRsStencilFail]);
        d.szfail = StencilOp(SimpleState(s, kMStencilZFail));
        d.spass = StencilOp(SimpleState(s, kMStencilPass));
    }
    // polygon offset slopes are per console pixel, an upscaled target's are smaller; toward the camera is up on
    // reversed depth. The units are in ReversedDepthHlsl
    if (ds_ && OffsetsPolygons(s, a.topology)) d.slope = -Bits(SimpleState(s, kMSlopeScale)) * float(ds_->img.w) / ds_->gw;
    uint32_t cull = s.rs[kRsCullMode];
    if (cull && a.topology == Topology::Triangles && !expanded) d.cull = VK_CULL_MODE_BACK_BIT;
    // culling clockwise leaves counter clockwise as the front; a point is front facing
    d.front = cull == kCullCw && !expanded ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    d.topology = PrimitiveTopology(a);
    if (dynamics_set_ && !std::memcmp(&d, &dynamics_, sizeof(d))) return;
    dynamics_ = d;
    dynamics_set_ = true;
    vkCmdSetViewport(cb_, 0, 1, &d.viewport);
    vkCmdSetScissor(cb_, 0, 1, &d.scissor);
    vkCmdSetBlendConstants(cb_, d.blend);
    vkCmdSetDepthTestEnable(cb_, d.zen);
    vkCmdSetDepthWriteEnable(cb_, d.zwrite);
    vkCmdSetDepthCompareOp(cb_, d.zfunc);
    vkCmdSetStencilTestEnable(cb_, d.sten);
    vkCmdSetStencilOp(cb_, VK_STENCIL_FACE_FRONT_AND_BACK, d.sfail, d.spass, d.szfail, d.sfunc);
    vkCmdSetStencilCompareMask(cb_, VK_STENCIL_FACE_FRONT_AND_BACK, d.stencil_mask);
    vkCmdSetStencilWriteMask(cb_, VK_STENCIL_FACE_FRONT_AND_BACK, d.stencil_write);
    vkCmdSetStencilReference(cb_, VK_STENCIL_FACE_FRONT_AND_BACK, d.stencil_ref);
    vkCmdSetDepthBias(cb_, 0, 0, d.slope);
    vkCmdSetCullMode(cb_, d.cull);
    vkCmdSetFrontFace(cb_, d.front);
    vkCmdSetPrimitiveTopology(cb_, d.topology);
}

void VulkanBackend::SetBindings(const Bindings& b) {
    if (bindings_set_ && !std::memcmp(&b, &bindings_, sizeof(b))) return;
    bindings_ = b;
    bindings_set_ = true;
    VkWriteDescriptorSet w[spirv::kBindings];
    for (uint32_t i = 0; i < spirv::kBindings; i++) {
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[i].dstBinding = i, w[i].descriptorCount = 1;
        if (i < spirv::kTextures) w[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, w[i].pBufferInfo = &b.buffers[i];
        else if (i < spirv::kSamplers) w[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, w[i].pImageInfo = &b.images[i - spirv::kTextures];
        else w[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, w[i].pImageInfo = &b.samplers[i - spirv::kSamplers];
    }
    vkCmdPushDescriptorSetKHR(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, spirv::kBindings, w);
}

void VulkanBackend::DrawGeometry(const Assembled& a) {
    VkBuffer bufs[16];
    VkDeviceSize offs[16], sizes[16], strides[16];
    for (uint32_t i = 0; i < a.buffer_count; i++) {
        const VertexBuffer& b = a.buffers[i];
        Alloc vb = Upload(std::max(b.bytes, 4u), 16);
        std::memcpy(vb.cpu, b.src, b.bytes);
        bufs[i] = vb.buf, offs[i] = vb.off, sizes[i] = std::max(b.bytes, 4u), strides[i] = b.stride;
    }
    if (a.buffer_count) vkCmdBindVertexBuffers2(cb_, 0, a.buffer_count, bufs, offs, sizes, strides);
    if (!a.index_count) {
        vkCmdDraw(cb_, a.draw_count, 1, 0, 0);
        return;
    }
    uint32_t bytes = a.index_count * (a.index16 ? 2 : 4);
    Alloc ib = Upload(bytes, 4);
    std::memcpy(ib.cpu, a.index_src, bytes);
    vkCmdBindIndexBuffer(cb_, ib.buf, ib.off, a.index16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
    vkCmdDrawIndexed(cb_, a.index_count, 1, 0, a.base_vertex, 0);
}

// a draw while the title counts visible pixels gets an occlusion query of its own, kNoQuery otherwise
uint32_t VulkanBackend::BeginCountedDraw(const State& s) {
    if (!s.simple[kMCountEnable >> 2]) return kNoQuery;
    uint32_t q = query_next_++ % kQueries;
    vkResetQueryPool(dev_, queries_, q, 1);
    query_fence_[q] = fence_value_ + 1;
    vkCmdBeginQuery(cb_, queries_, q, precise_queries_ ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    // the console counts its own pixels: the bound target's scale comes out
    const Target& t = rt_ ? *rt_ : *ds_;
    counted_.push_back({q, float(t.img.w) * float(t.img.h) / (float(t.gw) * float(t.gh))});
    return q;
}

// reports whose draws the GPU has finished, written as the console's GPU writes them: time, count, then 0 for done
void VulkanBackend::DeliverReports() {
    uint64_t done = DoneFence();
    while (!reports_.empty() && reports_.front().fence <= done) {
        const Report& r = reports_.front();
        double pixels = 0;
        for (const Query& q : r.queries) {
            uint64_t n = 0;
            vkGetQueryPoolResults(dev_, queries_, q.index, 1, sizeof(n), &n, sizeof(n), VK_QUERY_RESULT_64_BIT);
            pixels += double(n) / q.samples_per_pixel;
        }
        kernel::W32(r.va, uint32_t(presents_));
        kernel::W32(r.va + 4, 0);
        kernel::W32(r.va + 8, uint32_t(std::lround(pixels)));
        std::atomic_thread_fence(std::memory_order_release);
        kernel::W32(r.va + 12, 0);
        reports_.pop_front();
    }
}

void VulkanBackend::Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) {
    if (SpriteOnStage3(s, prim)) {
        Draw(SpriteStageZero(s), prim, start, count, indices);
        return;
    }
    draws_++;
    if (DepthCopy(s)) return;
    Assembled& a = asm_;
    if (!Assemble(s, prim, start, count, indices, a)) return;
    // past the ring every upload is a buffer of its own; and a query slot still in flight must finish first
    if (CurrentFrame().used > kUploadSize - kUploadReserve ||
        (s.simple[kMCountEnable >> 2] && query_fence_[query_next_ % kQueries] > DoneFence()))
        Submit(true);
    if (!BindTargets(s)) return;

    DrawShaders sh = ClassifyShaders(s, a, count);
    if (sh.prog) EnsureProgramHash(s);
    uint64_t vkey = VertexKey(s, a, sh);
    auto known = shader_src_.find(vkey);
    Shader vs;
    if (known != shader_src_.end()) {
        vs = modules_[known->second];
    } else {
        std::string src = ReversedDepthHlsl(VertexHlsl(s, a, sh));
        vs = Compile(sh.quad ? QuadHlsl(std::move(src)) : src, "main", spirv::Stage::Vertex);
        shader_src_[vkey] = vs.hash;
    }

    StageTextures stages;
    Image* images[4];
    for (int i = 0; i < 4; i++) images[i] = BindTexture(s, i, stages);

    constexpr uint64_t kPixelKeySalt = 0x9E3779B97F4A7C15ull;  // apart from the vertex shaders' keys
    PixelKey pk = MakePixelKey(s, stages.info);
    pk.quad = sh.quad;
    uint64_t pkey = Hash(&pk, sizeof(pk)) ^ kPixelKeySalt;
    known = shader_src_.find(pkey);
    Shader ps;
    if (known != shader_src_.end()) {
        ps = modules_[known->second];
    } else {
        ps = Compile(PixelHlsl(pk), "main", spirv::Stage::Pixel);
        shader_src_[pkey] = ps.hash;
    }
    if (!vs.module || !ps.module) return;

    PsoKey k;
    std::memset(&k, 0, sizeof(k));
    k.vs = vs.hash, k.ps = ps.hash;
    k.regs = a.regs;
    for (size_t r = 0; r < 16; r++)
        if ((a.regs >> r) & 1) k.elements[r] = a.elements[r].format | uint32_t(a.elements[r].buffer) << 8 | uint32_t(a.elements[r].offset) << 16;
    k.topo = uint32_t(a.topology), k.sprite = sh.sprite;
    k.has_rt = rt_ != nullptr, k.has_ds = ds_ != nullptr;
    k.rtfmt = rt_ ? uint32_t(rt_->img.fmt) : 0;
    k.blend = SimpleState(s, kMBlendEnable) != 0;
    if (k.blend) k.src = SimpleState(s, kMSrcBlend), k.dst = SimpleState(s, kMDestBlend), k.op = SimpleState(s, kMBlendOp);
    uint32_t cw = SimpleState(s, kMColorWriteEnable);
    // console ARGB bytes to RGBA bits
    k.wmask = ((cw >> 16) & 1) | ((cw >> 8) & 1) << 1 | (cw & 1) << 2 | ((cw >> 24) & 1) << 3;
    k.fill = s.rs[kRsFillMode];
    VkPipeline pso = EnsurePipeline(k, vs, ps);
    if (!pso) return;

    GuestExtent size;
    SurfaceSize(rt_ ? s.rt : s.zs, size.w, size.h);
    UploadConstants(s, sh, a, stages, size);
    Bindings bind;
    std::memset(&bind, 0, sizeof(bind));
    bind.buffers[0] = vsc_, bind.buffers[1] = dc_;
    const bool fixed = !a.pretransformed && !sh.prog;
    const bool clamp = AnyStageWraps(s) && UnitTexcoords(a);
    for (int i = 0; i < 4; i++) {
        const Image& t = images[i] ? *images[i] : none_[stages.info[i].kind];
        bind.images[i].imageView = t.view, bind.images[i].imageLayout = t.layout;
        bind.samplers[i].sampler = StageSampler(s, i, stages, clamp, fixed);
    }

    BeginPass(rt_ ? &rt_->img : nullptr, ds_ ? &ds_->img : nullptr);
    if (pso != bound_pso_) vkCmdBindPipeline(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, pso);
    bound_pso_ = pso;
    SetBindings(bind);
    SetDynamics(s, a, a.topology == Topology::Points, size.w);
    uint32_t query = BeginCountedDraw(s);
    DrawGeometry(a);
    if (query != kNoQuery) vkCmdEndQuery(cb_, queries_, query);
}

void VulkanBackend::Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
                          uint32_t stencil) {
    Target* rt = (flags & kClearTarget) ? EnsureTarget(s.rt, false) : nullptr;
    Target* ds = (flags & (kClearZ | kClearStencil)) ? EnsureTarget(s.zs, true) : nullptr;
    auto clear = [&](Target& t) {
        std::vector<VkClearRect> rs;
        auto add = [&](const VkRect2D& r) {
            if (r.extent.width && r.extent.height) rs.push_back({r, 0, 1});
        };
        if (count && rects) {
            for (uint32_t i = 0; i < count; i++) {
                int32_t r[4];
                std::memcpy(r, rects + size_t(i) * sizeof(r), sizeof(r));
                add(ScaledRect(t, r[0], r[1], r[2], r[3]));
            }
        } else {
            const auto& v = s.viewport;
            add(ScaledRect(t, int(v.x), int(v.y), int(v.x + v.w), int(v.y + v.h)));
        }
        t.drawn = true;
        if (rs.empty()) return;
        // the pair the draws around it use stays bound
        if (!in_pass_ || (t.depth ? pass_depth_ : pass_color_) != &t.img)
            BeginPass(t.depth ? nullptr : &t.img, t.depth ? &t.img : nullptr);
        VkClearAttachment ca{};
        if (t.depth) {
            ca.aspectMask = ((flags & kClearZ) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | ((flags & kClearStencil) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
            ca.clearValue.depthStencil = {1 - std::clamp(z, 0.0f, 1.0f), stencil & 0xFF};
        } else {
            Color(color, ca.clearValue.color.float32);
            ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            // D3DCLEAR_TARGET_R/G/B/A are bits 4 to 7, in the write mask's order
            uint32_t mask = (flags & kClearTarget) >> 4;
            if (mask != 0xF) {
                float col[4];
                std::memcpy(col, ca.clearValue.color.float32, sizeof(col));
                BeginPass(&t.img, nullptr);  // the pass's pipeline knows no depth target
                VkPipeline p = EnsurePass(kClearHlsl, t.img.fmt, mask, false);
                for (const VkClearRect& r : rs) {
                    SetViewport(0, 0, float(t.img.w), float(t.img.h), r.rect);
                    DrawFullScreen(p, col, sizeof(col), nullptr, nullptr);
                }
                return;
            }
        }
        vkCmdClearAttachments(cb_, 1, &ca, uint32_t(rs.size()), rs.data());
    };
    // pixels the CPU wrote before this clear go in first, a later upload would paint over the clear
    if (rt && LatchCpuWrite(*rt)) UploadTarget(*rt, s.rt);
    if (rt && ds && rt->img.w == ds->img.w && rt->img.h == ds->img.h) BeginPass(&rt->img, &ds->img);
    if (rt) clear(*rt);
    if (ds) clear(*ds);
}

void VulkanBackend::Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects, uint32_t dst_points,
                         float src_kx, float src_ky) {
    Target* from = FindTarget(src, false);
    // pixels the CPU made: the copy happens in memory, textures and targets pick it up from there
    if (!from || !from->drawn) {
        if (!CopySurfaceMemory(src, dst, count, src_rects, dst_points)) LOG_FIRST(8, "vulkan: CopyRects %08X to %08X skipped", src.data, dst.data);
        else if (Target* to = FindTarget(dst, false)) UploadTarget(*to, dst);
        return;
    }
    Target* to = EnsureTarget(dst, false);
    if (!to || from == to) return;
    float dst_scale = float(to->img.w) / to->gw;
    bool listed = count && src_rects;
    uint32_t n = listed ? count : 1;
    to->drawn = true;
    if (src_kx != 1 || src_ky != 1) {
        // scales differ: drawn across, in the guest pixels the rects use
        constexpr float kTapsSlack = 1e-3f;  // taps round down a ratio a hair over a whole number
        float gw = from->gw * src_kx, gh = from->gh * src_ky;
        for (uint32_t i = 0; i < n; i++) {
            DrawnRect r{.x0 = 0, .y0 = 0, .x1 = std::min(gw, float(to->gw)), .y1 = std::min(gh, float(to->gh))};
            if (listed) r = ReadDrawnRect(src_rects, dst_points, i);
            if (r.x1 <= r.x0 || r.y1 <= r.y0) continue;
            VkViewport vp{r.dx * dst_scale, r.dy * dst_scale, (r.x1 - r.x0) * dst_scale, (r.y1 - r.y0) * dst_scale, 0, 1};
            int l = std::max(int(vp.x), 0), u = std::max(int(vp.y), 0);
            int right = std::min(int(vp.x + vp.width), int(to->img.w)), bottom = std::min(int(vp.y + vp.height), int(to->img.h));
            if (right <= l || bottom <= u) continue;
            VkRect2D scissor{{l, u}, {uint32_t(right - l), uint32_t(bottom - u)}};
            float uv[4] = {r.x0 / gw, r.y0 / gh, (r.x1 - r.x0) / gw, (r.y1 - r.y0) / gh};
            uint32_t taps = uint32_t(std::ceil(std::max(float(from->img.w) / gw / dst_scale, 1.0f) - kTapsSlack));
            Blit(from->img, to->img, uv, {.alpha = true, .taps = taps}, &vp, &scissor);
        }
        return;
    }
    To(from->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    EndPass();
    Barrier(cb_, to->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);  // also after another copy into it
    const Image &a = from->img, &b = to->img;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t l = 0, t = 0, r = std::min(a.w, b.w), d = std::min(a.h, b.h), dx = 0, dy = 0;
        if (listed) {
            GuestRect g = ReadGuestRect(src_rects, i);
            l = ScaleUnsigned(g.left, dst_scale), t = ScaleUnsigned(g.top, dst_scale);
            r = std::min(ScaleUnsigned(g.right, dst_scale), a.w), d = std::min(ScaleUnsigned(g.bottom, dst_scale), a.h);
            dx = l, dy = t;
            if (dst_points) {
                GuestPoint p = ReadGuestPoint(dst_points, i);
                dx = ScaleUnsigned(p.x, dst_scale), dy = ScaleUnsigned(p.y, dst_scale);
            }
        }
        if (r <= l || d <= t || dx >= b.w || dy >= b.h) continue;
        VkImageCopy c{};
        c.srcSubresource = c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.srcOffset = {int(l), int(t), 0}, c.dstOffset = {int(dx), int(dy), 0};
        c.extent = {std::min(r - l, b.w - dx), std::min(d - t, b.h - dy), 1};
        vkCmdCopyImage(cb_, a.img, a.layout, b.img, b.layout, 1, &c);
    }
}

// frames

void VulkanBackend::UploadGammaRamp() {
    ramp_dirty_ = false;
    std::vector<uint8_t> px(256 * 4, 255);
    bool identity = true;
    for (int i = 0; i < 256; i++) {
        for (int c = 0; c < 3; c++) {
            px[size_t(i * 4 + 2 - c)] = ramp_[c * 256 + i];  // red, green, blue ramps to BGRA
            identity &= ramp_[c * 256 + i] == i;
        }
    }
    gamma_ = !identity;
    EndPass();
    CopyToImage(cb_, lut_, 0, 0, px, 256 * 4, false);
    Barrier(cb_, lut_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

// textures unused for ten seconds go, levels stream theirs in and out
void VulkanBackend::ReleaseOldTextures() {
    constexpr uint64_t kSweepEvery = 60, kIdleFrames = 600;
    constexpr size_t kTexturesKept = 2048;
    constexpr uint64_t kPackBytesKept = 1ull << 30;
    pack_frame_ = 0;
    if (presents_ % kSweepEvery != 0 || (textures_.size() <= kTexturesKept && pack_bytes_ < kPackBytesKept)) return;
    for (auto it = textures_.begin(); it != textures_.end();) {
        if (it->second.frame + kIdleFrames < presents_) {
            Release(it->second.img);
            ReleasePack(it->second);
            it = textures_.erase(it);
        } else {
            ++it;
        }
    }
}

// console pixels are drawn at the output's height, a percentage of it, or XBE_RENDER_SCALE times their own
void VulkanBackend::ApplySettings() {
    static const char* fixed = std::getenv("XBE_RENDER_SCALE");
    scale_ = fixed ? std::max(float(std::atof(fixed)), 0.1f) : std::max(float(out_h_) * app::Get().render_percent / 100 / guest_h_, 1.0f);
}

void VulkanBackend::Present(const Surface& front) {
#ifdef XBE_PS5_TITLE
    crash::Frame(uint32_t(draws_ - draws_seen_)), draws_seen_ = draws_;
#endif
    Target* t = EnsureTarget(front, false);
    if (t && LatchCpuWrite(*t)) UploadTarget(*t, front);
    if (ramp_dirty_) UploadGammaRamp();
    bool acquired = false;
    if (swap_) {
        // twice: the display may have changed under the first swapchain
        for (int i = 0; i < 2 && !acquired; i++) {
            VkResult r = vkAcquireNextImageKHR(dev_, swap_, UINT64_MAX, CurrentFrame().acquired, VK_NULL_HANDLE, &screen_);
            acquired = r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
            if (!acquired) CreateSwapchain();
        }
    }
    if (acquired || !swap_) {
        Image& out = screens_[screen_];
        EndPass();
        if (swap_) out.layout = VK_IMAGE_LAYOUT_UNDEFINED;  // an acquired picture's old contents go
        BeginPass(&out, nullptr);
        VkClearAttachment ca{VK_IMAGE_ASPECT_COLOR_BIT, 0, {{{0, 0, 0, 1}}}};
        VkClearRect all{{{0, 0}, {out.w, out.h}}, 0, 1};
        vkCmdClearAttachments(cb_, 1, &ca, 1, &all);
        if (t) {
            // 16:9 when the console reports a widescreen display, else 4:3
            float aspect = app::Widescreen() ? 16.0f / 9.0f : 4.0f / 3.0f;
            float w = float(out.w), h = float(out.h), vw = std::min(w, h * aspect), vh = vw / aspect;
            VkViewport vp{(w - vw) / 2, (h - vh) / 2, vw, vh, 0, 1};
            float uv[4] = {0, 0, 1, 1};
            const uint32_t taps = uint32_t(std::ceil(std::max(float(t->img.h) / vh, 1.0f) - 0.01f));  // drawn larger: averaged
            Blit(t->img, out, uv, {.gamma = gamma_, .taps = taps, .fxaa = app::Get().antialiasing == app::AntiAliasing::Fxaa}, &vp);
        }
        EndPass();
        if (swap_) Barrier(cb_, out, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    }
    Submit(false, acquired);
    present_fence_[presents_ % (kFrames + 1)].store(fence_value_);
    DeliverReports();
    if (acquired) {
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1, pi.pWaitSemaphores = &drawn_[screen_];
        pi.swapchainCount = 1, pi.pSwapchains = &swap_, pi.pImageIndices = &screen_;
        VkResult r = vkQueuePresentKHR(queue_, &pi);
        if (r == VK_ERROR_OUT_OF_DATE_KHR) CreateSwapchain();
        else Check(r, "present");
    }
    presents_++;
    presents_seen_.store(presents_);
    frame_++;
    ResetFrame(CurrentFrame());
    Begin();
    ReleaseOldTextures();
    constexpr uint64_t kReportEvery = 300;
    if (presents_ % kReportEvery == 0) {
        auto now = std::chrono::steady_clock::now();
        LOGR("vulkan: frame %llu, %.1f fps, %llu draws a frame, %zu pipelines, %zu textures, %llu MB of the pack", (unsigned long long)presents_,
             kReportEvery / std::chrono::duration<double>(now - fps_t_).count(), (unsigned long long)(draws_ / kReportEvery),
             psos_.size(), textures_.size(), (unsigned long long)(pack_bytes_ >> 20));
        fps_t_ = now;
        draws_ = draws_seen_ = 0;
        SavePipelineCache();
    }
}

// read-back

// down: takes the shrunk copy when there is one, reused when it has an image already
Image* VulkanBackend::CopySource(Target& t, Image& down) {
    if (t.img.w == t.gw && t.img.h == t.gh) return &t.img;
    if (!down && !CreateImage(down, kBgra, t.gw, t.gh, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) return nullptr;
    float uv[4] = {0, 0, 1, 1};
    Blit(t.img, down, uv, {.alpha = true});
    return &down;
}

// the CPU reads a surface the GPU drew: bring the pixels back
void VulkanBackend::Sync(uint32_t data, uint32_t) {
    auto it = targets_.find(uint64_t(data) << 1);
    if (it == targets_.end() || !it->second.drawn || TargetStale(data)) return;
    Target& t = it->second;
    Image down;
    Buffer rb;
    const size_t row = size_t(t.gw) * 4;
    Image* src = CopySource(t, down);
    if (!src || !CreateBuffer(rb, row * t.gh, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true)) return;
    CopyToBuffer(*src, rb.buf);
    Release(down);
    Submit(true);
    // colour targets are 32 bit linear in guest memory, the pitch rounds to 64 bytes
    uint8_t* guest = static_cast<uint8_t*>(kernel::HostPtr(data));
    for (uint32_t y = 0; y < t.gh; y++) std::memcpy(guest + size_t(y) * GuestPitch(t.gw), rb.map + y * row, row);
    t.read.assign(rb.map, rb.map + row * t.gh);
    vmaDestroyBuffer(vma_, rb.buf, rb.mem);
    t.drawn = false;
    t.sig = MemSig(t.data, t.bytes);
}

bool VulkanBackend::DeliverLate(uint32_t data) {
    std::lock_guard lock(late_lock_);
    auto it = late_.find(data);
    if (it == late_.end()) return false;
    Late& l = it->second;
    uint64_t done = DoneFence(), now = presents_seen_.load();
    int best = -1;
    for (int i = 0; i < kFrames; i++) {
        bool finished = l.fence[i] && l.fence[i] <= done, recent = now - l.frame[i] <= uint64_t(kFrames) + 1;
        if (finished && recent && (best < 0 || l.fence[i] > l.fence[best])) best = i;
    }
    if (best < 0) return false;
    if (l.fence[best] > l.delivered) {
        const size_t row = size_t(l.gw) * 4;
        uint8_t* guest = static_cast<uint8_t*>(kernel::HostPtr(data));
        for (uint32_t y = 0; y < l.gh; y++) std::memcpy(guest + size_t(y) * GuestPitch(l.gw), l.rb[best].map + y * row, row);
        l.delivered = l.fence[best];
    }
    return true;
}

void VulkanBackend::RecordLate(uint32_t data) {
    auto it = targets_.find(uint64_t(data) << 1);
    if (it == targets_.end() || TargetStale(data)) return;
    Target& t = it->second;
    // what DeliverLate or Sync left in guest memory is no CPU write to upload back
    t.sig = MemSig(t.data, t.bytes);
    t.read.clear();
    std::lock_guard lock(late_lock_);
    Late& l = late_[data];
    if (l.gw != t.gw || l.gh != t.gh) {
        for (Buffer& b : l.rb)
            if (b.buf) CurrentFrame().buffers.push_back(b);
        Release(l.down);
        l = {};
        l.gw = t.gw, l.gh = t.gh;
    }
    // a copy for a later lock, unless the GPU is a whole ring behind
    uint32_t slot = l.next;
    if (l.fence[slot] > DoneFence()) return;
    Image* src = CopySource(t, l.down);
    if (!src || (!l.rb[slot].buf && !CreateBuffer(l.rb[slot], uint64_t(t.gw) * t.gh * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true))) return;
    CopyToBuffer(*src, l.rb[slot].buf);
    l.fence[slot] = fence_value_ + 1;  // the next Submit carries it
    l.frame[slot] = presents_;
    l.next = (slot + 1) % kFrames;
}

bool VulkanBackend::ReadScreen(std::vector<uint8_t>& px, uint32_t& w, uint32_t& h) {
    if (swap_ || !presents_) return false;
    Buffer rb;
    w = out_w_, h = out_h_;
    if (!CreateBuffer(rb, uint64_t(w) * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true)) return false;
    CopyToBuffer(screens_[0], rb.buf);
    Submit(true);
    px.assign(rb.map, rb.map + size_t(w) * h * 4);
    vmaDestroyBuffer(vma_, rb.buf, rb.mem);
    return true;
}

}  // namespace

std::unique_ptr<Backend> CreateBackend() { return std::make_unique<VulkanBackend>(); }

}  // namespace gpu

namespace vulkan {

bool ReadScreen(std::vector<uint8_t>& px, uint32_t& w, uint32_t& h) {
    return gpu::g_backend && gpu::g_backend->ReadScreen(px, w, h);
}
uint32_t ValidationErrors() { return gpu::g_validation_errors; }

}  // namespace vulkan
