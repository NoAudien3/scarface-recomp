#!/usr/bin/env python3
"""mkxbe.py <game.toml> <hooks folder> <out.xbe>: a test image with no game content.

Every address the config or the hooks name holds a bare `ret`. The entry point switches three times to a second guest fiber, which
counts its turns, and returns the count: 3 only when guest fibers keep both call chains intact.
"""
import pathlib, re, struct, sys

cfg = open(sys.argv[1]).read()
BASE, HEAD, VA, END = 0x10000, 0x1000, 0x11000, 0x3B0000
code = bytearray(b'\xcc' * (END - VA))
head = bytearray(HEAD)
entry = int(re.search(r'^entry = (\w+)', cfg, re.M)[1], 0)

def put(va, data): code[va - VA:va - VA + len(data)] = data
def u32(*v): return struct.pack('<%dI' % len(v), *v)

lines = re.sub(r'#.*', '', cfg)
for section, body in re.findall(r'^\[+(\w+)\]+\n(.*?)(?=^\[|\Z)', lines, re.M | re.S):
    for a in re.findall(r'=\s*(0x[0-9A-Fa-f]+)', body):
        if section in ('symbols', 'names', 'hook', 'function') and VA <= int(a, 0) < END: put(int(a, 0), b'\xc3')
for a in re.findall(r'\bsub_([0-9A-F]{8})\b', ''.join(p.read_text() for p in sorted(pathlib.Path(sys.argv[2]).glob('*.cpp')))):
    if VA <= int(a, 16) < END: put(int(a, 16), b'\xc3')

SWITCH, FIBER, A, B, COUNT, TOP = 0x12000, 0x12100, 0x13000, 0x13100, 0x13200, 0x14F00
def call(at, to): return b'\xe8' + struct.pack('<i', to - (at + 5))
# mov eax,[esp+4]; mov ecx,[esp+8]; push ebp,ebx,esi,edi; mov [ecx+8],esp; mov esp,[eax+8]; pop edi,esi,ebx,ebp; ret
put(SWITCH, bytes.fromhex('8b442404 8b4c2408 55 53 56 57 896108 8b6008 5f 5e 5b 5d c3'))
# loop: inc [COUNT]; push B; push A; call SWITCH; add esp,8; jmp loop
f = b'\xff\x05' + u32(COUNT) + b'\x68' + u32(B) + b'\x68' + u32(A)
f += call(FIBER + len(f), SWITCH) + b'\x83\xc4\x08'
put(FIBER, f + b'\xeb' + struct.pack('b', -(len(f) + 2)))
# push esi; mov esi,3; loop: push A; push B; call SWITCH; add esp,8; dec esi; jnz loop; mov eax,[COUNT]; pop esi; ret
e = b'\x56\xbe' + u32(3); top = len(e)
e += b'\x68' + u32(A) + b'\x68' + u32(B)
e += call(entry + len(e), SWITCH) + b'\x83\xc4\x08\x4e'
e += b'\x75' + struct.pack('b', top - (len(e) + 2)) + b'\xa1' + u32(COUNT) + b'\x5e\xc3'
put(entry, e)
put(A, bytes(TOP - A))
put(B + 8, u32(TOP - 20))
put(TOP - 20, u32(0, 0, 0, 0, FIBER))
thunk = END - 0x100
put(thunk, bytes(0x100))

def w(o, *v): struct.pack_into('<%dI' % len(v), head, o, *v)
head[:4] = b'XBEH'
w(0x104, BASE, HEAD, END - BASE); w(0x118, BASE + 0x200, 1, BASE + 0x400, 0, entry ^ 0xA8FC57AB)
w(0x130, 0x10000); w(0x158, thunk ^ 0x5B6D40B6)
w(0x208, int(re.search(r'^title = (\w+)', cfg, re.M)[1], 0))
w(0x400, 7, VA, END - VA, HEAD, END - VA, BASE + 0x500)  # writable, preloaded, executable
head[0x500:0x506] = b'.text\0'
open(sys.argv[3], 'wb').write(head + code)
