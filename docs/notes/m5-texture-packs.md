# M5 texture dumps and HD texture packs

The Graphics tab's "Dump textures" and "Load HD texture packs" (gpu/texpack.h).

## Ids

A texture is known by a 64-bit id: the hash the renderer already takes of its
bytes in guest memory (all levels), mixed with its format, size, level count
and (I8) palette. The same texture has the same id in every run and wherever
the game puts it. Render targets, rectangle (linear), cube and volume
textures, signed (bump) textures and textures under 8 pixels are left out, as
are textures whose memory keeps changing (movies).

## Dumping

- In a run (`[graphics] texture_dump`, `UC2_TEXTURE_DUMP=1`): each texture
  the game draws with is written once to `<data>/dump/textures/<id>.tga`
  (32-bit, top level, DXT decoded), on a worker thread.
- From the disc (`uc2-run --iso ... --game ... --dump-textures`): every
  texture in the disc's texture files (`XboxTextures/*.xpr`,
  `Textures/*.xpr`), in under a second, plus `names.txt` (id, file:name,
  size, NV2A colour format). The files are XPR1: "XPR1", total size, header size, resource
  count, then per resource the offsets (from byte 12) of its name and its
  D3D header (Common, Data from the end of the header, Lock, Format = the
  SET_TEXTURE_FORMAT word, Size). The ids match a run's: 212 of the 215
  textures an Aqueduct match drew were on the disc with the same id (the
  others are made at run time). The disc has 5,046 textures in 599 files,
  2,176 different ones; 69 are not dumpable (paletted, cube, linear).

## Packs

`<data>/override/textures/<id>.dds`: DXT1, DXT3, DXT5 or 32-bit, any size,
with or without mipmaps. The directory is listed once; a replacement is read
on the worker the first time its texture is drawn, and swapped in the next
frame it is ready, so no frame waits for the disk (a full staging buffer
defers it a frame). 2D textures are addressed 0-1, so any size works.

`scripts/build-texture-pack.py` makes a pack from the dumps with
Real-ESRGAN (realesrgan-ncnn-vulkan, x4plus model, on the GPU): colour through
the network with the texture's own opposite edges as padding (tiling textures
stay seamless), alpha through Lanczos, capped at 2048 pixels, saved as DXT1 or
DXT5 with mipmaps by ImageMagick. It skips textures already in the pack.
Lessons from black blotches on Aqueduct's mossy walls (UC2_TEXTURE_PACK_ONLY
and UC2_TEXTURE_PACK_LOG narrowed it down):
- Alpha is often not transparency: the bricks' alpha is a mask (0 over 17%
  of the texture) and the wall's pixel shader is T0 * T1 * T2, alpha unused.
- ImageMagick's own mipmaps weight colour by alpha, so where alpha is 0 the
  smaller levels came out black: blotches at a distance, none up close. The
  script now makes the mip chain itself, colour and alpha filtered apart.
- The colour under a cut-out (alpha only 0 and 255) is DXT1's transparent
  black; it is filled from the nearest visible texels before upscaling.
  Other alpha leaves the colour alone.
- Alpha is resized bilinearly, and DXT3 originals stay DXT3 (ImageMagick has
  no DXT3 encoder: its DXT5 colour blocks get explicit 4-bit alpha).
- Masks and weight maps (terrain TextureN, *alpha*, *mask*) skip the network:
  it turns their gradients into hard-edged blobs.
Lesson from Judgment's terrain drawing solid black:
- Its terrain blends layers by weight maps (TextureN). Texture3 keeps the
  weights in the colour channels and has alpha 0 everywhere.
- Pillow resizes RGBA images premultiplied, so wherever alpha is 0 the
  colour came out 0. The replacement held no weights at all, and the
  terrain lost every layer.
- Masks and weight maps are now resized colour and alpha apart.
- 134 replacements had colour under alpha 0 and were rebuilt: the terrain
  weight maps of every multi-layer terrain, most characters' team-colour
  masks, and some effect and HUD masks.
- A pack built before this fix has to have those rebuilt. Delete the
  replacements of the TextureN / *mask* / *alpha* textures and run the
  script again; it only redoes what is missing, and these skip
  Real-ESRGAN.
Nothing from the game is in the repository; each user makes the pack from
their own disc.
