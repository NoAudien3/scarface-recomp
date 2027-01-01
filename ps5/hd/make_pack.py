#!/usr/bin/env python3
"""
Makes a texture pack from the player's own Xbox disc image: the PlayStation's buttons in place of the Xbox's, and
sharper copies of the game's textures. The pack stays yours: it is made from the game's art, don't pass it on.

    ps5/hd/make_pack.py GAME.iso --buttons-only      the buttons alone, a minute or two
    ps5/hd/make_pack.py GAME.iso                     buttons, and every texture upscaled four times by Real-ESRGAN
    ps5/hd/make_pack.py GAME.iso --pictures FOLDER   pictures of the same names from FOLDER (an HD mod for the PC game,
                                                     as .p3d, .rcf, .png or .dds files) first, the rest upscaled

It can be stopped and started again: what is done stays done. Out: out/hd/textures.pack, to copy to /data/scarface
on the console; the same pictures as files are in out/hd/textures (--out). Needs python3-pil and python3-numpy; fetches Real-ESRGAN and the Scarface
File Explorer, which reads the disc.
"""
import argparse, functools, hashlib, io, os, re, shutil, struct, subprocess, sys, urllib.request, zipfile
from collections import Counter
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

try:
    import numpy as np
    from PIL import Image, ImageDraw, ImageFilter, ImageFont
except ImportError:
    sys.exit("This needs two packages. Run:  sudo apt install -y python3-pil python3-numpy")

ROOT = Path(__file__).resolve().parents[2]
EXPLORER = "https://github.com/scarface-decomp/scarface-file-explorer.git", "2611c09"
ESRGAN = "https://github.com/xinntao/Real-ESRGAN/releases/download/v0.2.5.0/realesrgan-ncnn-vulkan-20220424-"
ESRGAN_SHA = {"windows": "abc02804e17982a3be33675e4d471e91ea374e65b70167abc09e31acb412802d",
              "ubuntu": "e5aa6eb131234b87c0c51f82b89390f5e3e642b7b70f2b9bbe95b6a285a40c96"}
SCALE, PAD, BATCH = 4, 8, 60
XBOX_MARK, PARTITIONS = b"MICROSOFT*XBOX*MEDIA", (0, 0x18300000, 0x0FD90000, 0x02080000)
# the prompts whose keys the project has already recorded (kControllerGlyphs in texturedumper.cpp), each with a second copy
# that menus use: they show that the keys made here are the renderer's, and which button a texture is whatever its name
KNOWN = {0xe22ce6b0a773a3e7: "cross", 0xef5d3ac3a2813e63: "cross", 0x0d967a1d1c291077: "circle", 0xe8f14553424c85f6: "circle",
         0xacf5eb7e815d9a43: "square", 0x53fab62a25c59d2d: "square", 0x8a1d640478d14d3d: "triangle",
         0xe55b7efd18d9fa2b: "triangle", 0xa751c7df49c9e91a: "options", 0xc76133703868d0e0: "options",
         0x6a935ef58534aa9c: "pad R1", 0xc61ef1e2a4605f16: "pad L1", 0x5e41bde99c04d051: "pad RS", 0x322677a36bb6d2e3: "same"}
FONT = 0x22000  # a font's chunk in a .p3d file

# ---- names: gpu::Hash in sdk/runtime/gpu/shaders.cpp and texturedumper::Key

M64 = (1 << 64) - 1
K0, K1 = 0x9E3779B97F4A7C15, 0xE7037ED1A0B428DB


def hash64(data, h=1469598103934665603):
    def mix(a, b):
        r = a * b
        return (r ^ r >> 64) & M64
    n, seed = len(data), h ^ K0
    whole = n // 16
    words = struct.unpack_from(f"<{whole * 2}Q", data)
    for i in range(0, whole * 2, 2):
        r = (words[i] ^ K1) * (words[i + 1] ^ seed)
        seed = (r ^ r >> 64) & M64
    r = n - whole * 16
    if r >= 8:
        seed = mix(struct.unpack_from("<Q", data, whole * 16)[0] ^ K1, struct.unpack_from("<Q", data, n - 8)[0] ^ seed ^ r)
    elif r:
        seed = mix(int.from_bytes(data[whole * 16:], "little") ^ K1, seed ^ r)
    return mix(seed ^ K0, n ^ K1)


def texture_key(fmt, w, h, level0):
    return hash64(level0, hash64(struct.pack("<3I", fmt, w, h))) or 1


def swizzle(px, w, h):
    """rows of texels in the console's order: the bits of x and y in turn, x first, then what the longer side has left"""
    x, y = np.arange(w, dtype=np.uint32), np.arange(h, dtype=np.uint32)
    ox, oy, bit, out = np.zeros_like(x), np.zeros_like(y), 0, 0
    while (1 << bit) < max(w, h):
        for side, src, dst in ((w, x, ox), (h, y, oy)):
            if (1 << bit) < side:
                dst |= (src >> bit & 1) << out
                out += 1
        bit += 1
    res = np.empty_like(px.reshape(-1))
    res[(oy[:, None] + ox[None, :]).reshape(-1)] = px.reshape(-1)
    return res


def console_textures(dds):
    """a DDS file's size and [(format, level 0 as the console has it)]; none when the renderer
    would not look it up"""
    if dds[:4] != b"DDS " or len(dds) < 128:
        return 0, 0, []
    h, w = struct.unpack_from("<II", dds, 12)
    flags, four, bits, red = struct.unpack_from("<I4sII", dds, 80)
    caps2, = struct.unpack_from("<I", dds, 112)
    if caps2 or not (w and h) or w & w - 1 or h & h - 1:  # cube maps, volumes, linear textures
        return w, h, []
    body = dds[128:]
    if flags & 4:
        fmt = {b"DXT1": 0x0C, b"DXT2": 0x0E, b"DXT3": 0x0E, b"DXT4": 0x0F, b"DXT5": 0x0F}.get(four)
        size = max(w // 4, 1) * max(h // 4, 1) * (8 if fmt == 0x0C else 16)
        return w, h, [(fmt, body[:size])] if fmt and len(body) >= size else []
    step = bits // 8
    if step not in (2, 4) or len(body) < w * h * step:
        return w, h, []
    level = swizzle(np.frombuffer(body, dtype=f"<u{step}", count=w * h), w, h).tobytes()
    if step == 4:
        return w, h, [(6, level), (7, level)] if red == 0xFF0000 else []
    fmts = {0xF800: [5], 0x7C00: [2, 3], 0x0F00: [4]}.get(red, [])
    return w, h, [(f, level) for f in fmts]


# ---- the disc

def explorer():
    d = ROOT / "out/deps/scarface-file-explorer"
    if not (d / "portal/tools/game_assets.py").exists():
        shutil.rmtree(d, ignore_errors=True)
        subprocess.run(["git", "-c", "advice.detachedHead=false", "clone", "-q", EXPLORER[0], str(d)], check=True)
        subprocess.run(["git", "-C", str(d), "checkout", "-q", EXPLORER[1]], check=True)
    sys.path.insert(0, str(d / "portal/tools"))
    import game_assets, media
    return game_assets, media


class Textures:
    """every picture in the .p3d files it is given, once"""

    def __init__(self, media):
        self.media, self.seen, self.found, self.odd = media, {}, {}, 0
        self.places = {}  # {key: {(file, name, which of that name in it)}}
        self.fonts = set()  # keys of the small pictures in fonts: a font holds each button as a picture of its own

    def font_parts(self, data):
        if data[:4] != b"P3D\xff":
            return []
        parts, stack = [], [(12, len(data))]
        while stack:
            for cid, at, head, total in self.media._chunks(data, *stack.pop()):
                if cid == FONT:
                    parts.append((at, at + total))
                elif head < total:
                    stack.append((at + head, at + total))
        return parts

    def p3d(self, data, path=""):
        fonts, nth = self.font_parts(data), Counter()
        for t in self.media.textures(data):
            body = data[t.offset:t.offset + t.size]
            in_font = any(a <= t.offset < b for a, b in fonts)
            names = {n for n in (t.texture, t.name) if n}
            sha = hashlib.sha1(body).digest(), in_font, *sorted(names)
            place = path, plain(t.texture or t.name), nth[plain(t.texture or t.name)]
            nth[place[1]] += 1
            if t.kind != "dds":
                continue
            if sha in self.seen:
                for key in self.seen[sha]:
                    self.places[key].add(place)
                continue
            self.seen[sha] = []
            w, h, forms = console_textures(body)
            self.odd += not forms
            for fmt, level in forms:
                key = texture_key(fmt, w, h, level)
                self.found.setdefault(key, (t.texture or t.name or "texture", w, h, body, set()))[4].update(names)
                self.seen[sha].append(key)
                self.places.setdefault(key, set()).add(place)
                if in_font and max(w, h) <= 64:
                    self.fonts.add(key)


def short(path):
    """a file's path in the game, whatever archive it is in"""
    parts = path.lower().replace("\\", "/").split("/")
    return "/".join(parts[parts.index("frontend"):] if "frontend" in parts else parts[-2:])


WORDS = "platform_textbible_e.p3d"  # the lines that name buttons: the only text that differs between the two consoles


def read_disc(iso, ga, media):
    """its textures (Textures.found), the keys of those in fonts, where each is, and the file of WORDS"""
    found, lines = Textures(media), []

    class Want(ga.Sink):
        files = 0

        def file(self, path, size, chunks):
            if path.lower().endswith(".p3d"):
                data = b"".join(chunks)
                Want.files += 1
                found.p3d(data, short(path))
                if path.lower().endswith(WORDS):
                    lines.append(data)
            return hashlib.sha1(path.encode()).hexdigest()

        def same(self, path, size, sha):
            pass

    # a whole disc's dump begins with a DVD-video partition: the game's is found by its own mark, as the runtime does
    with open(iso, "rb") as f:
        marks = [f.seek(base + 0x10000) and f.read(20) for base in PARTITIONS]
    size = os.path.getsize(iso)
    if XBOX_MARK not in marks:
        sys.exit(f"{iso} is not an Xbox disc image ({size / 1e6:,.0f} MB)")
    src = ga.Source("xbox", Path(iso), "disc", "", size, "xdvdfs")
    last = [-1]

    def progress(pos):
        pct = 100 * pos // max(src.size, 1)
        if pct != last[0]:
            last[0] = pct
            print(f"\r  reading the disc: {pct}%", end="", flush=True)
    ga.read_disc(src, Want(), progress, lambda: False)
    print(f"\r  read {Want.files:,} model files: {len(found.found):,} different textures"
          + (f", {found.odd:,} in forms the renderer leaves alone" if found.odd else ""))
    return found.found, found.fonts, found.places, lines[0] if lines else b""


# ---- the PS2's disc

def disc_kind(path):
    """"xbox", "ps2" or "": whose disc image a file is"""
    with open(path, "rb") as f:
        if any(f.seek(base + 0x10000) and f.read(20) == XBOX_MARK for base in PARTITIONS):
            return "xbox"
        f.seek(16 * 2048)
        head = f.read(40)
    return "ps2" if head[1:6] == b"CD001" and b"PLAYSTATION" in head[8:40].upper() else ""


class Ps2:
    """the pictures of the PS2's disc that stand where the Xbox's do or are named as buttons, and its words"""

    def __init__(self, path, ga, media, places, names):
        self.media, self.at, self.names, self.kinds, self.words, self.files = media, {}, {}, {}, b"", 0
        self.art = functools.lru_cache(maxsize=512)(self.art)
        ps2 = self

        class Want(ga.Sink):
            def file(self, path, size, chunks):
                if path.lower().endswith(".p3d"):
                    ps2.p3d(b"".join(chunks), path, places, names)
                return hashlib.sha1(path.encode()).hexdigest()

            def same(self, *a):
                pass
        if Path(path).is_dir():
            for f in sorted(p for p in Path(path).rglob("*") if p.is_file()):
                if f.suffix.lower() == ".p3d":
                    self.p3d(f.read_bytes(), str(f), places, names)
                elif f.suffix.lower() == ".rcf":
                    with open(f, "rb") as r:
                        ga._rcf_file(f.name, r, 0, Want(), lambda: False, print)
        else:
            ga.read_disc(ga.Source("ps2", Path(path), "disc", "", os.path.getsize(path), "iso"), Want(), lambda at: None, lambda: False)

    def p3d(self, data, path, places, names):
        self.files += 1
        if path.lower().endswith(WORDS):
            self.words = data
        nth, file = Counter(), short(path)
        for t in self.media.textures(data):
            name = plain(t.texture or t.name)
            place = file, name, nth[name]
            nth[name] += 1
            kind = button_for(name) or button_for(plain(t.name))
            if t.kind == "unknown" or not (place in places or name in names or kind):
                continue
            body = data[t.offset:t.offset + t.size]
            self.at[place] = body
            self.names.setdefault(name, body)
            if kind:
                self.kinds.setdefault(kind, body)

    def art(self, body):
        return ps2_picture(body, self.media)

    def trusted(self, pages):
        """the font files whose pictures stand in the same order as the Xbox's: the face buttons, which can be told by
        looking, are where they should be. pages: [(places, kind)]"""
        looks = {k: trim(self.art(self.kinds[k]) if k in self.kinds else draw_button(k, 64)) for k in SHAPES}
        right, all_ = Counter(), Counter()
        for where, kind in pages:
            for place in where & self.at.keys() if kind in SHAPES else ():
                im = trim(self.art(self.at[place]))
                all_[place[0]] += 1
                right[place[0]] += min(looks, key=lambda k: min(closeness(im, looks[k]), closeness(turned(im), looks[k]))) == kind
        return {f for f in all_ if right[f] * 2 > all_[f]}

    def upright(self, im, kind, down):
        """a font may hold a button upside down. down: the Xbox's begins with its bottom row, as pictures should"""
        look = trim(self.art(self.kinds[kind]) if kind in self.kinds else draw_button(kind, 64))
        a, b = (im, turned(im)) if down else (turned(im), im)  # most likely the same in both
        return b if closeness(trim(b), look) * 1.5 < closeness(trim(a), look) else a

    def button(self, kind, where, names, fonts, down):
        """(its picture, the right way up, and whether it fills the same frame as the Xbox's) or None"""
        for place in sorted(where & self.at.keys()):
            if button_for(place[1]) == kind or place[0] in fonts or "font" not in place[0]:
                art = self.art(self.at[place])
                return self.upright(art, kind, down) if place[0] in fonts else art, True
        for name in sorted(map(plain, names)):
            if name in self.names and button_for(name) == kind:
                return self.art(self.names[name]), True
        return (self.art(self.kinds[kind]), False) if kind in self.kinds else None


def ps2_picture(body, media):
    """the right way up"""
    if body[:4] == b"P3DI":
        w, h, rgba = media.decode_p3di(body)
        return Image.frombytes("RGBA", (w, h), rgba)
    im = picture(body)
    return turned(im) if body[:4] == b"DDS " else im


def trim(im):
    return im.crop(im.getchannel("A").point(lambda a: 255 if a > 40 else 0).getbbox() or (0, 0, *im.size))


def ps2_button(old, kind, down, art, framed):
    """the PS2's picture of a button in the place of the Xbox's"""
    scale = max(1, min(8, 256 // max(old.size)))
    w, h = old.width * scale, old.height * scale
    up = turned(old) if down else old
    im = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    if kind[:3] == "pad" and kind[4:] in STICKS and (a := red_spot(up)) and (b := red_spot(art)):
        # the stick where it was, for the arrows the game draws around it, and the rest as large as that leaves room for
        box = art.getchannel("A").getbbox()
        part = art.crop(box)
        at, spot = [v * scale for v in a], (b[0] - box[0], b[1] - box[1])
        size = min(scale * old.width / art.width, *(room / need for room, need in (
            (at[0], spot[0]), (at[1], spot[1]), (w - at[0], part.width - spot[0]), (h - at[1], part.height - spot[1])) if need > 0))
        part = part.resize((max(round(part.width * size), 1), max(round(part.height * size), 1)), Image.LANCZOS)
        im.paste(part, (round(at[0] - spot[0] * size), round(at[1] - spot[1] * size)))
    elif framed:
        im = art.resize((w, h), Image.LANCZOS)
    else:  # another picture of the same button: no bigger than the old one, in its middle
        seen = up.getchannel("A").point(lambda a: 255 if a > 40 else 0).getbbox() or (0, 0, *old.size)
        side = max(seen[2] - seen[0], seen[3] - seen[1]) * scale
        if kind in ("L2", "R2"):
            side = max(side, round(min(w, h) * 0.85))
        part = trim(art)
        size = side / max(part.size)
        part = part.resize((max(round(part.width * size), 1), max(round(part.height * size), 1)), Image.LANCZOS)
        x, y = (seen[0] + seen[2]) * scale // 2 - part.width // 2, (seen[1] + seen[3]) * scale // 2 - part.height // 2
        im.paste(part, (min(max(x, 0), w - part.width), min(max(y, 0), h - part.height)))
    return turned(im) if down else im


CONTROLS = re.compile(r"ps2|xbox|button|dpad|d_pad|trigger|joystick|thumb|analog|controller")


def ps2_other(job):
    """a menu's picture where the PS2's in the same place is another one. True when it was"""
    dds, body, least, path = job
    old = picture(dds)
    try:
        art = ps2_picture(body, explorer()[1])
    except Exception:
        return False
    same = [v for v in alike(turned(old), art) if v is not None]
    if not same or min(same) > least:
        return False
    k = max(1, min(8, max(256, 2 * min(max(old.size), 256)) // max(old.size)))
    write_dds(path, turned(art.resize((old.width * k, old.height * k), Image.LANCZOS)))
    return True


def ps2_words(xbox, ps2, media):
    """{key: line} of the lines that name a control in the PS2's way. What is said of memory cards is not for this console,
    and a line with a picture in it has the Xbox font's number for it"""
    a, b = dict(media.text_bible(xbox)), dict(media.text_bible(ps2))
    plain_text = lambda t: t.isascii() and t.isprintable() and re.search("[A-Za-z]", t) and "[" not in t
    return {k: b[k] for k in sorted(a.keys() & b.keys()) if a[k] != b[k] and plain_text(a[k]) and plain_text(b[k]) and len(b[k]) <= 60
            and not re.search(r"memory|card|console|playstation|xbox|dis[ck]|format|sav|load|slot|\bMB\b|\bKB\b", a[k] + " " + b[k], re.I)}


def picture(dds):
    im = Image.open(io.BytesIO(dds))
    im.load()
    return im.convert("RGBA")


# ---- DDS out

def write_dds(path, im):
    alpha = im.getchannel("A").getextrema()[0] < 255
    four, size = (b"DXT5", 16) if alpha else (b"DXT1", 8)
    w, h = im.size
    body, levels, level = [], 0, im if alpha else im.convert("RGB")
    while True:
        lw, lh = level.size
        px = level
        if lw < 4 or lh < 4 or lw & 3 or lh & 3:
            a = np.asarray(level)
            px = Image.fromarray(np.pad(a, ((0, -lh % 4), (0, -lw % 4), (0, 0)), mode="edge"))
        b = io.BytesIO()
        px.save(b, "DDS", pixel_format=four.decode())
        body.append(b.getvalue()[128:128 + px.width // 4 * (px.height // 4) * size])
        levels += 1
        if lw == lh == 1:
            break
        level = level.resize((max(lw // 2, 1), max(lh // 2, 1)), Image.BOX)
    head = bytearray(128)
    struct.pack_into("<4s7I", head, 0, b"DDS ", 124, 0xA1007, h, w, len(body[0]), 0, levels)
    struct.pack_into("<2I4s", head, 76, 32, 4, four)
    struct.pack_into("<I", head, 108, 0x401008)
    tmp = path.with_suffix(".tmp")
    tmp.write_bytes(bytes(head) + b"".join(body))
    tmp.replace(path)


def one_file(folder, path):
    """every image of the pack in one file, quicker to copy than thousands (ReadOneFile in ps5/texturepack.cpp)"""
    files = {}
    for where in ("upscaled", "pictures", "buttons"):  # the last goes before the others
        for f in sorted((folder / where).glob("*.dds")):
            files[int(f.stem.split("_")[1], 16)] = f
    at, table = 16 + 24 * len(files), []
    for key, f in sorted(files.items()):
        table.append(struct.pack("<3Q", key, at, f.stat().st_size))
        at += f.stat().st_size
    tmp = path.with_suffix(".tmp")
    with open(tmp, "wb") as out:
        out.write(b"SCTXPK1\n" + struct.pack("<Q", len(files)) + b"".join(table))
        for _, f in sorted(files.items()):
            out.write(f.read_bytes())
    tmp.replace(path)
    return len(files), at


# ---- buttons

INK, FACE, RIM = (16, 17, 20, 255), (242, 243, 246, 255), (92, 96, 106, 255)
SHAPES = {"cross": (128, 176, 232, 255), "circle": (236, 92, 84, 255), "square": (232, 142, 196, 255), "triangle": (74, 200, 150, 255)}
# The game's names are the PS2's, and the port has each button where the PS2 does: L1 and R1 are the Xbox's triggers
BUTTONS = {"ex": "cross", "x": "cross", "cross": "cross", "circle": "circle", "square": "square", "trangle": "triangle",
           "triangle": "triangle", "start": "options", "select": "select", "back": "select", "r1": "R1", "l1": "L1", "r2": "R2",
           "l2": "L2", "r3": "R3", "l3": "L3"}
# drawings of the whole controller, with an arrow to one part of it
TUTORIAL = {"tutorial_analog_controller": "pad", "tutorial_analog_controller_r1": "pad R1", "tutorial_analog_controller_l1": "pad L1",
            "tutorial_analog_controller_r2": "pad R2", "tutorial_analog_controller_l2": "pad L2", "tutorial_analog_controller_r": "pad RS",
            "tutorial_analog_controller_l": "pad LS", "pause_menu_icons_controller": "same"}  # this one is a d-pad: any console's
# the prompt font's other buttons have no names or known keys: how each looks as 12 by 12 levels of grey
ICONS = {k: bytes.fromhex(v) for k, v in {
    "L1": "5252525252525252525252525252525252525252525252525252493f453f4040404855515245274456565554545c8c4c"
        "50242c38349b4f38383d894c4d1b343835ab4f38383d894c4c18343835ab6a4d383d894c4f1b293837728566383b874c"
        "5237182d3131313130367f4c52513b1e1d22222222243b4f525252515050505050505052525252525252525252525252",
    "L2": "5252525252525252525252525252525252525252525252525252524f392a313d4f52525252524f263f5c663a2d4f5252"
        "5252394ac08e879f2f39525252522bacdc9987976a2a525252522bbef4ab797e532a525252523985f4c379752d395252"
        "52524f2f7b9d784c274f52525252524f3d49353d4f525252525252525252525252525252525252525252525252525252",
    "L3": "52524c3829262829384c52525249292c404c4e492e2b49524c292c433b39483a57372b4c382637453d30382731532f38"
        "2a2c3c527c3c67752e3a4a2925254374ac4c69b543484e2825224769b96675ba5c404c2629243e66938c7884403b4029"
        "3824215665535c4d43442c384c2822214247483c372c294c524928242422232b2629495252524c3829252529384c5252",
    "R1": "525252525252525252525252525252525252525252525252503a483f3f3f3f3e414c52524c214d50504f4f53727a4c52"
        "4c1633397fb9b95b3e7b66504c163539879aa372394f754d4c163539879ed04b384b744c4c1635395f5c6e533950584f"
        "4c16313333333333384045524f1d1f21212121222a405152525150505050505051525252525252525252525252525252",
    "R2": "5252525252525252525252525252525252525252525252525252524f372726394f52525252524f23121b3527254f5252"
        "52523714212326831a3952525252281823232556372c52525252281a2323232b1c2b5252525237152323231e14395252"
        "52524f281b1e1c18294f52525252524f3b2e2d3d4f525252525252525252525252525252525252525252525252525252",
    "R3": "52524d3a292925293a4d5252524a2a2a404c514b2f2a4a524c292e3f34344739563c2a4c39262f43372c332c31532f39"
        "292a3b7094754e813e394b2a292a4592afc65f9e7a475125292a428b9fbf5ea2823a492a292a417763876b8e4a334229"
        "3926215766535d4d403f2b394c2926204243473d2f2e2a4c524a29262a2b2b2b262a4a5252524d3a292929293a4d5252",
    "stick L": "52524d392b23252c394d5252524a2b2c414d504b2e2b4a524c2b2c433b39483a57362b4d392637453c30382731552f39"
        "2a2b3e4a4a763b31263b4c2c2727455948b6433731485125272540564cb7674530404e232a2543665a84935b3c3b412b"
        "3920285666535a4a44432c394c2924284341493d372c2b4d524a29212525242b262b4a5252524d392a27272a394d5252",
    "stick R": "52524d392a28232c394d5252524a2b2d404c504b2f2a4a524c2b2c433b39483a57382a4c392637453c31382731553039"
        "2a2e3d4a52888241263b4c2c2726445957c8b16e314851232726405659c0bc4d30404d282a273f665e8169613c3b412a"
        "3925215665525a4a44432d394c2a242140414a3d372c2b4c524a2a252727232c262b4a5252524d392a27262a394d5252",
    "dpad u": "52525252504d4e5052525252525251453446544f4751525252513b2c405c9f5b784d515252452748385289414e784652"
        "512d2f3a345794473c514e504e243e443f495148464d4c4e4e23282a2934372f2d30424d512c283728293e3037383450"
        "52451d3b372a443a472c455252513b1d27283e2f273b5152525251452c23242d4551525252525252514e4e5152525252",
    "dpad d": "52525252504d4e50525252525252514536414c564951525252513b2c3c314d507b4d515252452748372d453b4e7b4a52"
        "512c2e3a302e4c363b5056504e223d443e373f4c464d4c4e4e22282d29424a2e2d31414d512c27372a537b37373c3650"
        "52451d3b3b578c42472c455252513b1d2b507e39273b5152525251452c26262d4551525252525252514e4e5152525252",
    "dpad l": "52525252504d4e50525252525252514536414c564951525252513b2c3c314d507b4d515252452748372d453b4e7b4a52"
        "512d3942362e4c363b5056504e267e8c7b4a3f4c464d4c4e4e2650575343372f2d31414d512c2b3b2a293e30373c3650"
        "52451d3b372d443a472c455252513b1d27283d2e273b5152525251452c23232c4551525252525252514e4e5152525252",
    "dpad r": "52525252504d4e505252525252525145363d4e4f4751525252513b2c392f4d517d4d515252452748372d453a517d4752"
        "512d303a302e4544425b51504e2440453e3751908da1574e4e23282d2d33495a5763454d512c27372d2d3f313b3c3750"
        "52451d3d372d453a472c455252513b1d27284030273b5152525251452c23252d4551525252525252514e4e5152525252",
    "dpad lr": "52525252504d4e50525252525252514536414c564951525252513b2e3c314d507d4d515252452648372d453c4e7d4a52"
        "512c3a42362e4848435a57504e277e8c7b4a51958ca0544e4e27505251414957535f484d512b2c382f2b3e33383c3750"
        "52451c3c382f443a472e455252513a1c282a3d2f263b5152525251452b24242b4551525252525252514e4e5152525252",
    "dpad ud": "52525252504d4e5052525252525251453748544f4751525252513b2d3c5fa05a784d51525245274838528c424e784652"
        "512c2e3a345796483c514e504e223d443f495148454d4c4e4e232a2f2a434a2e2d31414d512c28382e517b37373c3650"
        "52451d3b38528c42472d455252513b1d2b507e39273b5152525251452c26262d4551525252525252514e4e5152525252",
    "select": "5252525252515152525252525252524a36302f344a5152525251412f4247393830415152524a29535253767088374a52"
        "5235376570a4b67d6c7835525133408db9718f7d555b2e515133385f91a0946f412c2d5152372a2c2d4485522c213552"
        "52472a29292926231e24495252513e282a2929282c405152525251453435353444515252525252525151515152525252"}.items()}


def button_for(name):
    n = re.sub(r"\.\w{3}$", "", name.lower())
    if n in TUTORIAL:
        return TUTORIAL[n]
    m = re.fullmatch(r"(?:ps2|xbox)[_ ]?(\w+?)(?:_?button)?", n)
    return BUTTONS.get(m.group(1).strip("_")) if m else None


def curve(points, steps=12):
    """a smooth closed line through the points"""
    out, n = [], len(points)
    for i in range(n):
        a, b, c, d = (np.array(points[(i + k) % n], float) for k in (-1, 0, 1, 2))
        for t in np.arange(steps) / steps:
            out.append(tuple(0.5 * (2 * b + (c - a) * t + (2 * a - 5 * b + 4 * c - d) * t * t + (3 * b - a - 3 * c + d) * t ** 3)))
    return out


STICKS = {"LS": (0.36, 0.585), "RS": (0.64, 0.585)}


def draw_pad(mark, n):
    """the PS5's controller in lines, with a red arrow to one part"""
    colour, red = (232, 238, 232, 255), (226, 44, 36, 255)
    im = Image.new("RGBA", (n, n), (*colour[:3], 0))
    d, u = ImageDraw.Draw(im), n / 100
    line = round(1.3 * u)

    def path(points, **k):
        points = [(x * u, y * u) for x, y in points]
        if "fill" in k:
            d.polygon(points, fill=k["fill"])
        d.line(points + points[:2], fill=k.get("ink", colour), width=line, joint="curve")

    def mirrored(points):
        return [(100 - x, y) for x, y in points]

    def ring(x, y, r, fill=None, ink=colour):
        d.ellipse([(x - r) * u, (y - r) * u, (x + r) * u, (y + r) * u], outline=ink, width=line, fill=fill)
    trigger = curve([(15.5, 26), (17, 20.5), (23.5, 18), (30.5, 20), (32, 25)])
    bumper = curve([(16, 31), (18, 28), (25, 26.5), (31, 27), (32, 29.5), (24, 30)])
    for side, turn in (("L", lambda p: p), ("R", mirrored)):
        for part, shape in ((side + "2", trigger), (side + "1", bumper)):
            on = {"fill": red, "ink": red} if mark == part else {}
            path(turn(shape), **on)
    half = [(50, 31.5), (36, 31), (23, 30.5), (14, 35), (8.5, 48), (4.5, 64), (4, 79), (9, 87), (16, 85), (22, 76), (28, 69), (39, 67.5)]
    path(curve(half + [(50, 67.5)] + mirrored(half[1:])[::-1]))
    path([(34, 32), (66, 32), (63.5, 47.5), (36.5, 47.5)])  # the touch pad
    for a, b in ((0, -1), (1, 0), (0, 1), (-1, 0)):  # the d-pad's four keys, each a little house
        path([(21.5 + a * 2 , 45 + b * 2), *[(21.5 + a * k - b * w, 45 + b * k + a * w) for k, w in ((3.6, 1.9), (7, 1.9), (7, -1.9), (3.6, -1.9))]])
        ring(78.5 + a * 5.4, 45 + b * 5.4, 2.8)
    for x, part in ((36, "LS"), (64, "RS")):
        on = mark == part
        ring(x, 58.5, 6.6, ink=red if on else colour)
        ring(x, 58.5, 4.2, fill=red if on else None, ink=red if on else colour)
    for x in (30.5, 69.5):
        d.line([x * u, 34 * u, x * u, 38 * u], fill=colour, width=line)
    ring(50, 57, 1.8)
    # a trigger's arrow comes from above, a bumper's from its side, or it would seem to mean the trigger over it
    if mark in ("L2", "R2"):
        arrow = [(24, 16.5), (19.5, 11), (22.3, 11), (22.3, 4), (25.7, 4), (25.7, 11), (28.5, 11)]
    elif mark in ("L1", "R1"):
        arrow = [(14, 28.5), (8.5, 24), (8.5, 26.8), (1.5, 26.8), (1.5, 30.2), (8.5, 30.2), (8.5, 33)]
    else:
        return im  # a stick is only lit: the tutorial says which way
    d.polygon([(x * u, y * u) for x, y in (arrow if mark[0] == "L" else mirrored(arrow))], fill=red)
    return im


def draw_button(kind, n=512):
    """the PlayStation 2's buttons, as they look on its controller"""
    if kind.startswith("pad"):
        return draw_pad(kind[4:], n)
    im = Image.new("RGBA", (n, n), (*INK[:3], 0))
    d = ImageDraw.Draw(im)
    u = n / 100

    def box(x0, y0, x1, y1):
        return [x0 * u, y0 * u, x1 * u, y1 * u]
    if kind in SHAPES:
        c, w = SHAPES[kind], round(8 * u)
        d.ellipse(box(1, 1, 99, 99), fill=RIM)
        d.ellipse(box(4, 4, 96, 97), fill=(44, 46, 52, 255))
        d.ellipse(box(6, 8, 94, 96), fill=INK)
        if kind == "circle":
            d.ellipse(box(24, 24, 76, 76), outline=c, width=w)
        else:
            lines = {"cross": [((28, 28), (72, 72)), ((72, 28), (28, 72))],
                     "square": [((29, 29), (71, 29)), ((71, 29), (71, 71)), ((71, 71), (29, 71)), ((29, 71), (29, 29))],
                     "triangle": [((50, 20), (77, 66)), ((77, 66), (23, 66)), ((23, 66), (50, 20))]}[kind]
            for a, b in lines:
                d.line([a[0] * u, a[1] * u, b[0] * u, b[1] * u], fill=c, width=w)
                for x, y in (a, b):
                    d.ellipse(box(x - 4, y - 4, x + 4, y + 4), fill=c)
        return im
    if kind.startswith("dpad"):  # the lit keys are the ones to press
        for way, (a, b) in {"u": (0, -1), "r": (1, 0), "d": (0, 1), "l": (-1, 0)}.items():
            for grow, colour in ((0, RIM), (3.5, FACE if way in kind[5:] else (44, 46, 52, 255))):
                d.polygon([((50 + a * k - b * w) * u, (50 + b * k + a * w) * u) for k, w in
                           ((5 + grow * 1.4, 0), (19 + grow * 0.4, 14 - grow), (48 - grow, 14 - grow), (48 - grow, grow - 14), (19 + grow * 0.4, grow - 14))], fill=colour)
        return im
    if kind.startswith("stick"):
        for r, colour in ((49, RIM), (45, INK), (36, (62, 65, 73, 255)), (31, (34, 36, 41, 255))):
            d.ellipse(box(50 - r, 50 - r, 50 + r, 50 + r), fill=colour)
        d.text((50 * u, 51 * u), kind[-1], font=ImageFont.load_default(46 * u), fill=FACE, anchor="mm", stroke_width=round(1.5 * u), stroke_fill=FACE)
        return im
    if kind in ("select", "options"):  # SELECT is a bar and START an arrow head, with their names over them
        d.text((50 * u, 24 * u), "SELECT" if kind == "select" else "START", font=ImageFont.load_default(25 * u), fill=FACE, anchor="mm",
               stroke_width=round(2.5 * u), stroke_fill=INK)
        if kind == "select":
            d.rounded_rectangle(box(12, 46, 88, 84), radius=6 * u, fill=INK, outline=RIM, width=round(5 * u))
        else:
            for grow, colour in ((0, RIM), (6, INK)):
                d.polygon([(x * u, y * u) for x, y in ((18 + grow, 42 + grow * 1.5), (88 - grow * 2, 69), (18 + grow, 96 - grow * 1.5))], fill=colour)
        return im
    if kind[1] == "3":
        d.ellipse(box(1, 1, 99, 99), fill=INK, outline=RIM, width=round(6 * u))
    elif kind[1] == "2":  # the lower pair, deeper than the upper
        d.rounded_rectangle(box(3, 8, 97, 92), radius=16 * u, fill=INK, outline=RIM, width=round(5 * u))
    else:
        d.rounded_rectangle(box(2, 20, 98, 80), radius=14 * u, fill=INK, outline=RIM, width=round(5 * u))
    d.text((50 * u, 51 * u), kind, font=ImageFont.load_default(46 * u), fill=FACE, anchor="mm", stroke_width=round(1.5 * u), stroke_fill=FACE)
    return im


def small(im, n=16):
    """what is seen of a picture over grey"""
    back = Image.new("RGBA", im.size, (128, 128, 128, 255))
    back.alpha_composite(im)
    return np.asarray(back.convert("RGB").resize((n, n), Image.BOX), dtype=float)


def closeness(a, b):
    """mean difference in colour, 0 to 255"""
    return float(np.abs(small(a) - small(b)).mean())


def shades(im):
    im = turned(im).resize((84, 84), Image.LANCZOS)
    back = Image.new("RGB", (84, 84), (70, 90, 70))
    back.paste(im, (0, 0), im)
    return np.asarray(back.convert("L").resize((12, 12), Image.BOX), float).reshape(-1)


def icon(im):
    """which of ICONS a picture is"""
    if im.width != im.height or im.width > 128:
        return None
    seen = shades(im)
    near = sorted((float(np.abs(seen - np.frombuffer(look, np.uint8)).mean()), kind) for kind, look in ICONS.items())
    return near[0][1] if near[0][0] < 2 and near[1][0] > near[0][0] * 1.5 else None


def same_button(im, samples):
    """(kind, stored upside down) of the known button whose art this is another copy of, else (None, True)"""
    if im.width != im.height or not 16 <= im.width <= 128 or im.getchannel("A").getextrema()[0] > 40:
        return None, True
    # upright only when that is clearly nearer: some buttons look nearly the same both ways
    best = min(((closeness(im, s if down else turned(s)) + (0 if down else 2), kind, down) for kind, s in samples for down in (True, False)),
               default=(255, None, True))
    return best[1:] if best[0] < 12 else (None, True)


def turned(im):
    return im.transpose(Image.FLIP_TOP_BOTTOM)


def red_spot(im):
    """the middle of what is red"""
    a = np.asarray(im).astype(int)
    y, x = np.nonzero((a[..., 3] > 128) & (a[..., 0] > 100) & (a[..., 1] < 60) & (a[..., 2] < 60))
    return (float(x.mean()) + 0.5, float(y.mean()) + 0.5) if len(x) else None


def make_button(old, kind, down=True):
    """the new art where the old one was: the same middle, no bigger than it. The disc's pictures begin with their
    bottom row (down), so the new one has to as well"""
    if kind == "same":  # over what an earlier pack put there
        return old.resize((old.width * 4, old.height * 4), Image.LANCZOS)
    pad = kind.startswith("pad")
    scale = max(1, min(8, (512 if pad else 256) // max(old.size)))
    w, h = old.width * scale, old.height * scale
    seen = old.getchannel("A").point(lambda a: 255 if a > 40 else 0).getbbox() or (0, 0, *old.size)
    side = max(seen[2] - seen[0], seen[3] - seen[1]) * scale
    if kind in ("L2", "R2"):  # letters need more room than the Xbox's small white and black buttons
        side = max(side, round(min(w, h) * 0.85))
    art = draw_button(kind, side * (2 if pad else 4))
    art = art.resize((side, side), Image.LANCZOS)
    if down:
        art = turned(art)
    im = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    if spot := red_spot(old) if kind[4:] in STICKS else None:  # the stick where it was, for what the game draws around it
        at = STICKS[kind[4:]][0], 1 - STICKS[kind[4:]][1] if down else STICKS[kind[4:]][1]
        im.paste(art, tuple(round(s * scale - a * side) for s, a in zip(spot, at)))
        return im
    x, y = (seen[0] + seen[2]) * scale // 2 - side // 2, (seen[1] + seen[3]) * scale // 2 - side // 2
    im.paste(art, (min(max(x, 0), w - side), min(max(y, 0), h - side)))
    return im


def sheet(rows, path):
    """[(name, old, new or None)] side by side as the game shows them, to look over"""
    per, cw, ch = 4, 250, 120
    im = Image.new("RGB", (per * cw, (len(rows) + per - 1) // per * ch or ch), (70, 90, 70))
    d = ImageDraw.Draw(im)
    for i, (name, old, new) in enumerate(rows):
        x, y = i % per * cw + 8, i // per * ch + 6
        for k, p in enumerate((old, new)):
            if p:
                p = turned(p)
                zoom = 84 / max(p.size)
                p = p.resize((max(round(p.width * zoom), 1), max(round(p.height * zoom), 1)), Image.LANCZOS)
                im.paste(p, (x + k * 100, y), p)
        d.text((x, y + 92), name[:38], fill=(255, 255, 255))
    im.save(path)


# ---- pictures from a folder

def plain(name):
    return re.sub(r"\.(tga|bmp|png|dds|jpg|jpeg|tif|tiff)$", "", name.strip().lower())


LOOSE = ".png", ".dds", ".tga", ".bmp", ".jpg", ".jpeg"
ARCHIVES = ".zip", ".rar", ".7z"


def check_folder(folder):
    """stops, before the long work, when there is nothing to take pictures from"""
    f = Path(folder)
    if not f.is_dir():
        sys.exit(f"There is no folder {folder}\nNothing was changed. Give --pictures the mod's own folder, in quotes when its name has spaces.")
    files = [p for p in f.rglob("*") if p.is_file()]
    if any(p.suffix.lower() in (".p3d", ".rcf", *LOOSE) for p in files):
        return
    packed = [p.name for p in files if p.suffix.lower() in ARCHIVES]
    sys.exit(f"{folder} holds no .p3d, .rcf or picture files.\nNothing was changed. " +
             (f"Extract {packed[0]} first, and give the folder it makes." if packed else "Is it the mod's folder?"))


def folder_pictures(folder, ga, media, wanted):
    """{name: [picture bytes]} for the wanted names, and how many files and pictures were looked at"""
    out, files, seen = {}, 0, [0]

    def add(name, data):
        seen[0] += 1
        if plain(name) in wanted:
            out.setdefault(plain(name), []).append(data)

    def p3d(data):
        for t in media.textures(data):
            if t.kind in ("png", "dds"):
                body = data[t.offset:t.offset + t.size]
                for n in {t.name, t.texture} - {""}:
                    add(n, body)

    class Want(ga.Sink):
        def file(self, path, size, chunks):
            if path.lower().endswith(".p3d"):
                p3d(b"".join(chunks))
            return ""

        def same(self, *a):
            pass
    for f in sorted(p for p in Path(folder).rglob("*") if p.is_file()):
        ext = f.suffix.lower()
        files += ext in (".p3d", ".rcf", *LOOSE)
        if ext == ".p3d":
            p3d(f.read_bytes())
        elif ext == ".rcf":
            with open(f, "rb") as r:
                ga._rcf_file(f.name, r, 0, Want(), lambda: False, print)
        elif ext in LOOSE:
            add(re.sub(r"^\d+x\d+_[0-9a-f]{16}_", "", f.stem), f.read_bytes())
    return out, files, seen[0]


def grey(band, n):
    a = np.asarray(band.resize((n, n), Image.BOX), dtype=float).reshape(-1)
    return a - a.mean()


def alike(a, b, n=16):
    """how much two pictures' shades, and their alpha, look the same: 1 for the same, about 0 for nothing in common; None
    where there is nothing to compare"""
    def one(x, y):
        x, y = grey(x, n), grey(y, n)
        size = np.sqrt((x * x).sum() * (y * y).sum())
        return None if np.abs(x).max() < 2 or np.abs(y).max() < 2 else float((x * y).sum() / size)
    return one(a.convert("RGB").convert("L"), b.convert("RGB").convert("L")), one(a.getchannel("A"), b.getchannel("A"))


def upright(old, im, least=0.8):
    """im the same way up as the disc's picture, or None when it is other art. The disc's begin with their bottom row;
    a mod's may not, and a logo or a sign looks much the same either way when it is small"""
    def fine(p):
        return sum(v for v in alike(old, p, min(64, *old.size)) if v is not None)
    im = max((im, turned(im)), key=fine)
    shades, alpha = alike(old, im)
    # one colour throughout: its shape is in the alpha
    return im if (shades if shades is not None else 1.0 if alpha is None else alpha) > least else None


def from_folder(job):
    """the best picture of the same name and art as the disc's, bigger than it; the PC game's tones made the Xbox's.
    Returns what became of it: "used", or why none was"""
    dds, bodies, curve, cap, path, least = job
    old, best, why = picture(dds), None, "unreadable"
    for body in bodies:
        try:
            im = Image.open(io.BytesIO(body))
            im.load()
            im = im.convert("RGBA")
        except Exception:
            continue
        if im.width * im.height > (best.width * best.height if best else old.width * old.height):
            best = upright(old, im, least) or best
            why = "other art"
        elif why == "unreadable":
            why = "no bigger"
    if not best:
        path.unlink(missing_ok=True)  # one an earlier version took
        return why
    # a mod may keep something else in its alpha: the Xbox's draws would show a wall through it, or not at all
    alpha = best.getchannel("A")
    was, now = (np.asarray(x, float) for x in (old.getchannel("A"), alpha.resize(old.size, Image.BOX)))
    if was.min() == 255 or np.abs(was - now).mean() > 12:
        best.putalpha(old.getchannel("A").resize(best.size, Image.BICUBIC))
    if curve:
        r, g, b, a = best.split()
        best = Image.merge("RGBA", [c.point(list(curve)) for c in (r, g, b)] + [a])
    write_dds(path, fit(best, old, cap))
    return "used"


def fit(im, old, cap):
    """a power of two times the old size, at most cap a side"""
    k = 1
    while max(old.size) * k * 2 <= cap and old.width * k < im.width:
        k *= 2
    size = max(old.width * k, 4), max(old.height * k, 4)
    return im if im.size == size else im.resize(size, Image.LANCZOS)


# ---- upscaling

def windows():
    try:
        return "microsoft" in Path("/proc/version").read_text().lower() and shutil.which("cmd.exe") is not None
    except OSError:
        return False


def upscaler():
    """the program, and a folder it can work in: under WSL the Windows one, which can use the graphics card"""
    kind, home = "ubuntu", ROOT / "out/hd/work"
    if windows():
        kind = "windows"
        local = subprocess.run(["cmd.exe", "/c", "echo %LOCALAPPDATA%"], cwd="/mnt/c", capture_output=True, text=True).stdout.strip()
        home = Path(subprocess.run(["wslpath", local], capture_output=True, text=True, check=True).stdout.strip()) / "scarface-hd"
    exe = home / "esrgan" / ("realesrgan-ncnn-vulkan" + (".exe" if kind == "windows" else ""))
    if not exe.exists():
        print("  fetching Real-ESRGAN")
        home.mkdir(parents=True, exist_ok=True)
        data = urllib.request.urlopen(ESRGAN + kind + ".zip").read()
        if hashlib.sha256(data).hexdigest() != ESRGAN_SHA[kind]:
            sys.exit("Real-ESRGAN's download is not the expected file")
        zipfile.ZipFile(io.BytesIO(data)).extractall(home / "esrgan")
        exe.chmod(0o755)
    return exe, home


def prepare(job):
    """the colours alone, wrapped round by PAD texels so that tiling textures still meet"""
    dds, path = job
    a = np.asarray(picture(dds))[:, :, :3]
    Image.fromarray(np.pad(a, ((PAD, PAD), (PAD, PAD), (0, 0)), mode="wrap")).save(path, compress_level=1)


def finish(job):
    dds, up, cap, path = job
    old = picture(dds)
    im = Image.open(up).convert("RGB")
    p = PAD * SCALE
    w, h = old.width * SCALE, old.height * SCALE
    if im.size != (w + 2 * p, h + 2 * p):
        return False
    im = im.crop((p, p, p + w, p + h))
    # the model shifts tones a little: give each texture its own back, softly, or DXT's blocks come back with them
    a, small = np.asarray(im, dtype=np.float32), np.asarray(im.resize(old.size, Image.BOX), dtype=np.float32)
    off = np.clip(np.asarray(old.convert("RGB"), dtype=np.float32) - small + 128, 0, 255).astype(np.uint8)
    q = 12
    soft = Image.fromarray(np.pad(off, ((q, q), (q, q), (0, 0)), mode="wrap")).filter(ImageFilter.GaussianBlur(4))
    soft = soft.crop((q, q, q + old.width, q + old.height)).resize((w, h), Image.BICUBIC)
    im = Image.fromarray(np.clip(a + np.asarray(soft, dtype=np.float32) - 128, 0, 255).astype(np.uint8)).convert("RGBA")
    im.putalpha(old.getchannel("A").resize((w, h), Image.BICUBIC))
    write_dds(path, fit(im, old, cap))
    return True


def upscale(todo, pool, cap, gpu):
    exe, home = upscaler()
    src, dst = home / "in", home / "up"
    done = 0
    for at in range(0, len(todo), BATCH):
        batch = todo[at:at + BATCH]
        for d in (src, dst):
            shutil.rmtree(d, ignore_errors=True)
            d.mkdir(parents=True)
        list(pool.map(prepare, [(dds, src / f"{key:016x}.png") for key, dds, _ in batch]))
        args = [str(exe), "-i", "in", "-o", "up", "-n", "realesrgan-x4plus", "-s", str(SCALE), "-f", "png"]
        models = subprocess.run(["wslpath", "-w", str(exe.parent / "models")], capture_output=True, text=True).stdout.strip() \
            if exe.suffix else str(exe.parent / "models")
        run = subprocess.run(args + ["-m", models] + (["-g", gpu] if gpu else []), cwd=home, capture_output=True, text=True, errors="replace")
        ups = [(dds, dst / f"{key:016x}.png", cap, path) for key, dds, path in batch if (dst / f"{key:016x}.png").exists()]
        done += sum(pool.map(finish, ups))
        if not ups:
            print("\n" + run.stderr[-1500:])
            sys.exit("Real-ESRGAN made nothing: the text above is what it said")
        print(f"\r  upscaled {min(at + BATCH, len(todo)):,} of {len(todo):,}", end="", flush=True)
    for d in (src, dst):
        shutil.rmtree(d, ignore_errors=True)
    print()
    return done


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("iso")
    ap.add_argument("--buttons-only", action="store_true")
    ap.add_argument("--pictures", metavar="FOLDER", help="pictures to use where their names and art match")
    ap.add_argument("--ps2", metavar="DISC", help="a PS2 disc image of the game, or a folder with its files: buttons, controllers and their names from it")
    ap.add_argument("--trust-names", action="store_true", help="use --pictures of the same name even when the art was redrawn and looks quite different")
    ap.add_argument("--no-upscale", action="store_true", help="only the buttons and --pictures")
    ap.add_argument("--keep-tones", action="store_true", help="--pictures already have the Xbox's darker tones")
    ap.add_argument("--max-size", type=int, default=1024, help="longest side of a new texture (1024)")
    ap.add_argument("--gpu", help="which graphics card, by Real-ESRGAN's number")
    ap.add_argument("--limit", type=int, help="upscale only this many, to try it out")
    ap.add_argument("--out", type=Path, default=ROOT / "out/hd/textures")
    a = ap.parse_args()
    if not Path(a.iso).is_file():
        sys.exit(f"{a.iso} is not there")
    if a.pictures and not a.buttons_only:
        check_folder(a.pictures)
    if a.ps2 and not Path(a.ps2).is_dir() and (not Path(a.ps2).is_file() or disc_kind(a.ps2) != "ps2"):
        sys.exit(f"{a.ps2} is not a PS2 disc image")
    ga, media = explorer()
    pack = a.out / "replacement"
    for d in ("buttons", "pictures", "upscaled"):
        (pack / d).mkdir(parents=True, exist_ok=True)

    for old in (pack / "buttons").glob("*.dds"):  # made anew each time
        old.unlink()
    found, fonts, places, lines = read_disc(a.iso, ga, media)
    right = len(KNOWN.keys() & found.keys())
    print(f"  check: {right} of the {len(KNOWN)} textures whose keys are known were found")
    if not right:
        sys.exit("None match, so the console would not find these textures. Please send this text back.")

    def path(where, key):
        name, w, h = found[key][:3]
        return pack / where / f"{w}x{h}_{key:016x}_{re.sub(r'[^A-Za-z0-9-]', '-', plain(name))[:60]}.dds"

    def named(key):
        return KNOWN.get(key) or next(filter(None, map(button_for, sorted(found[key][4]))), None)

    # the same art again under other names or in other sizes, as in the fonts that prompts are written with
    samples = [(k, picture(found[key][3])) for key in found if (k := named(key)) in (*SHAPES, "options")]
    jobs, others = [], []
    for key, (name, w, h, dds, names) in sorted(found.items(), key=lambda e: e[1][0].lower()):
        kind, down, old = named(key), True, None
        if max(w, h) <= 128:
            old = picture(dds)
            kind = kind or (icon(old) if key in fonts else None)
            alike_kind, alike_down = same_button(old, samples)
            if not kind or kind == alike_kind:
                kind, down = kind or alike_kind, alike_down
        if kind:
            jobs.append((key, kind, down, old or picture(dds)))
        elif key in fonts or CONTROLS.search(" ".join(names).lower()):
            others.append(key)
    ps2, good = None, set()
    (a.out.parent / "words.txt").unlink(missing_ok=True)
    if a.ps2:
        print("  reading the PS2's disc")
        ps2 = Ps2(a.ps2, ga, media, {p for where in places.values() for p in where if p[0].startswith("frontend/")},
                  {plain(n) for k in others for n in found[k][4]})
        good = ps2.trusted([(places[k], kind) for k, kind, *_ in jobs if k in fonts])
        said = ps2_words(lines, ps2.words, media)
        (a.out.parent / "words.txt").write_text("".join(f"{k:08x} {v}\n" for k, v in said.items()))
        print(f"  the PS2: {ps2.files:,} model files, {len(ps2.at):,} pictures to choose from, {len(said)} names of buttons"
              + (f", the same order in {', '.join(sorted(good))}" if good else ", no font in the same order"))
    rows, taken, drawn = [], set(), []
    for key, kind, down, old in jobs:
        name, new = found[key][0], None
        if ps2 and (have := ps2.button(kind, places[key], found[key][4], good, down)):
            new = ps2_button(old, kind, down, *have)
            if closeness(new, old) < 3:  # the very same picture: whatever it shows, it is not the PS2's own
                new = None
        if ps2 and not new:
            drawn.append(name)
        new = new or make_button(old, kind, down)
        for stale in pack.rglob(f"*_{key:016x}_*.dds"):
            stale.unlink()
        write_dds(path("buttons", key), new)
        rows.append((name, old, new))
        taken.add(key)
    if ps2:
        print(f"    FROM THE PS2: {len(rows) - len(drawn)} of {len(rows)} button pictures" + (f"; drawn: {', '.join(sorted(set(drawn)))}" if drawn else ""))
        # controllers in menus: pictures of that name, and any in a menu's file with quite another one in the PS2's
        todo = []
        for key in found.keys() - taken:
            name, w, h, dds, names = found[key]
            body = next((ps2.at[p] for p in sorted(places[key]) if p in ps2.at), None)
            body = body or next((ps2.names[plain(n)] for n in sorted(names) if CONTROLS.search(n.lower()) and plain(n) in ps2.names), None)
            files = {p[0] for p in places[key]}
            if not body or min(w, h) < 16 or (any("font" in f for f in files) and not (key in fonts and files & good)):
                continue
            todo.append((key, (dds, body, 0.9 if key in others else 0.5, path("buttons", key))))
        with ProcessPoolExecutor() as pool:
            did = [k for (k, _), made in zip(todo, pool.map(ps2_other, [j for _, j in todo], chunksize=4)) if made]
        for key in did:
            for stale in pack.rglob(f"*_{key:016x}_*.dds"):
                if stale.parent.name != "buttons":
                    stale.unlink()
        taken.update(did)
        (a.out.parent / "ps2_pictures.png").unlink(missing_ok=True)
        if did:
            sheet([(found[k][0], picture(found[k][3]), picture(path("buttons", k).read_bytes())) for k in sorted(did, key=lambda k: found[k][0].lower())[:160]],
                  a.out.parent / "ps2_pictures.png")
        print(f"    and {len(did)} other pictures of menus that the PS2 has otherwise")
    others = [(found[k][0], picture(found[k][3]), None) for k in others if k not in taken]
    sheet(rows, a.out.parent / "buttons.png")
    sheet(others[:160], a.out.parent / "not_changed.png")
    print(f"  {len(rows)} button pictures made, {len(others)} other possible button pictures left as they are")
    print(f"  look them over: {a.out.parent}/buttons.png and not_changed.png")

    if not a.buttons_only:
        rest = {k: v for k, v in found.items() if k not in taken and max(v[1], v[2]) >= 16 and max(v[1], v[2]) * 2 <= a.max_size}
        with ProcessPoolExecutor() as pool:
            if a.pictures:
                have, files, seen = folder_pictures(a.pictures, ga, media, {plain(n) for v in rest.values() for n in v[4]})
                pics = {k: [b for n in {plain(n) for n in v[4]} for b in have.get(n, ())] for k, v in rest.items()}
                keys = [k for k in rest if pics[k]]
                curve = None if a.keep_tones else media.XBOX_CURVE
                got = list(pool.map(from_folder, [(rest[k][3], pics[k], curve, a.max_size, path("pictures", k), 0.3 if a.trust_names else 0.8) for k in keys],
                                    chunksize=4))
                count = {why: got.count(why) for why in ("used", "no bigger", "other art", "unreadable")}
                print(f"  the mod: {files:,} files, {seen:,} pictures in them, {len(keys):,} of the game's textures have one of their name")
                print(f"    USED: {count['used']:,}    left out: {count['no bigger']:,} no bigger than the disc's, {count['other art']:,} that look "
                      f"different, {count['unreadable']:,} that cannot be read")
                used, unlike = ([k for k, g in zip(keys, got) if g == why] for why in ("used", "other art"))
                for some, name in ((used, "from_mod.png"), (unlike, "mod_looks_different.png")):
                    some = some[::max(len(some) // 80, 1)][:80]
                    pair = [(rest[k][0], picture(rest[k][3]), Image.open(path("pictures", k)).convert("RGBA") if some and name == "from_mod.png" else None) for k in some]
                    (a.out.parent / name).unlink(missing_ok=True)
                    if pair:
                        sheet(pair, a.out.parent / name)
                        print(f"    {len(pair)} of them to look at: {a.out.parent / name}" + (" (the disc's left, the mod's right)" if name == "from_mod.png" else ""))
                if not used:
                    print("    NOTHING was taken from the mod: the textures below are the disc's own, upscaled")
                elif len(unlike) > len(used) and not a.trust_names:
                    print("    many look different: to use those too, run this again with --trust-names at the end")
                for k, why in zip(keys, got):
                    if why == "used":
                        path("upscaled", k).unlink(missing_ok=True)
            todo = [(k, v[3], path("upscaled", k)) for k, v in rest.items() if not path("pictures", k).exists() and not path("upscaled", k).exists()]
            if a.limit is not None:
                todo = todo[:a.limit]
            if todo and not a.no_upscale:
                print(f"  {len(todo):,} textures to upscale. Ctrl+C stops it; run the same command to go on")
                upscale(todo, pool, a.max_size, a.gpu)
    one = a.out.parent / "textures.pack"
    count, size = one_file(pack, one)
    print(f"\ndone: {count:,} textures, {size / 1e6:,.0f} MB in {one}")
    print("copy that one file into /data/scarface on the console")


if __name__ == "__main__":
    main()
