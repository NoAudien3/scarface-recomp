#!/usr/bin/env python3
"""speed.py <default.xbe> <out.xbe> <info.txt>: the copy of the game's code that is recompiled for 60 fps.

The animation update holds a frame's time to between 16 and 100 ms. At 60 fps many frames are a little shorter than 16, and
each one put forward to 16 makes the animations gain; in rage, which halves the game's time, all are, and the animations
run at twice their speed. The lower limit becomes 1 ms, as the PC version's fix has it
(FramerateVigilante in Scarface.FusionFix). Only a single, certain match is changed.

info.txt gets the instructions of the few places that count frames or measure their time, to correct the rest by."""
import re, struct, sys

# from the decompilation's call graph: the rage meter's update and what it calls, and the mortar shell's
PLACES = {"rage": (0x177100, 0x178000), "mortar": (0x1EC980, 0x1ED200),
          # how far objects, and trees and other instanced models, are drawn
          "zones": (0x56090, 0x56200), "elements": (0x58790, 0x59000), "trees": (0x53AA0, 0x54800), "trees made": (0x4BEB0, 0x4BFF0), "trees set": (0x49690, 0x49900)}


class Image:
    def __init__(self, data):
        self.data = bytearray(data)
        base, = struct.unpack_from("<I", data, 0x104)
        n, at = struct.unpack_from("<II", data, 0x11C)
        self.sections = []
        for i in range(n):
            flags, va, _size, raw, length, name = struct.unpack_from("<6I", data, at - base + i * 56)
            name = data[name - base:name - base + 16].split(b"\0")[0].decode("latin-1")
            self.sections.append((name, va, raw, length, bool(flags & 4)))

    def body(self, section):
        return bytes(self.data[section[2]:section[2] + section[3]])

    def floats(self, value):
        """addresses of a float in the data"""
        want, out = struct.pack("<f", value), set()
        for s in self.sections:
            if s[0] in (".rdata", ".data"):
                b = self.body(s)
                out |= {s[1] + i for i in range(0, len(b) - 3, 4) if b[i:i + 4] == want}
        return out

    def read(self, lo, hi):
        for s in self.sections:
            if s[1] <= lo and hi <= s[1] + s[3]:
                return self.body(s)[lo - s[1]:hi - s[1]]
        return b""


def limits(image, text, low, high, near=64):
    """[(offset in the code of the address of low, used as a limit)], and every place that names both"""
    code = image.body(text)
    lows, highs = image.floats(low), image.floats(high)

    def uses(addresses):
        return sorted(m for a in addresses for m in find(code, struct.pack("<I", a)))
    a, b = uses(lows), uses(highs)
    both = [i for i in a if any(abs(i - j) <= near for j in b)]
    # push &high .. push &low, push the value's address, call
    pushed = [i for i in both if code[i - 1] == 0x68 and any(0 < i - j <= near and code[j - 1] == 0x68 for j in b)
              and re.match(rb"[\x50-\x57]", code[i + 4:i + 5]) and b"\xe8" in code[i + 5:i + 16]]
    # the Xbox's own way: movss xmm, [low], with no other place that names the two
    loaded = [i for i in both if len(both) == 1 and code[i - 4:i - 1] == b"\xf3\x0f\x10"]
    return pushed or loaded, both


def find(data, what):
    at = data.find(what)
    while at >= 0:
        yield at
        at = data.find(what, at + 1)


def main(src, out, info):
    image = Image(open(src, "rb").read())
    text = next(s for s in image.sections if s[0] == ".text")
    code = image.body(text)
    pushed, both = limits(image, text, 16.0, 100.0)
    ones = sorted(a for a in image.floats(1.0) if any(code[i - 2] in (0xD8, 0xD9) for i in find(code, struct.pack("<I", a))))
    if len(pushed) == 1 and ones:
        struct.pack_into("<I", image.data, text[2] + pushed[0], ones[0])
        print(f"60 fps: the animations' shortest frame is corrected, at {text[1] + pushed[0]:08X}")
    else:
        print(f"60 fps: the animations' shortest frame was not found for certain ({len(pushed)} of {len(both)} places); left as it is")
    open(out, "wb").write(image.data)

    seconds = limits(image, text, 0.016, 0.1)[1]
    camera = [m.start() for m in re.finditer(rb"\xe8.{4}\x8b\x84\x24.{4}\x8b\x48\x0c\x89\x4c\x24", code, re.S)]
    spots = {"limit": both[:12], "seconds": seconds[:6], "clock": list(find(code, b"\x0f\x31"))[:12], "camera": camera[:6]}
    with open(info, "w") as f:
        print("limits", [f"{text[1] + i:08X}" for i in pushed], "of", len(both), "one", [f"{a:08X}" for a in ones[:2]], file=f)
        for name, (lo, hi) in PLACES.items():
            print(name, f"{lo:08X}", image.read(lo, hi).hex(), file=f)
        for name, at in spots.items():
            for i in at:
                lo = max(i - 160, 0)
                print(name, f"{text[1] + i:08X}", f"{text[1] + lo:08X}", code[lo:i + 160].hex(), file=f)


if __name__ == "__main__":
    main(*sys.argv[1:4])
