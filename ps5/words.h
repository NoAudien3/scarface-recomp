// The console and its buttons by name in the game's text: the PlayStation's for the Xbox's. Text is changed where it
// lies when it gets no longer, and otherwise in a copy.
#pragma once
#include <cstdint>
#include <istream>
#include <string>
#include <string_view>
#include <unordered_map>

namespace words {

template <class C>
bool Is(C c, char a) {  // letter case aside; a is a small letter or no letter
    return c == C(uint8_t(a)) || (a >= 'a' && a <= 'z' && c == C(a - 32));
}
// part of a name rather than of a sentence: XboxLive_Page, art\xbox\menu
template <class C>
bool Joined(C c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '\\' || c == '/' || c == '[' || c == ']';
}

// every "Xbox" of a sentence becomes "PS5", in place. True when there was one
template <class C>
bool SayPs5(C* s, uint32_t length) {
    constexpr C kRegistered = C(0xAE);
    bool any = false;
    uint32_t out = 0;
    for (uint32_t in = 0; in < length;) {
        bool word = in + 4 <= length && Is(s[in], 'x') && Is(s[in + 1], 'b') && Is(s[in + 2], 'o') && Is(s[in + 3], 'x') &&
                    (!in || !Joined(s[in - 1])) && (in + 4 == length || !Joined(s[in + 4]));
        // a file's name goes on after its dot
        if (word && in + 5 < length && s[in + 4] == '.' && Joined(s[in + 5])) word = false;
        if (!word) {
            s[out++] = s[in++];
            continue;
        }
        // an Xbox, a PS5
        if (out >= 3 && s[out - 1] == ' ' && Is(s[out - 2], 'n') && Is(s[out - 3], 'a') && (out == 3 || !Joined(s[out - 4]))) s[--out - 1] = ' ';
        for (char c : {'P', 'S', '5'}) s[out++] = C(c);
        in += 4;
        if (in < length && s[in] == kRegistered) in++;
        any = true;
    }
    if (any) s[out] = 0;
    return any;
}

// what the text calls a button, as the game's BUTTON_TEXT_ lines have it; empty when there is no Xbox button in it
inline std::u16string Button(std::u16string_view text) {
    // longer names first
    static constexpr struct { const char *xbox, *here; } kNames[] = {
        {"right thumbstick", "right stick"}, {"left thumbstick", "left stick"}, {"right trigger", "R1"}, {"left trigger", "L1"},
        {"white", "L2"}, {"black", "R2"}, {"back", "select"}, {"rt", "R1"}, {"lt", "L1"}, {"a", "Cross"}, {"b", "Circle"}, {"x", "Square"}, {"y", "Triangle"}};
    constexpr size_t kLongest = 32;  // a button's name, not a sentence with the word "a"
    if (text.size() > kLongest) return {};
    bool capitals = text.size() > 2;
    for (char16_t c : text) capitals = capitals && !(c >= 'a' && c <= 'z');
    std::u16string out;
    bool any = false;
    for (size_t in = 0; in < text.size();) {
        bool found = false;
        for (auto& n : kNames) {
            std::string_view x = n.xbox;
            if (in + x.size() > text.size() || (in && Joined(text[in - 1])) || (in + x.size() < text.size() && Joined(text[in + x.size()]))) continue;
            size_t k = 0;
            while (k < x.size() && Is(text[in + k], x[k])) k++;
            if (k < x.size()) continue;
            for (const char* c = n.here; *c; c++) out += char16_t(capitals && *c >= 'a' && *c <= 'z' ? *c - 32 : *c);
            in += x.size(), found = any = true;
            break;
        }
        if (!found) out += text[in++];
    }
    return any ? out : std::u16string();
}

// the game's key of a line's name, in any letter case
inline uint32_t Key(std::string_view name) {
    uint32_t h = 0;
    for (char c : name) {
        int v = static_cast<signed char>(c);
        h = (h * 65599u & 0x7FFFFFFFu) ^ uint32_t(v < 'a' ? v + 0x20 : v);
    }
    return h | 0x80000000u;
}

// lines the PS2's disc has otherwise, by key: words.txt, which make_pack.py writes ("80001234 the X button")
inline std::unordered_map<uint32_t, std::u16string> Lines(std::istream& in) {
    std::unordered_map<uint32_t, std::u16string> out;
    for (std::string line; std::getline(in, line);) {
        uint32_t key = 0;
        size_t i = 0;
        for (; i < 8 && i < line.size(); i++) {
            size_t digit = std::string_view("0123456789abcdef").find(line[i]);
            if (digit == std::string_view::npos) break;
            key = key << 4 | uint32_t(digit);
        }
        if (i == 8 && line.size() > 9 && line[8] == ' ') out.emplace(key, std::u16string(line.begin() + 9, line.end()));
    }
    return out;
}

}  // namespace words
