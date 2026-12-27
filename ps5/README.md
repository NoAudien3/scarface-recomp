# PS5 port (experimental)

Runs the recompiled game natively on a PS5 that can load homebrew payloads. The game's code comes from your own copy
when you build; nothing from the game is in this repository, and a built `scarface.elf` contains code made from it, so
do not share it.

**State:** builds and links. It has not been run on a console yet, and has not been built from the real game yet. The
default renderer draws on the CPU, so expect far less than full speed. A Vulkan renderer is written and tested on Linux,
but a PS5 build of it needs a Vulkan driver to link in, see below.

## Game files

You supply the game: a disc image (`.iso`) dumped from your own Xbox disc, or the files extracted from it. It is needed
in two places, and must be the same release in both:

| Where | What | Why |
| --- | --- | --- |
| Your computer | `scarface.iso`, or just its `default.xbe` | `build.sh -g` turns the game's code into the ELF |
| The console | `/data/scarface/game.iso`, or the extracted files with `/data/scarface/game/default.xbe` | the game's data |

Copy to the console with an FTP client, if your setup has an FTP server payload. The game starts from the extracted files
when both are there. Do not add game files to this repository.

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

## Vulkan renderer

`ps5/build.sh -t linux -r vulkan -g scarface.iso` builds the Linux harness with it: it takes over a display when no window
system holds it, and otherwise draws off screen. The harness has no sound and no controller, so it is for testing.

For the PS5, `-r vulkan` needs `PS5_VULKAN_LIB`, a static Vulkan 1.3 driver that exports `vk_icdGetInstanceProcAddr`.
[PS5_Vulkan](https://github.com/mihawk-99/PS5_Vulkan) is a port of Mesa's RADV that could serve. This has not been tried:
its driver is linked with its own script into an installed title, not into a payload ELF like this one, so the port has to
be packaged that way first.

| Variable | Effect |
| --- | --- |
| `XBE_RENDER_SCALE` | host pixels per console pixel; normally the output's height over the game's |
| `XBE_VK_HEIGHT` | at most this many lines on the display |
| `XBE_VK_OFFSCREEN` | set: do not open the display |
| `XBE_VK_DEBUG` | 1: Vulkan validation, 2: with synchronization checks |

## What is where

| File | Replaces on Windows |
| --- | --- |
| `main.cpp` | launcher and window |
| `backend.cpp`, `video.cpp`, `tiling.h` | Direct3D 12 renderer: the harness's CPU renderer, shown with VideoOut |
| `vulkan.cpp`, `spirv.cpp`, `draw_state.h`, `pass_shaders.h` | Direct3D 12 renderer: the Vulkan one, with `-r vulkan` |
| `audio.cpp` | XAudio2 |
| `pad.cpp`, `pad_map.h` | SDL3 controllers |
| `kbm_none.cpp` | keyboard and mouse |

Shared runtime changes: guest fibers outside Windows (`cpu/fibers.cpp`), 16 KB host pages and memory mapping
(`kernel/memory.cpp`). `build.sh -t linux` builds the headless harness from the same sources.

`ps5/tests/run.sh` tests without the game: tiling, pad mapping, memory, booting a made up image that switches fibers,
random shaders, and the Vulkan renderer's pictures against the CPU renderer's.

## Next

- First run on hardware: check shared memory, the 4 GB reservation and the load of a large ELF.
- Package the port as a title and link a Vulkan driver, for the GPU renderer.
