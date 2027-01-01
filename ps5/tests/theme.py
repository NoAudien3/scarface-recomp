"""theme.py <folder>: the home screen's music, from a disc made here, decoded again by LibAtrac9 and, where it is, FFmpeg"""
import shutil, struct, subprocess, sys
from pathlib import Path
import numpy as np

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "ps5/theme")]
import make_theme as T

D = Path(sys.argv[1]); D.mkdir(parents=True, exist_ok=True)
DECODER = r"""
#include <stdio.h>
#include "libatrac9.h"
int main(int c, char** v) {
    unsigned char k[4] = {0xFE, 0x74, 0x0F, 0xF0}, b[2048] = {0}; short p[512]; void* h = Atrac9GetHandle();
    FILE *f = fopen(v[1], "rb"), *o = fopen(v[2], "wb");
    if (Atrac9InitDecoder(h, k)) return 1;
    for (; fread(b, 512, 1, f) == 1;) for (int n = 0, at = 0, u; n < 4; n++, at += u) {
        if (Atrac9Decode(h, b + at, p, &u) || at + u > 512) return 2;
        fwrite(p, 1024, 1, o);
    }
    return fclose(o);
}"""


def check(name, pcm, least):
    """the file's form, and what comes out of it against what went in"""
    out = D / (name + ".at9")
    T.encode(pcm, out)
    d = out.read_bytes()
    at, chunks = 12, {}
    while at < len(d):
        n = struct.unpack_from("<I", d, at + 4)[0]
        chunks[d[at:at + 4]] = d[at + 8:at + 8 + n]
        at += 8 + n
    assert at == len(d) == struct.unpack_from("<I", d, 4)[0] + 8 and len(d) <= 2 << 20
    assert len(chunks[b"fmt "]) == 52 and len(chunks[b"data"]) % 512 == 0
    (D / "a.bin").write_bytes(chunks[b"data"])
    subprocess.run([str(D / "dec"), str(D / "a.bin"), str(D / "a.pcm")], check=True)
    got = {"LibAtrac9": np.fromfile(D / "a.pcm", "<i2").reshape(-1, 2).astype(float)}
    if shutil.which("ffmpeg"):
        r = subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-i", str(out), "-f", "f32le", "-"], capture_output=True)
        assert not r.stderr, r.stderr.decode()[:400]
        got["FFmpeg"] = -32768.0 * np.frombuffer(r.stdout, "<f4").reshape(-1, 2)  # it has the sign the other way round
    for who, y in got.items():
        y = y[T.LATE:T.LATE + len(pcm)]
        assert len(y) == len(pcm), (who, len(y), len(pcm))
        snr = 10 * np.log10((pcm.astype(float) ** 2).sum() / max(((y - pcm) ** 2).sum(), 1))
        print(f"{name}, {who}: {snr:.1f} dB")
        assert snr > least, name


t, r = np.arange(T.RATE * 2) / T.RATE, np.random.default_rng(1)
both = lambda x: np.stack([x, x], 1)
sine = lambda f: np.sin(2 * np.pi * f * t)
T.encode(np.zeros((2000, 2), "<i2"), D / "silence.at9")  # fetches the decoder
lib = ROOT / "out/deps/LibAtrac9/C/src"
(D / "dec.c").write_text(DECODER)
subprocess.run(["cc", "-w", "-O1", f"-I{lib}", "-o", str(D / "dec"), str(D / "dec.c"), *map(str, lib.glob("*.c")), "-lm"], check=True)
hard = [both(t * 0), r.uniform(-1, 1, (len(t), 2)), np.stack([sine(440), sine(9000)], 1), both(np.sign(sine(97))), (r.random((len(t), 2)) > .999) * 1.,
        np.stack([t * 0, .6 * np.sin(2 * np.pi * (50 + 4000 * t) * t)], 1), r.integers(-2, 3, (len(t), 2)) / 32767]
check("hard", np.round(np.concatenate(hard) * 32767).astype("<i2"), 10)
chord = sum(sine(f) * np.exp(-2 * (t % .5)) for f in (220, 277, 330, 440, 1760)) / 6
check("music", np.round(both(chord) * 20000).astype("<i2"), 28)
# loudness: a full-scale 997 Hz tone in both channels is 0 LUFS
assert abs(T.loudness(both(sine(997)))) < 0.05, T.loudness(both(sine(997)))

# the whole way, from a disc: 70 seconds of 24 kHz Xbox ADPCM, silence in one channel
src = (ROOT / "ps5/tests/hd_pack.py").read_text().split("ga, media = M.explorer()")[0]
sys.argv = ["hd_pack", str(D / "disc")]
g = {"__file__": str(ROOT / "ps5/tests/hd_pack.py"), "__name__": "helpers"}
exec(compile(src, "hd_pack", "exec"), g)
block = struct.pack("<hBB", 500, 40, 0) * 2 + bytes(r.integers(0, 256, 64, dtype=np.uint8))
sound = b"RSD6XADP" + struct.pack("<3I", 2, 16, 24000) + b"****" + b"x\0"
disc = D / "theme.iso"


def tree(path, body):
    """an Xbox disc with one file some folders down"""
    parts = path.split("/")
    sectors = [b"MICROSOFT*XBOX*MEDIA" + struct.pack("<II", 33, 2048)]
    sectors[0] = sectors[0].ljust(0x7EC, b"\0") + b"MICROSOFT*XBOX*MEDIA"
    for i, p in enumerate(parts):
        last = i == len(parts) - 1
        sectors.append((struct.pack("<HHIIBB", 0, 0, 34 + i, len(body) if last else 2048, 0x80 if last else 0x10, len(p)) + p.encode()).ljust(2048, b"\xff"))
    return bytes(32 * 2048) + b"".join(sectors) + body + bytes(-len(body) % 2048)


disc.write_bytes(tree(T.SONGS["limit"], sound.ljust(0x800, b"-") + block * (70 * 24000 // 64)))
out = D / "snd0.at9"
for again in range(2):
    sys.argv = ["make_theme", str(disc), "--song", "limit", "--out", str(out)]
    T.main()
n = struct.unpack_from("<I", out.read_bytes(), 0x50)[0]
assert n == 60 * T.RATE, n
# and as the Xbox has its music: WMA, 8 bytes into the sound
if shutil.which("ffmpeg"):
    subprocess.run(["ffmpeg", "-loglevel", "error", "-y", "-f", "lavfi", "-i", "sine=440:duration=9", "-ac", "2", "-c:a", "wmav2", "-b:a", "128k", str(D / "a.wma")], check=True)
    disc.write_bytes(tree(T.SONGS["moroder"], (b"RSD6WMA " + struct.pack("<3I", 2, 16, 44100) + b"****x").ljust(0x800, b"-") + bytes(8) + (D / "a.wma").read_bytes()))
    sys.argv = ["make_theme", str(disc), "--out", str(out)]
    T.main()
    n = struct.unpack_from("<I", out.read_bytes(), 0x50)[0]
    assert 8.5 < n / T.RATE < 9.6, n
print("home screen music test passed")
