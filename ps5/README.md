# PS5 port (experimental)

Runs the recompiled game natively on a PS5 that can load homebrew payloads. The game's code comes from your own copy
when you build; nothing from the game is in this repository, and a built `scarface.elf` contains code made from it, so
do not share it.

**State:** builds and links. It has not been run on a console yet, and has not been built from the real game yet. The
renderer draws on the CPU, so expect far less than full speed until a GPU renderer exists.

## Build (Linux, or WSL on Windows)

1. Install `clang lld cmake ninja-build git python3`.
2. Unpack [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk/releases/latest) and point to it:
   `export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk`
3. Build from your disc image, or from an extracted `default.xbe`:
   `ps5/build.sh -g /path/to/scarface.iso`

The result is `out/ps5/scarface.elf`. `config/game.toml` is for the release whose `default.xbe` has the SHA-1
`9367786d1b3bc9b35208a29a7ddca29487af0f5d`.

## Run

1. Copy the same image to `/data/scarface/game.iso` on the console, or its extracted files to `/data/scarface/game/`.
2. Send the ELF to the console's ELF loader: `$PS5_PAYLOAD_SDK/bin/prospero-deploy -h <PS5 address> -p 9021 out/ps5/scarface.elf`
3. Logs are in `/data/scarface/logs`, saves in `/data/scarface/hdd`.

Controls: cross A, circle B, square X, triangle Y, L1 white, R1 black, L2/R2 triggers, Options Start, touch pad Back.

## What is where

| File | Replaces on Windows |
| --- | --- |
| `main.cpp` | launcher and window |
| `backend.cpp`, `video.cpp`, `tiling.h` | Direct3D 12 renderer: the harness's CPU renderer, shown with VideoOut |
| `audio.cpp` | XAudio2 |
| `pad.cpp`, `pad_map.h` | SDL3 controllers |
| `kbm_none.cpp` | keyboard and mouse |

Shared runtime changes: guest fibers outside Windows (`cpu/fibers.cpp`), 16 KB host pages and memory mapping
(`kernel/memory.cpp`). `build.sh -t linux` builds the headless harness from the same sources.

`ps5/tests/run.sh` tests without the game: tiling, pad mapping, memory, and booting a made up image that switches fibers.

## Next

- First run on hardware: check shared memory, the 4 GB reservation and the load of a large ELF.
- A GPU renderer behind `gpu::Backend`.
