// kbm.h for hosts without a keyboard and mouse: the pad goes to the game as it is
#include "common/kbm.h"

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
bool LookTutorialActive() { return false; }
void Window(void*) {}
bool Message(void*, uint32_t, uintptr_t, intptr_t, intptr_t*) { return false; }
void Pad(int, input::Pad&) {}
void Rumble(int, uint16_t&, uint16_t&) {}

}  // namespace kbm
