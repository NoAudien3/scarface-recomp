#!/usr/bin/env python3
"""to_ps5.py <address[:port]> <title folder> [disc image]: copies the title to /data/homebrew over FTP, its pictures to
where the home screen reads them, and the disc image when the console has none of that size. Deletes nothing."""
import ftplib, os, sys
from pathlib import Path

PORTS = 2121, 1337, 21


def connect(where):
    host, _, port = where.partition(":")
    for p in [int(port)] if port else PORTS:
        try:
            ftp = ftplib.FTP(timeout=30)
            ftp.connect(host, p, timeout=6)
            ftp.login()
            ftp.voidcmd("TYPE I")
            return ftp
        except (OSError, EOFError, ftplib.Error):
            pass
    sys.exit(f"    no FTP server answers at {where}. Is it running on the PS5, and is the address right?")


def size(ftp, path):
    try:
        return ftp.size(path)
    except (ftplib.Error, EOFError):
        return None


def folder(ftp, path):
    at = ""
    for part in path.strip("/").split("/"):
        at += "/" + part
        try:
            ftp.mkd(at)
        except ftplib.Error:
            pass  # there already


def send(ftp, src, dst):
    total, done, last = src.stat().st_size, [0], [-1]

    def block(b):
        done[0] += len(b)
        pct = 100 * done[0] // max(total, 1)
        if pct != last[0]:
            last[0] = pct
            print(f"\r    {dst}: {pct}%  ", end="", flush=True)
    with open(src, "rb") as f:
        ftp.storbinary("STOR " + dst, f, 1 << 18, block)
    got = size(ftp, dst)
    print(f"\r    {dst}: done   ")
    if got is not None and got != total:
        sys.exit(f"    {dst} was not copied whole ({got:,} of {total:,} bytes): is the PS5's disk full?")


def main():
    where, app = sys.argv[1], Path(sys.argv[2])
    iso = Path(sys.argv[3]) if len(sys.argv) > 3 else None
    ftp = connect(where)
    home = "/data/homebrew/" + app.name
    files = sorted(p for p in app.rglob("*") if p.is_file())
    for d in sorted({p.parent for p in files}):
        folder(ftp, home + ("/" + d.relative_to(app).as_posix() if d != app else ""))
    for p in files:
        send(ftp, p, f"{home}/{p.relative_to(app).as_posix()}")
    meta = "/user/appmeta/" + app.name
    # only once the console knows the title: until then its loader makes this folder itself
    if size(ftp, meta + "/param.json") is not None:
        for n in ("param.json", "icon0.png", "pic0.dds", "pic1.dds", "snd0.at9"):
            if (app / "sce_sys" / n).exists():
                try:
                    send(ftp, app / "sce_sys" / n, f"{meta}/{n}")
                except ftplib.Error as e:
                    print(f"\n    the home screen's {n} could not be changed: {e}")
    if iso:
        folder(ftp, "/data/scarface")
        game = "/data/scarface/game.iso"
        if size(ftp, game) == iso.stat().st_size:
            print("    the disc image is there already")
        else:
            print("    the disc image: this one is big")
            send(ftp, iso, game)
    try:
        ftp.quit()
    except (OSError, EOFError, ftplib.Error):
        pass


try:
    main()
except (OSError, EOFError, ftplib.Error) as e:
    sys.exit(f"\n    copying stopped: {e}")
