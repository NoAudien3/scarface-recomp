#!/bin/bash
# check_release.sh <default.xbe>: is this the release config/game.toml and src/game/hooks.cpp are written for? Run it after
# build.sh, whose libraries it uses. It prints addresses and checksums only, nothing of the game itself
set -e
X=$(realpath "$1"); R=$(dirname "$(dirname "$(realpath "$0")")"); D=${DEPS:-$R/out/deps}; W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
[ -f "$D/zb/libZydis.a" ] || { echo "run build.sh first (no $D/zb/libZydis.a)"; exit 2; }
[ "$D/xbe_symbols" -nt "$R/sdk/tools/symbols/main.cpp" ] ||
    clang++ -std=c++20 -O2 -w -DZYDIS_STATIC_BUILD -DZYCORE_STATIC_BUILD -I"$R/sdk/runtime" -I"$D/zydis/include" \
        -I"$D/zydis/dependencies/zycore/include" -I"$D/zb" -I"$D/zb/zycore" -I"$D/tomlplusplus/include" \
        "$R/sdk/tools/symbols/main.cpp" "$D/zb/libZydis.a" $(find "$D/zb" -name libZycore.a) -o "$D/xbe_symbols"
"$D/xbe_symbols" "$X" "$R/sdk/xdk" --library Scarface.dll --out "$W/found.toml" > "$W/log" 2>&1 || tail -5 "$W/log"
python3 - "$X" "$R/config/game.toml" "$W/found.toml" "$R/src/game/hooks.cpp" <<'P'
import hashlib, os, re, struct, sys, time
x, want, found, hooks = sys.argv[1:]
b = open(x, "rb").read()
u = lambda o: struct.unpack_from("<I", b, o)[0]
base = u(0x104)
cert = u(0x118) - base
print("sha1 %s, %d bytes" % (hashlib.sha1(b).hexdigest(), len(b)))
day = lambda t: time.strftime("%Y-%m-%d %H:%M", time.gmtime(t))
print("built %s, certificate %s, region %X, media %X, version %X" % (day(u(0x114)), day(u(cert + 4)), u(cert + 0xA0), u(cert + 0x9C), u(cert + 0xAC)))
sections = []
for i in range(u(0x11C)):
    h = u(0x120) - base + 56 * i
    va, vsize, raw, size, name = struct.unpack_from("<5I", b, h + 4)
    n = b[name - base:].split(b"\0", 1)[0].decode("latin1")
    ok = hashlib.sha1(struct.pack("<I", size) + b[raw:raw + size]).digest() == b[h + 36:h + 56]
    sections.append((va, size, raw))
    print("  %-10s %08X %7X %s" % (n, va, vsize, "as signed" if ok else "CHANGED since it was signed"))


def addresses(path):
    if not os.path.exists(path): return {}
    t = re.sub(r"#.*", "", open(path).read())
    out = {}
    for name, body in re.findall(r"^\[(\w+)\]\n(.*?)(?=^\[|\Z)", t, re.M | re.S):
        if name in ("symbols", "data"): out.update({k: int(v, 0) for k, v in re.findall(r"^(\w+)\s*=\s*(\w+)", body, re.M)})
    return out


a, c = addresses(want), addresses(found)
known = {k: v for k, v in a.items() if v}
same = [k for k in known if c.get(k) == known[k]]
moved = [(k, known[k], c[k]) for k in known if c.get(k) and c[k] != known[k]]
print("library functions: %d expected, %d at the same address, %d elsewhere, %d not found" % (len(known), len(same), len(moved), len(known) - len(same) - len(moved)))
for m in moved[:12]: print("  %s %X, here %X" % m)


def at(va):
    for s, n, r in sections:
        if s < va < s + n: return r + va - s
starts, others = 0, []
for h in sorted({int(h, 16) for h in re.findall(r"sub_([0-9A-F]{8})", open(hooks).read())}):
    o = at(h)
    p = b[o - 3:o] if o else b""
    if o and (p[2] in (0xCC, 0x90, 0xC3) or (p[0] == 0xC2 and p[2] == 0)): starts += 1
    else: others.append("%X" % h)
print("game functions the port hooks: %d start where expected%s" % (starts, ", not " + " ".join(others) if others else ""))
if moved or len(same) < len(known) * 0.8 or others: print("RESULT: probably ANOTHER RELEASE")
else: print("RESULT: the SAME CODE as the supported release, with other bytes changed")
P
