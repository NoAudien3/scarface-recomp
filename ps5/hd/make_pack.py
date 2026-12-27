#!/usr/bin/env python3
"""
Makes a texture pack from the player's own Xbox disc image: the PlayStation's buttons in place of the Xbox's, and
sharper copies of the game's textures. The pack stays yours: it is made from the game's art, don't pass it on.

    ps5/hd/make_pack.py GAME.iso --buttons-only      the buttons alone, a minute or two
    ps5/hd/make_pack.py GAME.iso                     buttons, and every texture upscaled four times by Real-ESRGAN
    ps5/hd/make_pack.py GAME.iso --pictures FOLDER   pictures of the same names from FOLDER (an HD mod for the PC game,
                                                     as .p3d, .rcf, .png or .dds files) first, the rest upscaled

It can be stopped and started again: what is done stays done. Out: out/hd/textures (--out), to copy to
/data/scarface/textures on the console. Needs python3-pil and python3-numpy; fetches Real-ESRGAN and the Scarface
File Explorer, which reads the disc.
"""
import argparse, hashlib, io, os, re, shutil, struct, subprocess, sys, urllib.request, zipfile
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
         0x6a935ef58534aa9c: "R2", 0xc61ef1e2a4605f16: "L2", 0x5e41bde99c04d051: None, 0x322677a36bb6d2e3: None}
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
        self.media, self.seen, self.found, self.odd = media, set(), {}, 0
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

    def p3d(self, data):
        fonts = self.font_parts(data)
        for t in self.media.textures(data):
            body = data[t.offset:t.offset + t.size]
            in_font = any(a <= t.offset < b for a, b in fonts)
            names = {n for n in (t.texture, t.name) if n}
            sha = hashlib.sha1(body).digest(), in_font, *sorted(names)
            if t.kind != "dds" or sha in self.seen:
                continue
            self.seen.add(sha)
            w, h, forms = console_textures(body)
            self.odd += not forms
            for fmt, level in forms:
                key = texture_key(fmt, w, h, level)
                self.found.setdefault(key, (t.texture or t.name or "texture", w, h, body, set()))[4].update(names)
                if in_font and max(w, h) <= 64:
                    self.fonts.add(key)


def read_disc(iso, ga, media):
    found = Textures(media)

    class Want(ga.Sink):
        files = 0

        def file(self, path, size, chunks):
            if path.lower().endswith(".p3d"):
                data = b"".join(chunks)
                Want.files += 1
                found.p3d(data)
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
    return found.found, found.fonts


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


# ---- buttons

INK, FACE, RIM = (24, 26, 32, 255), (238, 240, 244, 255), (120, 126, 138, 255)
SHAPES = {"cross": (122, 160, 230, 255), "circle": (240, 104, 104, 255), "square": (226, 140, 204, 255), "triangle": (72, 206, 170, 255)}
# The game's names are the PS2's. Its R1 is the Xbox's right trigger, which the port has on R2, and so on
BUTTONS = {"ex": "cross", "x": "cross", "cross": "cross", "circle": "circle", "square": "square", "trangle": "triangle",
           "triangle": "triangle", "start": "options", "select": "pad", "back": "pad", "r1": "R2", "l1": "L2", "r2": "R1",
           "l2": "L1", "r3": "R3", "l3": "L3"}
TUTORIAL = {"tutorial_analog_controller_r1": "R2", "tutorial_analog_controller_l1": "L2"}


def button_for(name):
    n = re.sub(r"\.\w{3}$", "", name.lower())
    if n in TUTORIAL:
        return TUTORIAL[n]
    m = re.fullmatch(r"(?:ps2|xbox)[_ ]?(\w+?)(?:_?button)?", n)
    return BUTTONS.get(m.group(1).strip("_")) if m else None


def draw_button(kind, n=512):
    im = Image.new("RGBA", (n, n), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    u = n / 100

    def box(x0, y0, x1, y1):
        return [x0 * u, y0 * u, x1 * u, y1 * u]
    if kind in SHAPES:
        c, w = SHAPES[kind], round(9 * u)
        d.ellipse(box(1, 1, 99, 99), fill=INK, outline=RIM, width=round(4 * u))
        if kind == "circle":
            d.ellipse(box(25, 25, 75, 75), outline=c, width=w)
        elif kind == "square":
            d.rectangle(box(28, 28, 72, 72), outline=c, width=w)
        else:
            lines = [((29, 29), (71, 71)), ((71, 29), (29, 71))] if kind == "cross" else \
                [((50, 21), (76, 66)), ((76, 66), (24, 66)), ((24, 66), (50, 21))]
            for a, b in lines:
                d.line([a[0] * u, a[1] * u, b[0] * u, b[1] * u], fill=c, width=w)
                for x, y in (a, b):
                    d.ellipse(box(x - 4.5, y - 4.5, x + 4.5, y + 4.5), fill=c)
        return im
    if kind == "pad":  # the touch pad
        d.rounded_rectangle(box(2, 22, 98, 78), radius=12 * u, fill=FACE, outline=RIM, width=round(4 * u))
        d.line([20 * u, 66 * u, 80 * u, 66 * u], fill=RIM, width=round(4 * u))
        return im
    if kind == "options":
        d.rounded_rectangle(box(30, 4, 70, 96), radius=20 * u, fill=FACE, outline=RIM, width=round(4 * u))
        for y in (34, 50, 66):
            d.line([39 * u, y * u, 61 * u, y * u], fill=INK, width=round(6 * u))
        return im
    if kind[1] == "3":
        d.ellipse(box(1, 1, 99, 99), fill=FACE, outline=RIM, width=round(6 * u))
    elif kind[1] == "2":  # a trigger: round on top
        for inset, colour in ((0, RIM), (4, FACE)):
            d.rounded_rectangle(box(6 + inset, 4 + inset, 94 - inset, 80), radius=(34 - inset) * u, fill=colour)
            d.rounded_rectangle(box(6 + inset, 50, 94 - inset, 96 - inset), radius=(10 - inset) * u, fill=colour)
    else:
        d.rounded_rectangle(box(2, 20, 98, 80), radius=18 * u, fill=FACE, outline=RIM, width=round(4 * u))
    d.text((50 * u, 51 * u), kind, font=ImageFont.load_default(46 * u), fill=INK, anchor="mm", stroke_width=round(1.5 * u), stroke_fill=INK)
    return im


def small(im, n=16):
    """what is seen of a picture over grey"""
    back = Image.new("RGBA", im.size, (128, 128, 128, 255))
    back.alpha_composite(im)
    return np.asarray(back.convert("RGB").resize((n, n), Image.BOX), dtype=float)


def closeness(a, b):
    """mean difference in colour, 0 to 255"""
    return float(np.abs(small(a) - small(b)).mean())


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


def make_button(old, kind, down=True):
    """the new art where the old one was: the same middle, no bigger than it. The disc's pictures begin with their
    bottom row (down), so the new one has to as well"""
    scale = max(1, min(8, 256 // max(old.size)))
    w, h = old.width * scale, old.height * scale
    seen = old.getchannel("A").point(lambda a: 255 if a > 40 else 0).getbbox() or (0, 0, *old.size)
    side = max(seen[2] - seen[0], seen[3] - seen[1]) * scale
    art = draw_button(kind, side * 4).resize((side, side), Image.LANCZOS)
    if down:
        art = turned(art)
    im = Image.new("RGBA", (w, h), (0, 0, 0, 0))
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


def folder_pictures(folder, ga, media, wanted):
    """{name: [picture bytes]} for the wanted names, biggest first"""
    out = {}

    def add(name, data):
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
        if ext == ".p3d":
            p3d(f.read_bytes())
        elif ext == ".rcf":
            with open(f, "rb") as r:
                ga._rcf_file(f.name, r, 0, Want(), lambda: False, print)
        elif ext in (".png", ".dds"):
            add(re.sub(r"^\d+x\d+_[0-9a-f]{16}_", "", f.stem), f.read_bytes())
    return out


def grey(im, n=16):
    a = np.asarray(im.convert("RGB").convert("L").resize((n, n), Image.BOX), dtype=float).reshape(-1)
    return a - a.mean()


def alike(a, b):
    x, y = grey(a), grey(b)
    size = np.sqrt((x * x).sum() * (y * y).sum())
    return 1.0 if size < 1e-6 else float((x * y).sum() / size)


def from_folder(job):
    """the best picture of the same name and art as the disc's, bigger than it; the PC game's tones made the Xbox's"""
    dds, bodies, curve, cap, path = job
    old, best = picture(dds), None
    for body in bodies:
        try:
            im = Image.open(io.BytesIO(body))
            im.load()
            im = im.convert("RGBA")
        except Exception:
            continue
        if im.width * im.height > (best.width * best.height if best else old.width * old.height) and alike(old, im) > 0.8:
            best = im
    if not best:
        return False
    if curve:
        r, g, b, a = best.split()
        best = Image.merge("RGBA", [c.point(list(curve)) for c in (r, g, b)] + [a])
    write_dds(path, fit(best, old, cap))
    return True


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
    ap.add_argument("--no-upscale", action="store_true", help="only the buttons and --pictures")
    ap.add_argument("--keep-tones", action="store_true", help="--pictures already have the Xbox's darker tones")
    ap.add_argument("--max-size", type=int, default=1024, help="longest side of a new texture (1024)")
    ap.add_argument("--gpu", help="which graphics card, by Real-ESRGAN's number")
    ap.add_argument("--limit", type=int, help="upscale only this many, to try it out")
    ap.add_argument("--out", type=Path, default=ROOT / "out/hd/textures")
    a = ap.parse_args()
    if not Path(a.iso).is_file():
        sys.exit(f"{a.iso} is not there")
    ga, media = explorer()
    pack = a.out / "replacement"
    for d in ("buttons", "pictures", "upscaled"):
        (pack / d).mkdir(parents=True, exist_ok=True)

    found, fonts = read_disc(a.iso, ga, media)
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
    rows, others, taken = [], [], set()
    for key, (name, w, h, dds, names) in sorted(found.items(), key=lambda e: e[1][0].lower()):
        kind, down, old = named(key), True, None
        if max(w, h) <= 128:
            old = picture(dds)
            alike_kind, alike_down = same_button(old, samples)
            if not kind or kind == alike_kind:
                kind, down = kind or alike_kind, alike_down
        if kind:
            old = old or picture(dds)
            new = make_button(old, kind, down)
            for stale in pack.rglob(f"*_{key:016x}_*.dds"):
                stale.unlink()
            write_dds(path("buttons", key), new)
            rows.append((name, old, new))
            taken.add(key)
        elif key in fonts or re.search(r"ps2|xbox|button|dpad|d_pad|trigger|joystick|thumb|analog|controller", " ".join(names).lower()):
            others.append((name, picture(dds), None))
    sheet(rows, a.out.parent / "buttons.png")
    sheet(others[:160], a.out.parent / "not_changed.png")
    print(f"  {len(rows)} button pictures made, {len(others)} other possible button pictures left as they are")
    print(f"  look them over: {a.out.parent}/buttons.png and not_changed.png")

    if not a.buttons_only:
        rest = {k: v for k, v in found.items() if k not in taken and max(v[1], v[2]) >= 16 and max(v[1], v[2]) * 2 <= a.max_size}
        with ProcessPoolExecutor() as pool:
            if a.pictures:
                have = folder_pictures(a.pictures, ga, media, {plain(n) for v in rest.values() for n in v[4]})
                pics = {k: [b for n in {plain(n) for n in v[4]} for b in have.get(n, ())] for k, v in rest.items()}
                keys = [k for k in rest if pics[k]]
                curve = None if a.keep_tones else media.XBOX_CURVE
                got = list(pool.map(from_folder, [(rest[k][3], pics[k], curve, a.max_size, path("pictures", k)) for k in keys],
                                    chunksize=4))
                print(f"  {sum(got):,} textures from {a.pictures}")
                for k, ok in zip(keys, got):
                    if ok:
                        path("upscaled", k).unlink(missing_ok=True)
            todo = [(k, v[3], path("upscaled", k)) for k, v in rest.items() if not path("pictures", k).exists() and not path("upscaled", k).exists()]
            if a.limit is not None:
                todo = todo[:a.limit]
            if todo and not a.no_upscale:
                print(f"  {len(todo):,} textures to upscale. Ctrl+C stops it; run the same command to go on")
                upscale(todo, pool, a.max_size, a.gpu)
    files = list(pack.rglob("*.dds"))
    print(f"\ndone: {len(files):,} textures, {sum(f.stat().st_size for f in files) / 1e6:,.0f} MB in {a.out}")
    print("copy that textures folder into /data/scarface on the console")


if __name__ == "__main__":
    main()
