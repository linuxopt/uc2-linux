// Texture dumps and HD texture packs (Graphics tab: "Dump textures", "Load HD
// texture packs").
//
// A texture is known by its id: a hash of its bytes in guest memory (all
// levels), format, size and palette, so the same texture has the same id in
// every run, wherever the game puts it.
// - Dumping writes each ordinary 2D texture the game uses once, as
//   <data>/dump/textures/<id>.tga (32-bit, top level, DXT decoded).
// - A pack is a directory of <data>/override/textures/<id>.dds files (DXT1,
//   DXT3, DXT5 or 32-bit, any size, with or without mipmaps). A replacement
//   is read on a worker thread the first time its texture is used, and the
//   renderer swaps it in once it is ready, so no frame waits for the disk.
//   Replacements can be any size: 2D textures are addressed 0-1.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include <uc2rt/uc2fs.h>

#include "gpu/texture.h"

namespace uc2rt::gpu::texpack {

// [graphics] texture_dump (UC2_TEXTURE_DUMP=1) and texture_packs
// (UC2_TEXTURE_PACKS=0 turns them off).
bool dumping();
bool packs_on();

// Textures that can be dumped and replaced: 2D, swizzled or DXT, unsigned,
// 8x8 or larger (not render targets, rectangle, cube or volume textures).
bool eligible(const texture::Desc &d);

// Queues a dump of the decoded texture (as texture::decode made it), once
// per id.
void dump(uint64_t id, const texture::Desc &d, const std::vector<uint8_t> &data,
          const std::vector<size_t> &level_off);

struct Replacement {
  texture::Out out = texture::Out::BGRA8;
  uint32_t w = 0, h = 0, levels = 1;
  std::vector<uint8_t> data;
  std::vector<size_t> level_off;
};

// Whether the pack has a replacement for `id`.
bool has(uint64_t id);

// The replacement for `id` once it is loaded, else nullptr (the first call
// starts loading it). Stays valid for the run.
const Replacement *find(uint64_t id);

// "0123456789abcdef"
std::string id_name(uint64_t id);

// The hash of texture bytes the renderer checks every frame, and a texture's
// id from it (and its I8 palette's hash, 0 for none).
uint64_t content_hash(const uint8_t *p, size_t n);
uint64_t texture_id(const texture::Desc &d, uint64_t content, uint64_t palette_hash);

// Dumps every texture in the disc's texture files (XboxTextures and
// Textures, *.xpr) as a game run would, without playing: uc2-run
// --dump-textures. Returns the number written.
size_t dump_disc(::Uc2Disc *disc);

}  // namespace uc2rt::gpu::texpack
