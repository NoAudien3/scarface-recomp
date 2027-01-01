#!/usr/bin/env python3
"""hd_pack.py [out folder]: ps5/hd/make_pack.py on a made-up disc of made-up textures, without its upscaler"""
import contextlib, io, shutil, struct, sys
from pathlib import Path

import numpy as np
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "hd"))
import make_pack as M

out = Path(sys.argv[1] if len(sys.argv) > 1 else "out/tests/pack")
shutil.rmtree(out / "textures", ignore_errors=True)
out.mkdir(parents=True, exist_ok=True)
# keys and swizzling against values gpu::Hash and DecodeLevel gave
noise = lambda n: bytes((i * i * 7 + i * 13 >> 3) & 255 for i in range(n))
assert [M.texture_key(0x0C, 4, 4, noise(n)) for n in (8, 16, 24, 5, 100)] == [0xf8ef9b7d0e800b93, 0x199a4f1403880c25, 0x2694f4bca1600677, 0x9eb39dd1416840e4, 0x92e845917714edd7]
assert M.swizzle(np.arange(32), 8, 4).tolist() == [0, 1, 8, 9, 2, 3, 10, 11, 16, 17, 24, 25, 18, 19, 26, 27,
                                                   4, 5, 12, 13, 6, 7, 14, 15, 20, 21, 28, 29, 22, 23, 30, 31]


def chunk(cid, own, children=b""):
    return struct.pack("<III", cid, 12 + len(own), 12 + len(own) + len(children)) + own + children


def text(s):
    b = s.encode() + b"\0"
    return bytes([len(b)]) + b


def p3d(pictures, font=()):
    body = chunk(0x22000, text("hud") + bytes(24), p3d(font)[12:]) if font else b""
    for name, w, h, data in pictures:
        image = chunk(0x19001, text(name) + struct.pack("<7I", 14000, w, h, 32, 0, 1, 8), chunk(0x19002, struct.pack("<I", len(data)) + data))
        body += chunk(0x19000, text(name) + struct.pack("<4I", 14000, w, h, 32), image)
    return b"P3D\xff" + struct.pack("<II", 12, 12 + len(body)) + body


def art(w, h, seed, disc=False):
    y, x = np.mgrid[0:h, 0:w]
    a = np.zeros((h, w, 4), np.uint8)
    a[..., 0], a[..., 1], a[..., 2] = x * 255 // w, y * 255 // h, (np.sin((x / w + y / h) * 9 + seed) * 100 + 128)
    a[..., 3] = ((x - w / 2) ** 2 + (y - h / 2) ** 2 < (w * 0.31) ** 2) * 255 if disc else 255
    return Image.fromarray(a)


def dds(im, fmt):
    b = io.BytesIO()
    (im if fmt else im.convert("RGBA")).save(b, "DDS", **({"pixel_format": fmt} if fmt else {}))
    return b.getvalue()


def iso(files, path):
    """an Xbox disc with these files in its root"""
    table, at, data = b"", 40, b""
    for i, (name, body) in enumerate(files):
        size = (14 + len(name) + 3) & ~3
        right = (len(table) + size) // 4 if i + 1 < len(files) else 0
        table += (struct.pack("<HHIIBB", 0, right, at, len(body), 0x80, len(name)) + name.encode()).ljust(size, b"\xff")
        data += body + bytes(-len(body) % 2048)
        at += (len(body) + 2047) // 2048
    volume = bytearray(2048)
    volume[:28] = b"MICROSOFT*XBOX*MEDIA" + struct.pack("<II", 39, len(table))
    volume[0x7EC:] = b"MICROSOFT*XBOX*MEDIA"
    path.write_bytes(bytes(32 * 2048) + volume + bytes(6 * 2048) + table.ljust(2048, b"\xff") + data)


ga, media = M.explorer()
import rcf
buttons = [(n, 32, 32, dds(art(32, 32, i, True), "DXT3")) for i, n in enumerate(["Ps2_ex.tga", "Ps2_circle.tga", "Ps2_square.tga", "Ps2_trangle.tga",
           "Ps2_start.tga", "Ps2_select.tga", "Ps2_L1.tga", "Ps2_L2.tga", "Ps2_L3.tga", "Ps2_R1.tga", "Ps2_R2.tga", "Ps2_R3.tga", "Ps2_dpad.tga"])]
# a prompt font: a letter page, copies of two buttons (one stored the other way up) and an icon nobody knows
face = lambda kind: M.turned(M.draw_button(kind, 128)).resize((32, 32), Image.LANCZOS)
faces = [(n, 32, 32, dds(face(k), "DXT3")) for n, k in (("Ps2_x.tga", "cross"), ("Ps2_triangle.tga", "triangle"), ("Ps2_l1.png", "L2"))]
faces.append(("tutorial_analog_controller_R.tga", 128, 128, dds(M.turned(M.draw_button("pad RS", 256)).resize((128, 128), Image.LANCZOS), "DXT3")))
font = [("page_0", 128, 64, dds(art(128, 64, 50, True), "DXT3")), ("page_1", 32, 32, dds(face("triangle"), "DXT5")),
        ("page_2", 32, 32, dds(M.turned(face("triangle")), "DXT5")), ("page_3", 32, 32, dds(art(32, 32, 77, True).rotate(90), "DXT5"))]
wall, leaf, sign = art(64, 64, 20), art(64, 32, 30, True), art(128, 64, 40)
# a title: letters in one colour, their shape in the alpha, much the same upside down
def title(k):
    im = Image.new("RGBA", (128 * k, 64 * k), (200, 20, 40, 0))
    d = M.ImageDraw.Draw(im)
    for x in range(8, 120, 16):
        d.rectangle([x * k, 16 * k, (x + 9) * k, 48 * k - 1], fill=(200, 20, 40, 255))
        d.rectangle([(x + 3) * k, 18 * k, (x + 6) * k, 26 * k], fill=(200, 20, 40, 0))
    return im


world = [("title.tga", 128, 64, dds(M.turned(title(1)), "DXT5")), ("floor.tga", 64, 64, dds(M.turned(art(64, 64, 33)), "DXT1")), ("wall.tga", 64, 64, dds(wall, "DXT1")), ("leaf.tga", 64, 32, dds(leaf, "DXT5")), ("sign.tga", 128, 64, dds(sign, None))]
iso([("cement.rcf", rcf.build_rcf([("art/hud.p3d", p3d(buttons + faces, font)), ("art/town.p3d", p3d(world + buttons[:1]))])), ("default.xbe", b"XBEH")], out / "game.iso")

# an HD mod: a bigger wall in the PC's lighter tones, and other art under the sign's name
mod = out / "mod"
mod.mkdir(exist_ok=True)
light = art(256, 256, 20).point(lambda v: round(255 * (v / 255) ** (1 / 1.33)))
png = lambda im: (lambda b: (im.save(b, "PNG"), b.getvalue())[1])(io.BytesIO())
see_through = lambda im: (im.putalpha(9), im)[1]  # another use of the alpha
(mod / "town.p3d").write_bytes(p3d([("wall.tga", 256, 256, png(light)), ("sign.tga", 256, 128, png(art(256, 128, 40).transpose(Image.FLIP_LEFT_RIGHT))),
                                   ("title.tga", 512, 256, png(title(4))), ("floor.tga", 256, 256, png(see_through(art(256, 256, 33).point(lambda v: round(255 * (v / 255) ** (1 / 1.33))))))]))

found, fonts = M.read_disc(out / "game.iso", ga, media)
# the same disc as a whole dump: a DVD-video partition first
with open(out / "whole.iso", "wb") as f:
    f.seek(16 * 2048), f.write(b"\x01CD001\x01")
    f.seek(0x18300000), f.write((out / "game.iso").read_bytes())
assert M.read_disc(out / "whole.iso", ga, media)[0].keys() == found.keys(), "a whole disc dump reads the same"
(out / "whole.iso").unlink()
by_name = {v[0]: k for k, v in found.items()}
assert len(found) == 27, len(found)  # the uncompressed one both with and without alpha
assert {found[k][0] for k in fonts} == {"page_1", "page_2", "page_3"}
M.KNOWN = {by_name["Ps2_ex.tga"]: "cross"}
real = M.upscale


def upscale(todo, pool, cap, gpu):  # the pictures the program would be given, enlarged plainly
    for key, body, path in todo:
        M.prepare((body, out / "in.png"))
        im = Image.open(out / "in.png")
        im.resize((im.width * 4, im.height * 4), Image.BICUBIC).save(out / "up.png")
        assert M.finish((body, out / "up.png", cap, path))


M.upscale = upscale
stale = out / "textures/replacement/upscaled" / f"32x32_{by_name['page_1']:016x}_page-1.dds"  # from before it was known
stale.parent.mkdir(parents=True, exist_ok=True)
stale.write_bytes(b"old")
sys.argv = ["make_pack.py", str(out / "game.iso"), "--pictures", str(mod), "--out", str(out / "textures")]
for bad, says in ((out / "nowhere", "There is no folder"), (out / "zipped", "Extract mod.zip first")):  # before anything is made
    if "zip" in says:
        bad.mkdir(exist_ok=True), (bad / "mod.zip").write_bytes(b"PK")
    try:
        M.check_folder(str(bad))
        raise AssertionError(bad)
    except SystemExit as e:
        assert says in str(e), e
said = io.StringIO()
with contextlib.redirect_stdout(said):
    M.main()
print(said.getvalue())
assert "USED: 3    left out: 0 no bigger than the disc's, 2 that look different" in said.getvalue(), "what became of the mod"
assert (out / "from_mod.png").exists() and (out / "mod_looks_different.png").exists()
pack = {int(p.stem.split("_")[1], 16): p for p in (out / "textures").rglob("*.dds")}
assert len(pack) == 27 and not stale.exists(), len(pack)
# buttons are drawn in the order the old art was stored in: this disc's begin with the bottom row, page_2 does not
for name, want in (("Ps2_triangle.tga", True), ("page_1", True), ("page_2", False), ("Ps2_l1.png", True), ("tutorial_analog_controller_R.tga", True)):
    p = pack[by_name[name]]
    assert p.parent.name == "buttons", (name, p)
    got = Image.open(p).convert("RGBA")
    kind = "pad RS" if "tutorial" in name else "L2" if "l1" in name else "triangle"
    fresh = M.draw_button(kind, 512).resize(got.size, Image.LANCZOS)
    down, up = M.closeness(got, M.turned(fresh)), M.closeness(got, fresh)
    print(f"  {name}: {'bottom' if down < up else 'top'} row first, {min(down, up):.1f} against {max(down, up):.1f}")
    assert (down < up) == want
assert pack[by_name["page_3"]].parent.name == "upscaled"


def compare(name, want, folder, limit):
    p = pack[by_name[name]]
    got = Image.open(p)
    d = np.asarray(got.convert("RGBA"), float) - np.asarray(want.resize(got.size, Image.BICUBIC), float)
    seen = np.asarray(got.convert("RGBA"))[..., 3] > 250
    err = np.abs(d[..., :3][seen]).mean()
    print(f"  {name}: {got.size} from {p.parent.name}, off by {err:.1f}")
    assert p.parent.name == folder and err < limit


compare("wall.tga", wall, "pictures", 6)
compare("floor.tga", M.turned(art(64, 64, 33)), "pictures", 6)
assert Image.open(pack[by_name["floor.tga"]]).convert("RGBA").getchannel("A").getextrema() == (255, 255), "the floor is solid"
a = [np.asarray(im.resize((128, 64), Image.BOX).getchannel("A"), float) for im in (Image.open(pack[by_name["title.tga"]]).convert("RGBA"), M.turned(title(1)), title(1))]
assert pack[by_name["title.tga"]].parent.name == "pictures"
print("  title.tga: off by %.1f, upside down by %.1f" % (np.abs(a[0] - a[1]).mean(), np.abs(a[0] - a[2]).mean()))
assert np.abs(a[0] - a[1]).mean() * 2 < np.abs(a[0] - a[2]).mean(), "the title is the disc's way up"
compare("leaf.tga", leaf, "upscaled", 8)
compare("sign.tga", sign, "upscaled", 6)
one = (out / "textures.pack").read_bytes()
count, = struct.unpack_from("<Q", one, 8)
assert one[:8] == b"SCTXPK1\n" and count == len(pack)
for i in range(count):
    key, at, size = struct.unpack_from("<3Q", one, 16 + 24 * i)
    assert one[at:at + size] == pack[key].read_bytes(), key
print("texture pack test passed")
