// ps5/words.h on made up lines
#include <cstdio>
#include <sstream>
#include <vector>

#include "../words.h"

static int failed = 0;

template <class C>
static void Say(std::basic_string<C> in, const std::basic_string<C>& want, int line) {
    uint32_t n = uint32_t(in.size());
    in += C(0);
    words::SayPs5(in.data(), n);
    if (std::basic_string<C>(in.c_str()) != want) std::printf("FAILED line %d\n", line), failed++;
}
static void Name(const char16_t* in, const char16_t* want, int line) {
    if (words::Button(in) != want) std::printf("FAILED line %d\n", line), failed++;
}
#define SAY(a, b) Say<char>(a, b, __LINE__), Say<char16_t>(u##a, u##b, __LINE__)

int main() {
    SAY("Xbox", "PS5");
    SAY("Do not turn off your Xbox console.", "Do not turn off your PS5 console.");
    SAY("THE XBOX HARD DISK, XBOX", "THE PS5 HARD DISK, PS5");
    SAY("Use an Xbox pad, an xbox. A man Xbox", "Use a PS5 pad, a PS5. A man PS5");
    SAY("An Xbox", "A PS5");
    SAY("art\\xbox\\menu.p3d xbox.p3d XboxLive [XBOX_ERROR] xbox_1", "art\\xbox\\menu.p3d xbox.p3d XboxLive [XBOX_ERROR] xbox_1");
    SAY("", ""), SAY("xbo", "xbo"), SAY("fox box", "fox box");
    Say<char16_t>(u"Xbox\u00AE console", u"PS5 console", __LINE__);
    Name(u"A", u"Cross", __LINE__), Name(u"A button", u"Cross button", __LINE__), Name(u"RIGHT TRIGGER", u"R1", __LINE__);
    Name(u"Y BUTTON", u"TRIANGLE BUTTON", __LINE__), Name(u"White button", u"L2 button", __LINE__), Name(u"Left thumbstick", u"left stick", __LINE__);
    Name(u"\u00B9", u"", __LINE__), Name(u"Start", u"", __LINE__), Name(u"Take a walk with the boys and buy a boat", u"", __LINE__);
    std::istringstream file("b2b4cc8a the X button\nnot a line\n8000000\n80000001 \n80000002 L1\n");
    auto lines = words::Lines(file);
    if (lines.size() != 2 || lines[0xb2b4cc8a] != u"the X button" || lines[0x80000002] != u"L1") std::puts("FAILED the PS2's lines"), failed++;
    if (words::Key("BUTTON_TEXT_L1") != 0xba8efa84u || words::Key("button_text_l1") != words::Key("BUTTON_TEXT_L1")) std::puts("FAILED keys"), failed++;
    if (!failed) std::puts("word tests passed");
    return failed != 0;
}
