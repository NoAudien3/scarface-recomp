# Scarface: The World Is Yours PS5 Port

The original Xbox game, recompiled to run natively on a Jailbroken PS5. This is a fork of
[efm-games/scarface-recomp](https://github.com/efm-games/scarface-recomp)


> [!IMPORTANT]
> There is no ready-made game to download here. A finished build contains the game's own code, so everyone makes theirs
> from their own Xbox copy.

## What works

- Runs on a PS5 at up to 4K and 60 fps
- PlayStation button prompts
- Optional sharper textures, made from your own disc
- Experimental: blood on wounded characters' clothes, which the Xbox version never drew

Tested on one PS5 Pro (firmware 14.40, ShadowMountPlus). Other consoles and setups may work, but nobody has tried them yet.

## What you need

- A Jailbroken PS5, with ShadowMountPlus and a way to copy files to it, such as FTP
- Your own Xbox copy of the game as a disc image, called `scarface.iso`
- A 64-bit PC with Windows 10 or 11, or Linux, and plenty of free disk space

## Tutorial
Either download PPSA77381.zip and scroll it to /data/homebrew/ or build it yourself below
::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::
VVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVVV

### The easy way: one file on Windows

1. Install Ubuntu (step 1 below), and put `scarface.iso` in your Downloads folder. For the Remastered Project's textures, put
   its extracted folder there too.
2. Download [Make-Scarface-PS5.bat](https://github.com/NoAudien3/scarface-recomp/raw/main/Make-Scarface-PS5.bat) and
   double-click it.

It installs the tools, makes the textures and the home screen music, builds the game, and leaves one folder, `PPSA77381`, with everything in it. It can
also copy it to the PS5 over FTP. Double-click it again for updates. It asks once
which song from your disc the home screen plays; a song of yours named `theme` (mp3, m4a, wav, flac) in Downloads goes before those. Or do it by hand:

Every grey box is pasted into the Ubuntu window. On Linux, skip step 1.

### 1. Install Ubuntu on Windows

Open **PowerShell** as administrator, run this, and restart the PC if it asks:

```powershell
wsl --install -d Ubuntu-24.04
```

Then open **Ubuntu** from the Start menu and choose a user name and password. The password stays invisible while you type.

### 2. Install the tools

```bash
sudo apt update
sudo apt install -y git curl make cmake build-essential clang lld clang-18 lld-18 llvm-18-dev libclang-18-dev \
  libclang-cpp18-dev libclc-18-dev libclang-rt-18-dev libllvmspirvlib-18-dev llvm-spirv-18 spirv-tools \
  glslang-tools bison flex ninja-build python3-mako python3-yaml python3-pil python3-numpy rsync unzip wget \
  pkg-config pipx bsdextrautils
pipx install meson
pipx ensurepath
```

On Ubuntu 26.04 also run `sudo apt install -y spirv-tools-dev`. Then **close the Ubuntu window and open it again**.

### 3. Download the port and build the graphics driver

You do this once. It is quiet for a long time, so leave the window open.

```bash
git clone https://github.com/NoAudien3/scarface-recomp ~/scarface-recomp
cd ~/scarface-recomp
ps5/driver.sh ~/ps5vulkan
```

It is done when the last line starts with `export PS5_VULKAN=`.

### 4. Build the game

Put `scarface.iso` in your Windows Downloads folder. In the second line, change `YOURNAME` to your Windows user name:

```bash
cd ~/scarface-recomp
ISO=/mnt/c/Users/YOURNAME/Downloads/scarface.iso
export PS5_VULKAN=~/ps5vulkan/PS5_Vulkan
ps5/build.sh -t title -g "$ISO"
```

It is done when it says `built` and a path ending in `PPSA77381`.

### 5. Make the PlayStation buttons

In the same window:

```bash
python3 ps5/hd/make_pack.py "$ISO" --buttons-only
```

For sharper textures too, run it again without `--buttons-only`. That takes much longer; you can stop it and carry on later.

### 6. Copy everything to the PS5

These two lines open the folders in Windows:

```bash
(cd ~/scarface-recomp/out/title && explorer.exe .)
(cd ~/scarface-recomp/out/hd && explorer.exe .)
```

| Copy this | To this place on the PS5 |
| --- | --- |
| the folder `PPSA77381` | `/data/homebrew/PPSA77381` |
| the file `textures.pack` | `/data/scarface/textures.pack` |
| your `scarface.iso`, renamed to `game.iso` | `/data/scarface/game.iso` |

Use the same disc image you built with, and let it finish copying.

### 7. Play

Load your homebrew setup and ShadowMountPlus, then start **Scarface-The World is Yours** from the home screen.

### PS2 buttons

With a PS2 disc of the game as well, the double-click file takes the button and controller pictures, and the buttons' names, from
it. Put its `.iso` in Downloads beside the Xbox one (any name with "scarface" in it), or type the DVD drive's letter when it asks.
Without one, the port draws its own. The game itself still comes from the Xbox disc.

### Picture

The PS5 draws objects, trees, bushes and levels of detail half as far again as the Xbox, through thinner fog, with 16x anisotropic filtering and
smoothed edges. Empty folders in `/data/scarface` change that: `farview` doubles the original's distance, `normalview` keeps it,
`supersampling` draws at 150% of the TV's resolution (heavy), `noantialiasing` leaves edges as they are.

## Controls

The Xbox buttons are on the matching PlayStation ones: cross is A, circle B, square X, triangle Y. L1 and R1 are the triggers (lock on
and fire, as on the PS2), L2 is white, R2 black, Options is Start and the touch pad is Back.

## When something goes wrong

| Problem | What to do |
| --- | --- |
| `ps5/build.sh: No such file or directory` | You are in the wrong folder: run `cd ~/scarface-recomp` first |
| `set PS5_VULKAN to the PS5_Vulkan folder` | Run `export PS5_VULKAN=~/ps5vulkan/PS5_Vulkan`, needed in every new window. If it still says so, step 3 did not finish |
| `clang and LLVM 18 are missing` | Run step 2 again and look for errors in it |
| `spirv-tools found: NO` | `sudo apt install -y spirv-tools-dev` |
| The driver build stopped half-way | Run `ps5/driver.sh ~/ps5vulkan` again; it keeps what it downloaded |
| `... is not a disc image this can read` | The image is damaged or is not an Xbox disc |
| You cannot find what was built | It is inside Ubuntu, not in a Windows folder: use the lines in step 6 |
| The game does not start | Your release may differ. `bash ps5/check_release.sh out/title/default.xbe` tells. Also check that `game.iso` is the image you built with |
| Crashes, missing buildings or slowness since the longer view distance | Make an empty folder `/data/scarface/normalview` for the original distance |
| 60 fps causes trouble | Make an empty folder `/data/scarface/30fps` on the PS5 for the original speed |

To try your console without the game, run `ps5/build.sh -t check` and copy `out/check/PPSA77382` to `/data/homebrew`. It tests
the graphics, sound and controller.

Still stuck? The logs are in `/data/scarface/logs`, saves in `/data/scarface/hdd`. Technical details are in
[ps5/README.md](ps5/README.md).

## Updating

```bash
cd ~/scarface-recomp
git pull
```

Then do steps 4 to 6 again. The driver and the disc image stay as they are, and so do your saves.

## Credits

- [efm-games/scarface-recomp](https://github.com/efm-games/scarface-recomp): the Windows port this is built on
- [Xbox XBE Recomp](https://github.com/TGP482/XboxXBE-Recomp): recompiler and runtime
- [PS5_Vulkan](https://github.com/mihawk-99/PS5_Vulkan) by mihawk-99: the PS5's graphics driver
- [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk): the tools that build for the PS5
- [Scarface File Explorer](https://github.com/scarface-decomp/scarface-file-explorer): reads the disc for the texture pack
- The port made by: NoAudien3

*Scarface: The World Is Yours* is a trademark of its respective owners. This is a non-commercial fan project and is not
affiliated with or endorsed by them.
