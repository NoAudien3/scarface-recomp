# PS5 port (experimental)

Runs the recompiled game natively on a PS5 that can run homebrew. The game's code comes from your own copy when you
build; nothing from the game is in this repository. What you build contains code made from the game, so do not share it.

There are two builds:

| `build.sh` | Result | Drawing |
| --- | --- | --- |
| `-t title` | a folder to install, started from the home screen | on the GPU, with a Vulkan driver linked in |
| `-t ps5` (default) | an ELF for the console's ELF loader | on the CPU, far below full speed; for finding faults |

**State:** the title runs the real game on a PS5 Pro at up to 60 frames per second, with working saves. The payload has only
been built.

Wounded characters get blood on their clothes, as in the PlayStation 2 release: the Xbox game counts the wounds but never
draws them (`src/game/blood.cpp`, `sdk/runtime/gpu/wounds.h`). Only the Vulkan renderer draws it. This has been tested on
made up meshes, not in the game yet; lines with `blood:` in the log say what it found.

## Game files

You supply the game: a disc image (`.iso`) dumped from your own Xbox disc, or the files extracted from it. It is needed
in two places, and must be the same release in both:

| Where | What | Why |
| --- | --- | --- |
| Your computer | `scarface.iso`, or just its `default.xbe` | `build.sh -g` turns the game's code into the program |
| The console | `/data/scarface/game.iso`, or the extracted files with `/data/scarface/game/default.xbe` | the game's data |

Copy to the console with an FTP client, if your setup has an FTP server payload. The game starts from the extracted files
when both are there. The title also finds them in its own folder, as `/app0/game.iso` or `/app0/game/`, when there is
nothing in `/data/scarface`. Do not add game files to this repository.

## Installed title (Linux, or WSL on Windows)

1. Build the Vulkan driver and the packaging tool, once. `ps5/driver.sh` lists the packages it needs, takes some
   and prints the line for the next step: `ps5/driver.sh ~/ps5vulkan`
2. `export PS5_VULKAN=~/ps5vulkan/PS5_Vulkan`
3. `ps5/build.sh -t title -g /path/to/scarface.iso`
4. Copy the folder `out/title/PPSA77381` to `/data/homebrew/PPSA77381` on the console, and the game files as above.
5. The console has to be set up for fake-signed titles, and something there has to register the folder, such as
   ShadowMountPlus. Then start "Scarface-The World is Yours" from the home screen.

To try the console first, without the game: `ps5/build.sh -t check` makes `out/check/PPSA77382`, "Scarface port check",
from a made up image. Installed the same way, it tests memory, threads, the GPU driver, sound and the controller, says on
screen how each went, and logs to `/data/scarface/check`.

Logs are in `/data/scarface/logs`, saves in `/data/scarface/hdd`; if the title cannot write there, both are in its own
folder. The title runs at up to 60 fps, which the original never did (`docs/experimental-fps.md` has the risks); a file
or folder named `30fps` in `/data/scarface` turns that off. The name and id are in `ps5/title/param.json`; the icon is drawn by `ps5/title/icon.py`.

The driver is [PS5_Vulkan](https://github.com/mihawk-99/PS5_Vulkan), a port of Mesa's RADV, with the platform layer of its
payload SDK. Both are under the GPL (version 3 or later) in part, and `driver.sh` downloads them; nothing of them is in
this repository.

### PlayStation buttons and sharper textures

`ps5/hd/make_pack.py /path/to/scarface.iso --buttons-only` draws PlayStation buttons for the prompts; without
`--buttons-only` it also upscales the game's textures, which takes much longer. Copy `out/hd/textures` into
`/data/scarface` on the console. The pack is made from the game's art, so do not share it either.

## Payload (Linux, or WSL on Windows)

1. Install `clang lld cmake ninja-build git python3`.
2. Unpack [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk/releases/latest) and point to it:
   `export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk`
3. Build from your disc image, or from an extracted `default.xbe`:
   `ps5/build.sh -g /path/to/scarface.iso`

The result is `out/ps5/scarface.elf`. `config/game.toml` is for the release whose `default.xbe` has the SHA-1
`9367786d1b3bc9b35208a29a7ddca29487af0f5d`.

### Run

1. Copy the same image to `/data/scarface/game.iso` on the console, or its extracted files to `/data/scarface/game/`.
2. Send the ELF to the console's ELF loader: `$PS5_PAYLOAD_SDK/bin/prospero-deploy -h <PS5 address> -p 9021 out/ps5/scarface.elf`
3. Logs are in `/data/scarface/logs`, saves in `/data/scarface/hdd`.

Controls: cross A, circle B, square X, triangle Y, L1/R1 triggers, L2 white, R2 black (as the PS2 game has them), Options Start, touch pad Back.

## Vulkan renderer

`ps5/build.sh -t linux -r vulkan -g scarface.iso` builds the Linux harness with it: it takes over a display when no window
system holds it, and otherwise draws off screen. The harness has no sound and no controller, so it is for testing.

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
| `title.cpp`, `title/`, `driver.sh` | nothing: memory, stacks and packaging of the installed title |
| `backend.cpp`, `video.cpp`, `tiling.h` | Direct3D 12 renderer: the harness's CPU renderer, shown with VideoOut |
| `vulkan.cpp`, `spirv.cpp`, `draw_state.h`, `pass_shaders.h` | Direct3D 12 renderer: the Vulkan one, with `-r vulkan` |
| `audio.cpp` | XAudio2 |
| `pad.cpp`, `pad_map.h` | SDL3 controllers |
| `kbm_none.cpp` | keyboard and mouse |

Shared runtime changes: guest fibers outside Windows (`cpu/fibers.cpp`), 16 KB host pages and memory mapping
(`kernel/memory.cpp`). `build.sh -t linux` builds the headless harness from the same sources.

`ps5/tests/run.sh` tests without the game: tiling, pad mapping, memory, booting a made up image that switches fibers,
random shaders, and the Vulkan renderer's pictures against the CPU renderer's. With `PS5_VULKAN` set also the title: its
memory and threads on a PC model of the console's calls, and that it links and packages.

## When something goes wrong

Each start writes a log in `/data/scarface/logs`. A crash leaves a `_crash.txt` beside it that names the game's functions it
happened in, and a loading screen of more than 40 seconds a `_stuck.txt` with what each of the game's threads was doing.

## Everything in one folder

`ps5/all.sh` does every step and leaves one title folder with the textures in it as `textures.pack`; `Make-Scarface-PS5.bat`
starts it from Windows. The title reads `textures.pack` from its own folder, then from `/data/scarface`, and only without
either the files in `/data/scarface/textures/replacement`. An empty folder `/data/scarface/notextures` turns them all off.

`ps5/theme/make_theme.py` makes the music the home screen plays while the title is chosen, `sce_sys/snd0.at9`, from a
song on the disc or a file of yours. `at9enc.c` beside it writes the ATRAC9. ShadowMountPlus only registers it when it adds the title, so
a title that is on the home screen already has to be deleted there first.
