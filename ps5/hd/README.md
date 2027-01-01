# Sharper textures and PlayStation buttons

`make_pack.py` makes a texture pack from the player's own Xbox disc image. Run it with no arguments for its options.

- `out/hd/buttons.png` shows each button picture beside the one it replaces, `out/hd/not_changed.png` what else has a
  button-like name.
- Copy `out/hd/textures` into `/data/scarface`, so that the console has `/data/scarface/textures/replacement`. Delete that
  folder to have the game's own pictures back.
- `--ps2 DISC` takes the buttons and controllers from a PS2 disc image, or a folder with its files: a picture at the same place
  in the same file, or of the same name, or of the same button. Prompt fonts are used only when their face buttons turn out to
  be in the same order. `out/hd/words.txt` has the disc's names of the buttons, for the title's folder.
- `ps5/texturepack.cpp` loads it: DDS files with DXT1, DXT3, DXT5, BC7 or 32-bit pixels, up to 4096 a side, named as the
  Windows app names them. Up to 2 GB are on the GPU at a time; past that the game's own textures are drawn.
- With a folder `/data/scarface/textures/dumps`, each texture the game draws and the pack lacks is written there once.
