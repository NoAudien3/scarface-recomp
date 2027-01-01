#!/usr/bin/env python3
"""make_theme.py <disc image> [--song NAME] [--sound FILE] [--out snd0.at9]: the music the home screen plays while the title is chosen.

A song from your disc (SONGS), or a sound file or ready .at9 of yours: its first minute, made as quiet as titles are
(-28 LUFS) and written as looping 48 kHz ATRAC9 by at9enc.c; theme.wav beside it is the same to listen to. Needs
python3-numpy, a C compiler and ffmpeg, as the Xbox's music is WMA; fetches LibAtrac9."""
import argparse, io, os, shutil, struct, subprocess, sys, tempfile, wave
from pathlib import Path
import numpy as np

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "ps5/hd"))
LIB = "https://github.com/Thealexbarney/LibAtrac9.git", "efca2e3af35562a09a9bb6deed90e45b4b824dc4"
SONGS = {"moroder": "art/sound/rsd/a/ad597eaa7353ade1.rsd",  # music/score/global/moroder_tension_music
         "limit": "art/sound/rsd/8/822ca4c730c737d6.rsd",    # music/tapeplayer/tp_peter_push
         "fire": "art/sound/rsd/c/cade8972cfd21a91.rsd"}     # music/score/front/decor_muzak_shesonfire
RATE, SECONDS, LOUDNESS, LATE = 48000, 60, -28.0, 256
ATRAC9 = bytes.fromhex("D242E147BA368D4D88FC61654F8C836C")
VERSION = "1"


class Found(Exception):
    pass


def from_disc(iso, song):
    import make_pack
    ga, media = make_pack.explorer()

    class Want(ga.Sink):
        def file(self, path, size, chunks):
            data = b"".join(chunks) if path.lower().replace("\\", "/").endswith(SONGS[song]) else b""
            if data:
                raise Found(data)
            return path

        def same(self, *a):
            pass
    try:
        ga.read_disc(ga.Source("xbox", Path(iso), "disc", "", os.path.getsize(iso), "xdvdfs"), Want(), lambda pos: None, lambda: False)
    except Found as e:
        data = e.args[0]
    else:
        sys.exit("  that song is not on this disc")
    info = media.sound_info(data)
    if info and info["codec"].upper() in ("XADP", "RADP"):  # no need to unpack all of it; 180 is whole blocks of both
        n = 180 * info["channels"]
        data = data[:media.RSD_DATA + int((SECONDS + 8) * info["rate"] * info["channels"] * 0.65) // n * n]
    return read_sound(media.playable(data)[0])


def read_sound(data):
    if data[:4] != b"RIFF":
        if not shutil.which("ffmpeg"):
            sys.exit("  this needs ffmpeg. Run:  sudo apt install -y ffmpeg")
        with tempfile.TemporaryDirectory() as d:
            (Path(d) / "in").write_bytes(data)
            r = subprocess.run(["ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "error", "-y", "-i", d + "/in", "-t", str(SECONDS + 8), "-vn",
                                "-ac", "2", "-ar", str(RATE), "-c:a", "pcm_s16le", d + "/out.wav"], capture_output=True, text=True)
            if r.returncode or not os.path.exists(d + "/out.wav"):
                sys.exit("  ffmpeg cannot read it: " + r.stderr.strip()[:300])
            data = (Path(d) / "out.wav").read_bytes()
    with wave.open(io.BytesIO(data)) as w:
        if w.getsampwidth() != 2:
            sys.exit("  the .wav has to be 16-bit")
        x = np.frombuffer(w.readframes(w.getnframes()), "<i2").reshape(-1, w.getnchannels()).astype(float) / 32768
        return np.repeat(x, 2, 1) if x.shape[1] == 1 else x[:, :2], w.getframerate()


def resample(x, rate):
    if rate == RATE:
        return x
    x = x[:len(x) // rate * rate] if len(x) > rate else x  # whole seconds: the ratio is exact
    n = len(x) * RATE // rate
    f = np.fft.rfft(x, axis=0)
    return np.fft.irfft(f[:n // 2 + 1], n, 0) * n / len(x)


def loudness(x):
    """LUFS as ITU-R BS.1770 has it: its two filters, then the loudness of the blocks that are not pauses"""
    z = np.exp(-2j * np.pi * np.arange(len(x) // 2 + 1) / len(x))

    def part(b, a):
        return (b[0] + b[1] * z + b[2] * z * z) / (1 + a[0] * z + a[1] * z * z)
    k = (part((1.53512485958697, -2.69169618940638, 1.19839281085285), (-1.69065929318241, 0.73248077421585))
         * part((1, -2, 1), (-1.99004745483398, 0.99007225036621)))
    p = np.fft.irfft(np.fft.rfft(x, axis=0) * k[:, None], len(x), 0) ** 2
    step, block = RATE // 10, RATE * 4 // 10
    e = np.array([p[i:i + block].mean(0).sum() for i in range(0, max(1, len(p) - block + 1), step)])
    e = e[e > 10 ** ((-70 + 0.691) / 10)]
    if not len(e):
        return -99.0
    e = e[e > e.mean() / 10]
    return -0.691 + 10 * np.log10(e.mean())


def prepare(x, rate):
    x = resample(x[:(SECONDS + 5) * rate], rate)
    heard = np.flatnonzero(np.abs(x).max(1) > 0.003)
    if not len(heard):
        sys.exit("  there is nothing to hear in it")
    x = x[max(0, heard[0] - RATE // 20):].copy()
    if len(x) > SECONDS * RATE:
        x = x[:SECONDS * RATE]
        x[-3 * RATE:] *= np.cos(np.linspace(0, np.pi / 2, 3 * RATE))[:, None] ** 2
    edge = np.linspace(0, 1, RATE // 100)[:, None]
    x[:len(edge)] *= edge
    x[-len(edge):] *= edge[::-1]
    x *= 10 ** ((LOUDNESS - loudness(x)) / 20)
    x *= min(1, 0.79 / np.abs(x).max())
    return np.round(x * 32767).astype("<i2")


def encode(pcm, out):
    lib, work = ROOT / "out/deps/LibAtrac9", ROOT / "out/theme"
    work.mkdir(parents=True, exist_ok=True)
    if not (lib / "C/src/unpack.c").exists():
        shutil.rmtree(lib, ignore_errors=True)
        subprocess.run(["git", "-c", "advice.detachedHead=false", "clone", "-q", LIB[0], str(lib)], check=True)
        subprocess.run(["git", "-C", str(lib), "checkout", "-q", LIB[1]], check=True)
    cc = next((c for c in ("cc", "gcc", "clang", "clang-18") if shutil.which(c)), None)
    if not cc:
        sys.exit("  there is no C compiler")
    src = sorted(str(p) for p in (lib / "C/src").glob("*.c"))
    subprocess.run([cc, "-O2", "-w", f"-I{lib / 'C/src'}", "-o", str(work / "at9enc"), str(Path(__file__).with_name("at9enc.c")), *src, "-lm"], check=True)
    (work / "theme.pcm").write_bytes(pcm.tobytes())
    subprocess.run([str(work / "at9enc"), str(work / "theme.pcm"), str(work / "theme.bin")], check=True)
    data = (work / "theme.bin").read_bytes()
    n = len(pcm)
    fmt = struct.pack("<HHIIHHHHI", 0xFFFE, 2, RATE, 24000, 512, 0, 34, 1024, 3) + ATRAC9 + struct.pack("<I4sI", 1, b"\xFE\x74\x0F\xF0", 0)
    fact = struct.pack("<3I", n, LATE, LATE)
    smpl = struct.pack("<9I", 0, 0, 10**9 // RATE, 60, 0, 0, 0, 1, 24) + struct.pack("<6I", 0, 0, LATE, LATE + n - 1, 0, 0)
    body = b"WAVE" + b"".join(k + struct.pack("<I", len(v)) + v for k, v in ((b"fmt ", fmt), (b"fact", fact), (b"smpl", smpl), (b"data", data)))
    out.write_bytes(b"RIFF" + struct.pack("<I", len(body)) + body)
    for f in ("theme.pcm", "theme.bin"):
        (work / f).unlink()


def main():
    a = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    a.add_argument("iso")
    a.add_argument("--song", choices=SONGS, default="moroder")
    a.add_argument("--sound", type=Path)
    a.add_argument("--out", type=Path, default=ROOT / "out/theme/snd0.at9")
    a = a.parse_args()
    a.out.parent.mkdir(parents=True, exist_ok=True)
    src = a.sound or Path(a.iso)
    mark, now = a.out.with_suffix(".from"), f"{VERSION} {a.song} {src.resolve()} {src.stat().st_size} {src.stat().st_mtime_ns}"
    if a.out.exists() and mark.exists() and mark.read_text() == now:
        print("  the home screen's music is made already")
        return
    if a.sound and a.sound.suffix.lower() == ".at9":
        data = a.sound.read_bytes()
        if data[:4] != b"RIFF" or ATRAC9 not in data[:200] or len(data) > 2 << 20:
            sys.exit(f"  {a.sound} is not an ATRAC9 file of at most 2 MB")
        a.out.write_bytes(data)
        a.out.with_name("theme.wav").unlink(missing_ok=True)
    else:
        print("  making the home screen's music")
        pcm = prepare(*(read_sound(a.sound.read_bytes()) if a.sound else from_disc(a.iso, a.song)))
        encode(pcm, a.out)
        with wave.open(str(a.out.with_name("theme.wav")), "wb") as w:
            w.setparams((2, 2, RATE, 0, "NONE", ""))
            w.writeframes(pcm.tobytes())
        print(f"  {len(pcm) / RATE:.0f} seconds, {a.out.stat().st_size / 1e6:.1f} MB: {a.out}")
    mark.write_text(now)


if __name__ == "__main__":
    main()
