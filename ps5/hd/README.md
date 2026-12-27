# Sharper textures and PlayStation buttons

`make_pack.py` makes a texture pack from the player's own Xbox disc image. Run it with no arguments for its options.

- `out/hd/buttons.png` shows each button picture beside the one it replaces, `out/hd/not_changed.png` what else has a
  button-like name.
- Copy `out/hd/textures` into `/data/scarface`, so that the console has `/data/scarface/textures/replacement`. Delete that
  folder to have the game's own pictures back.
- `ps5/texturepack.cpp` loads it: DDS files with DXT1, DXT3, DXT5, BC7 or 32-bit pixels, up to 4096 a side, named as the
  Windows app names them. Up to 2 GB are on the GPU at a time; past that the game's own textures are drawn.
- With a folder `/data/scarface/textures/dumps`, each texture the game draws and the pack lacks is written there once.
