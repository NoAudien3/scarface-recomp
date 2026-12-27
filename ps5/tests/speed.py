#!/usr/bin/env python3
"""ps5/speed.py on a made up program: one certain place is changed, anything less is left alone"""
import contextlib, io, struct, sys, tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import speed

BASE, TEXT, DATA = 0x10000, 0x11000, 0x400000
u32 = lambda *v: struct.pack(f"<{len(v)}I", *v)
SIXTEEN, HUNDRED, ONE = DATA + 0x10, DATA + 0x20, DATA + 0x30


def program(calls, inline=0, loaded=0):
    code = b"\xd9\x05" + u32(ONE) + b"\xcc" * 200
    for _ in range(calls):
        code += b"\x68" + u32(HUNDRED) + b"\x68" + u32(SIXTEEN) + b"\x52\x89\x4c\x24\x10\xe8" + u32(5) + b"\xcc" * 200
    for _ in range(inline):
        code += b"\xd8\x1d" + u32(SIXTEEN) + b"\xd8\x1d" + u32(HUNDRED) + b"\xcc" * 200
    for _ in range(loaded):  # as the game has it
        code += b"\xf3\x0f\x10\x15" + u32(SIXTEEN) + b"\x0f\x2f\xc2\xf3\x0f\x10\x0d" + u32(HUNDRED) + b"\xcc" * 200
    code = code.ljust(0x1000, b"\xcc")
    data = bytearray(0x1000)
    for at, v in ((SIXTEEN, 16.0), (HUNDRED, 100.0), (ONE, 1.0)):
        struct.pack_into("<f", data, at - DATA, v)
    head = bytearray(0x1000)
    head[:4] = b"XBEH"
    struct.pack_into("<I", head, 0x104, BASE)
    struct.pack_into("<II", head, 0x11C, 2, BASE + 0x400)
    head[0x400:0x418] = u32(4, TEXT, 0x1000, 0x1000, 0x1000, BASE + 0x500)
    head[0x438:0x450] = u32(0, DATA, 0x1000, 0x2000, 0x1000, BASE + 0x510)
    head[0x500:0x506], head[0x510:0x517] = b".text\0", b".rdata\0"
    return bytes(head + code + data)


with tempfile.TemporaryDirectory() as d:
    for calls, inline, loaded, want in ((1, 0, 0, True), (1, 2, 0, True), (2, 0, 0, False), (0, 1, 0, False), (0, 0, 0, False), (0, 0, 1, True), (0, 0, 2, False)):
        src, out = program(calls, inline, loaded), Path(d) / "out.xbe"
        (Path(d) / "in.xbe").write_bytes(src)
        with contextlib.redirect_stdout(io.StringIO()):
            speed.main(Path(d) / "in.xbe", out, Path(d) / "info.txt")
        got = out.read_bytes()
        changed = [i for i in range(0, len(src)) if src[i] != got[i]]
        assert bool(changed) == want, (calls, inline, changed)
        if want:
            at = src.index((b"\x15" if loaded else b"\x68") + u32(SIXTEEN)) + 1
            assert got[at:at + 4] == u32(ONE) and got[:at] + got[at + 4:] == src[:at] + src[at + 4:]
print("speed tests passed")
