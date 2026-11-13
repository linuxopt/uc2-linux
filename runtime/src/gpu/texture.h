// NV2A texture formats to upload-ready images.
//
// Swizzled textures are stored in Morton (Z) order, mip levels one after the
// other; linear ("image") textures have a pitch and one level and are
// addressed in texels. Everything except DXT is converted to B8G8R8A8; DXT
// stays compressed (BC1-3).
#pragma once
#include <cstdint>
#include <vector>

#include "gpu/kelvin.h"

namespace uc2rt::gpu::texture {

enum class Out { BGRA8, BC1, BC2, BC3 };

struct Desc {
  uint32_t offset = 0;  // physical address
  uint32_t format = 0;  // NV097_SET_TEXTURE_FORMAT_COLOR_*
  uint32_t width = 0, height = 0, depth = 1, levels = 1;
  uint32_t pitch = 0;   // linear textures
  bool linear = false, cube = false, swizzled = false;
  Out out = Out::BGRA8;
  uint32_t palette = 0, palette_len = 0;  // I8 textures
  // Channels SET_TEXTURE_FILTER marks signed (bit 0 A, 1 R, 2 G, 3 B). They
  // are uploaded biased (two's complement + 0x80) so filtering stays right
  // across zero; the pixel shader takes the bias off.
  uint32_t sign = 0;
};

// Signed channels: the bias the pixel shader removes (B8G8R8A8 only).
void bias_signed(uint32_t sign, std::vector<uint8_t> *bgra);

// The texture bound to `stage`; false when it is disabled or its format is
// not supported (logged once per format).
bool describe(const KelvinState &s, unsigned stage, Desc *d);

// Bytes of guest memory the texture occupies (all levels and faces).
uint32_t source_size(const Desc &d);

// Decodes all levels (and cube faces: face-major, then levels). `level_off`
// receives each subresource's offset into `out`.
bool decode(const Desc &d, std::vector<uint8_t> *out, std::vector<size_t> *level_off);
// The same from texture bytes and an I8 texture's palette (B, G, R, A
// entries) held elsewhere, such as a texture file read from the disc.
bool decode_bytes(const Desc &d, const uint8_t *src, const uint8_t *palette, std::vector<uint8_t> *out,
                  std::vector<size_t> *level_off);

// The description of a 2D or cube texture from its SET_TEXTURE_FORMAT word
// (as an Xbox D3D texture header holds it); false for unsupported formats.
bool describe_format(uint32_t format, Desc *d);

// Morton-order index of texel (x, y) in a w x h (powers of two) image.
uint32_t swizzle_index(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
uint32_t swizzle_index3(uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d);

}  // namespace uc2rt::gpu::texture
