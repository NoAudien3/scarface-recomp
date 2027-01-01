// kbm.h for hosts without a keyboard and mouse: the pad goes to the game as it is
#include <algorithm>
#include <cstring>

#include "common/kbm.h"
#include "core/input.h"
#include "kernel/memory.h"

namespace kbm {

bool enabled = false, invert_y = false, modern_pad = false, hud_prompts = false;
uint32_t sensitivity_x = 100, sensitivity_y = 100;

size_t BindingCount() { return 0; }
const char* BindingSettingName(size_t) { return ""; }
void DescribeBinding(size_t, const char** pad, const char** key, bool* changed) {
    if (pad) *pad = "";
    if (key) *key = "";
    if (changed) *changed = false;
}
void BeginBindingCapture(size_t) {}
bool BindingCaptureActive() { return false; }
void CancelBindingCapture() {}
void ResetBinding(size_t) {}
void ResetAllBindings() {}
uint32_t BindingKeyCode(Binding) { return 0; }
bool SetBindingKeyCode(Binding, uint32_t) { return false; }
uint32_t KeyCodeFromName(const char*) { return 0; }
const char* KeyCodeName(uint32_t) { return ""; }
bool DiagnosticCommandsEnabled() { return false; }
void Ui(double) {}
bool DiagnosticCommandsOpen() { return false; }
bool TakeDiagnosticCommand(char (&)[256]) { return false; }
Device LastDevice() { return Device::Pad; }
PromptContext PromptContextNow() { return PromptContext::OnFoot; }
// the map of that tutorial's buttons is among the active ones (common/kbm.cpp has what these lists are)
bool LookTutorialActive() {
    constexpr uint32_t kHead = 0x471468;
    uint8_t* base = mem::Base();
    if (!base || !mem::IsCommitted(kHead)) return false;
    auto read = [base](uint32_t va) { uint32_t v; std::memcpy(&v, base + va, 4); return v; };
    for (uint32_t map = read(kHead), n = 0; map && n < 32; map = read(map + 0x24), n++) {
        if (!mem::IsCommitted(map) || !mem::IsCommitted(map + 0x34)) break;
        uint32_t name = read(map + 4);
        char text[64] = {};
        if (base[map + 0x2A] && name && mem::IsCommitted(name) && mem::IsCommitted(name + 63)) std::memcpy(text, base + name, 63);
        if (std::strstr(text, "HUDLookTutorialActionMap")) return true;
    }
    return false;
}
void Window(void*) {}
bool Message(void*, uint32_t, uintptr_t, intptr_t, intptr_t*) { return false; }
// That tutorial asks for the triggers and shows L1 and R1, as on the PS2 (hooks.cpp, make_pack.py): either of a side's two
// will do there.
void Pad(int, input::Pad& pad) {
    uint8_t &white = pad.analog[5], &black = pad.analog[4], &left = pad.analog[6], &right = pad.analog[7];
    if (!(white || black || left || right) || !LookTutorialActive()) return;
    white = left = std::max(white, left);
    black = right = std::max(black, right);
}
void Rumble(int, uint16_t&, uint16_t&) {}

}  // namespace kbm
