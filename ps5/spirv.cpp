// the runtime's HLSL to SPIR-V through glslang
#include "spirv.h"

#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>
#include <SPIRV/GlslangToSpv.h>

#include "core/log.h"

namespace spirv {

namespace {

// glslang gives a texture passed to a function a copy of its own, which SPIR-V for Vulkan does not allow, and tells
// comparison textures apart only at the call that samples them. The translator's two helpers that take a texture and a
// sampler are macros over their body instead.
void InlineTextureHelpers(std::string& s) {
    auto body = [&](const char* head, const char* name) {
        size_t at = s.find(head);
        if (at == std::string::npos) return;
        size_t end = s.find("\n}\n", at) + 3;
        std::string fn = s.substr(at, end - at);
        // one copy of the function per stage that calls it, on the stage's globals
        std::string out;
        for (int i = 0; i < 4; i++) {
            std::string call = std::string(name) + "(tex" + char('0' + i) + ", smp" + char('0' + i) + ", ";
            std::string to = std::string(name) + char('0' + i) + "(";
            bool used = false;
            for (size_t p = end; (p = s.find(call, p)) != std::string::npos; used = true) s.replace(p, call.size(), to);
            if (!used) continue;
            std::string f = fn;
            size_t open = f.find('('), args = f.find("float2 uv");
            f.replace(open, args - open, std::string(1, char('0' + i)) + "(");
            std::string t = std::string("tex") + char('0' + i), smp = std::string("smp") + char('0' + i);
            for (const char* m : {"t.SampleLevel(s, ", "t.SampleCmpLevelZero(s, "}) {
                std::string from = m, method = from.substr(1, from.size() - 5);
                for (size_t p = 0; (p = f.find(from, p)) != std::string::npos; p += t.size())
                    f.replace(p, from.size(), t + method + "(" + smp + ", ");
            }
            out += f;
        }
        // the globals are declared after the helpers
        s.erase(at, end - at);
        size_t entry = s.find("float4 main(VOut i, bool front");
        if (entry != std::string::npos) s.insert(entry, out);
    };
    body("float4 shadow(Texture2D<float> t", "shadow");
    body("float4 spreadtap(Texture2D t", "spreadtap");
}

void Replace(std::string& s, const std::string& from, const std::string& to) {
    for (size_t p = 0; (p = s.find(from, p)) != std::string::npos; p += to.size()) s.replace(p, from.size(), to);
}

}  // namespace

std::vector<uint32_t> Compile(const std::string& hlsl, const char* entry, Stage stage) {
    static const bool ready = glslang::InitializeProcess();
    if (!ready) return {};
    std::string src = hlsl;
    if (stage == Stage::Pixel) InlineTextureHelpers(src);
    Replace(src, "1.#INF", "asfloat(0x7F800000)");
    // glslang types a matrix swizzle wrong
    Replace(src, "wvp._m03_m13_m23_m33", "float4(wvp[0][3], wvp[1][3], wvp[2][3], wvp[3][3])");
    Replace(src, "wvp._m02_m12_m22_m32", "float4(wvp[0][2], wvp[1][2], wvp[2][2], wvp[3][2])");
    EShLanguage lang = stage == Stage::Vertex ? EShLangVertex : stage == Stage::Geometry ? EShLangGeometry : EShLangFragment;
    glslang::TShader shader(lang);
    const char* text = src.c_str();
    shader.setStrings(&text, 1);
    shader.setEntryPoint(entry);
    shader.setSourceEntryPoint(entry);
    shader.setEnvInput(glslang::EShSourceHlsl, lang, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
    shader.setShiftBinding(glslang::EResTexture, kTextures);
    shader.setShiftBinding(glslang::EResSampler, kSamplers);
    shader.setAutoMapBindings(true);
    shader.setAutoMapLocations(true);
    const EShMessages messages = EShMessages(EShMsgSpvRules | EShMsgVulkanRules | EShMsgReadHlsl | EShMsgHlslLegalization);
    if (!shader.parse(GetDefaultResources(), 500, false, messages)) {
        LOGE("spirv: %s\n%s", shader.getInfoLog(), src.c_str());
        return {};
    }
    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(messages) || !program.mapIO()) {
        LOGE("spirv: link: %s\n%s", program.getInfoLog(), src.c_str());
        return {};
    }
    std::vector<uint32_t> out;
    glslang::SpvOptions options;
    options.disableOptimizer = true;
    glslang::GlslangToSpv(*program.getIntermediate(lang), out, &options);
    return out;
}

}  // namespace spirv
