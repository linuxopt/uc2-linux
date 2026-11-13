#include "gpu/texture.h"

#include <algorithm>
#include <cstring>
#include <set>

#include <uc2rt/guest.h>

#include "mem/guest_memory.h"

namespace uc2rt::gpu::texture {
namespace {

enum Kind { K_BGRA8, K_XRGB8, K_R5G6B5, K_A1R5G5B5, K_X1R5G5B5, K_A4R4G4B4, K_Y8, K_AY8, K_A8, K_A8Y8,
            K_ABGR8, K_RGBA8, K_BGRA_REV, K_I8, K_DXT1, K_DXT3, K_DXT5, K_G8B8, K_R6G5B5, K_NONE };

struct Fmt {
  Kind kind;
  uint8_t bpp;  // bytes per texel (0 for DXT)
  bool swizzled;
};

Fmt fmt_of(uint32_t f) {
  switch (f) {
    case 0x00: return {K_Y8, 1, true};
    case 0x01: return {K_AY8, 1, true};
    case 0x02: return {K_A1R5G5B5, 2, true};
    case 0x03: return {K_X1R5G5B5, 2, true};
    case 0x04: return {K_A4R4G4B4, 2, true};
    case 0x05: return {K_R5G6B5, 2, true};
    case 0x06: return {K_BGRA8, 4, true};
    case 0x07: return {K_XRGB8, 4, true};
    case 0x0B: return {K_I8, 1, true};
    case 0x0C: return {K_DXT1, 0, false};
    case 0x0E: return {K_DXT3, 0, false};
    case 0x0F: return {K_DXT5, 0, false};
    case 0x10: return {K_A1R5G5B5, 2, false};
    case 0x11: return {K_R5G6B5, 2, false};
    case 0x12: return {K_BGRA8, 4, false};
    case 0x13: return {K_Y8, 1, false};
    case 0x17: return {K_G8B8, 2, false};  // D3DFMT_LIN_V8U8
    case 0x27: return {K_R6G5B5, 2, true};  // D3DFMT_L6V5U5
    case 0x28: return {K_G8B8, 2, true};    // D3DFMT_V8U8
    case 0x19: return {K_A8, 1, true};
    case 0x1A: return {K_A8Y8, 2, true};
    case 0x1B: return {K_AY8, 1, false};
    case 0x1C: return {K_X1R5G5B5, 2, false};
    case 0x1D: return {K_A4R4G4B4, 2, false};
    case 0x1E: return {K_XRGB8, 4, false};
    case 0x1F: return {K_A8, 1, false};
    case 0x20: return {K_A8Y8, 2, false};
    case 0x3A: return {K_ABGR8, 4, true};
    case 0x3B: return {K_BGRA_REV, 4, true};
    case 0x3C: return {K_RGBA8, 4, true};
    case 0x40: return {K_BGRA_REV, 4, false};
    case 0x3F: return {K_ABGR8, 4, false};
    case 0x41: return {K_RGBA8, 4, false};
    default: return {K_NONE, 0, false};
  }
}

uint8_t expand5(uint32_t v) { return uint8_t((v << 3) | (v >> 2)); }
uint8_t expand6(uint32_t v) { return uint8_t((v << 2) | (v >> 4)); }
uint8_t expand4(uint32_t v) { return uint8_t(v * 17); }

// One texel to B, G, R, A.
void to_bgra(Kind k, const uint8_t *p, const uint8_t *palette, uint8_t *o) {
  switch (k) {
    case K_BGRA8: std::memcpy(o, p, 4); break;
    case K_XRGB8: std::memcpy(o, p, 3); o[3] = 255; break;
    case K_ABGR8: o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; o[3] = p[3]; break;  // bytes R, G, B, A
    case K_RGBA8: o[0] = p[1]; o[1] = p[2]; o[2] = p[3]; o[3] = p[0]; break;  // bytes A, B, G, R
    case K_BGRA_REV: o[0] = p[3]; o[1] = p[2]; o[2] = p[1]; o[3] = p[0]; break;  // bytes A, R, G, B
    case K_R5G6B5: {
      const uint32_t v = p[0] | (p[1] << 8);
      o[0] = expand5(v & 31); o[1] = expand6((v >> 5) & 63); o[2] = expand5(v >> 11); o[3] = 255;
      break;
    }
    case K_A1R5G5B5:
    case K_X1R5G5B5: {
      const uint32_t v = p[0] | (p[1] << 8);
      o[0] = expand5(v & 31); o[1] = expand5((v >> 5) & 31); o[2] = expand5((v >> 10) & 31);
      o[3] = k == K_X1R5G5B5 ? 255 : ((v >> 15) ? 255 : 0);
      break;
    }
    case K_A4R4G4B4: {
      const uint32_t v = p[0] | (p[1] << 8);
      o[0] = expand4(v & 15); o[1] = expand4((v >> 4) & 15); o[2] = expand4((v >> 8) & 15); o[3] = expand4(v >> 12);
      break;
    }
    case K_Y8: o[0] = o[1] = o[2] = p[0]; o[3] = 255; break;
    case K_AY8: o[0] = o[1] = o[2] = o[3] = p[0]; break;
    case K_A8: o[0] = o[1] = o[2] = 255; o[3] = p[0]; break;
    case K_A8Y8: o[0] = o[1] = o[2] = p[1]; o[3] = p[0]; break;
    case K_I8: std::memcpy(o, palette + 4 * p[0], 4); break;
    case K_G8B8: o[0] = p[0]; o[1] = p[1]; o[2] = 255; o[3] = 255; break;  // bump maps: U in blue, V in green
    case K_R6G5B5: {  // bump maps: U, V (5 bits) and luminance (6 bits)
      const uint32_t v = p[0] | (p[1] << 8);
      o[0] = expand5(v & 31); o[1] = expand5((v >> 5) & 31); o[2] = expand6(v >> 10); o[3] = 255;
      break;
    }
    default: std::memset(o, 0, 4); break;
  }
}

uint32_t log2u(uint32_t v) {
  uint32_t r = 0;
  while ((1u << r) < v) r++;
  return r;
}

const uint8_t *guest(uint32_t phys, uint32_t len) {
  phys &= 0x0FFFFFFFu;
  if (uint64_t(phys) + len > (128u << 20)) return nullptr;
  return uc2_mem + mem::KERNEL_WINDOW + phys;
}

void warn_format(uint32_t f) {
  static std::set<uint32_t> &seen = *new std::set<uint32_t>;
  if (seen.insert(f).second) log("gpu: texture format 0x%02x not supported yet", f);
}

}  // namespace

uint32_t swizzle_index3(uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d) {
  // Bits interleave x, y and z from bit 0 while each dimension has bits
  // left; the larger dimensions continue alone.
  uint32_t idx = 0, bit = 0;
  for (uint32_t m = 1; m < w || m < h || m < d; m <<= 1) {
    if (m < w) {
      if (x & m) idx |= 1u << bit;
      bit++;
    }
    if (m < h) {
      if (y & m) idx |= 1u << bit;
      bit++;
    }
    if (m < d) {
      if (z & m) idx |= 1u << bit;
      bit++;
    }
  }
  return idx;
}

uint32_t swizzle_index(uint32_t x, uint32_t y, uint32_t w, uint32_t h) { return swizzle_index3(x, y, 0, w, h, 1); }

bool describe(const KelvinState &s, unsigned stage, Desc *d) {
  const uint32_t control0 = s.tex(stage, 0x0c);
  if (!((control0 >> 30) & 1)) return false;  // disabled
  const uint32_t format = s.tex(stage, 0x04);
  *d = Desc{};
  d->offset = s.tex(stage, 0x00);
  d->format = (format >> 8) & 0xFF;
  const Fmt f = fmt_of(d->format);
  if (f.kind == K_NONE) {
    warn_format(d->format);
    return false;
  }
  d->cube = (format >> 2) & 1;
  const uint32_t dims = (format >> 4) & 0xF;
  d->levels = std::max(1u, (format >> 16) & 0xF);
  d->swizzled = f.swizzled;
  d->linear = !f.swizzled && f.kind != K_DXT1 && f.kind != K_DXT3 && f.kind != K_DXT5;
  if (d->linear) {
    const uint32_t rect = s.tex(stage, 0x1c);
    d->width = rect >> 16;
    d->height = rect & 0xFFFF;
    d->pitch = s.tex(stage, 0x10) >> 16;
    d->levels = 1;
  } else {
    d->width = 1u << ((format >> 20) & 0xF);
    d->height = 1u << ((format >> 24) & 0xF);
    d->depth = dims == 3 ? 1u << ((format >> 28) & 0xF) : 1;
    // A mip chain ends at 1x1.
    d->levels = std::min(d->levels, std::max({log2u(d->width), log2u(d->height), log2u(d->depth)}) + 1);
  }
  if (d->depth > 1 && (!f.bpp || d->cube)) {  // compressed volumes: not yet
    warn_format(0x100 | d->format);
    return false;
  }
  if (d->depth > 512) return false;
  if (!d->width || !d->height || d->width > 4096 || d->height > 4096) return false;
  d->out = f.kind == K_DXT1 ? Out::BC1 : f.kind == K_DXT3 ? Out::BC2 : f.kind == K_DXT5 ? Out::BC3 : Out::BGRA8;
  if (f.kind == K_I8) {
    const uint32_t pal = s.tex(stage, 0x20);
    d->palette = pal & ~63u;
    const uint32_t len = (pal >> 2) & 3;  // 256, 128, 64, 32 entries
    d->palette_len = 256u >> len;
  }
  if (d->out == Out::BGRA8) d->sign = s.tex(stage, 0x14) >> 28;
  return true;
}

void bias_signed(uint32_t sign, std::vector<uint8_t> *bgra) {
  uint8_t x[4] = {uint8_t(sign & 8 ? 0x80 : 0), uint8_t(sign & 4 ? 0x80 : 0), uint8_t(sign & 2 ? 0x80 : 0),
                  uint8_t(sign & 1 ? 0x80 : 0)};  // B, G, R, A
  if (!sign) return;
  for (size_t i = 0; i + 4 <= bgra->size(); i += 4)
    for (int c = 0; c < 4; c++) (*bgra)[i + c] ^= x[c];
}

namespace {
uint32_t level_bytes(const Desc &d, Fmt f, uint32_t w, uint32_t h, uint32_t z = 1) {
  if (f.bpp) return w * h * z * f.bpp;
  const uint32_t bw = std::max(1u, (w + 3) / 4), bh = std::max(1u, (h + 3) / 4);
  return bw * bh * (d.out == Out::BC1 ? 8 : 16);
}
}  // namespace

uint32_t source_size(const Desc &d) {
  const Fmt f = fmt_of(d.format);
  if (d.linear) return d.pitch * d.height;
  uint32_t total = 0;
  for (uint32_t l = 0, w = d.width, h = d.height, z = d.depth; l < d.levels;
       l++, w = std::max(1u, w / 2), h = std::max(1u, h / 2), z = std::max(1u, z / 2))
    total += level_bytes(d, f, w, h, z);
  if (d.cube) total = ((total + 127) & ~127u) * 6;
  return total;
}

bool decode(const Desc &d, std::vector<uint8_t> *out, std::vector<size_t> *level_off) {
  const uint8_t *src = guest(d.offset, source_size(d));
  if (!src) return false;
  const uint8_t *pal = nullptr;
  if (fmt_of(d.format).kind == K_I8 && !(pal = guest(d.palette, d.palette_len * 4))) return false;
  return decode_bytes(d, src, pal, out, level_off);
}

bool describe_format(uint32_t format, Desc *d) {
  *d = Desc{};
  d->format = (format >> 8) & 0xFF;
  const Fmt f = fmt_of(d->format);
  if (f.kind == K_NONE || (!f.swizzled && f.kind != K_DXT1 && f.kind != K_DXT3 && f.kind != K_DXT5)) return false;
  d->cube = (format >> 2) & 1;
  if (((format >> 4) & 0xF) != 2) return false;  // 2D (and cube) only
  d->swizzled = f.swizzled;
  d->width = 1u << ((format >> 20) & 0xF);
  d->height = 1u << ((format >> 24) & 0xF);
  d->levels = std::max(1u, (format >> 16) & 0xF);
  d->levels = std::min(d->levels, std::max(log2u(d->width), log2u(d->height)) + 1);
  if (d->width > 4096 || d->height > 4096) return false;
  d->out = f.kind == K_DXT1 ? Out::BC1 : f.kind == K_DXT3 ? Out::BC2 : f.kind == K_DXT5 ? Out::BC3 : Out::BGRA8;
  if (f.kind == K_I8) d->palette_len = 256;
  return true;
}

bool decode_bytes(const Desc &d, const uint8_t *src, const uint8_t *pal, std::vector<uint8_t> *out,
                  std::vector<size_t> *level_off) {
  const Fmt f = fmt_of(d.format);
  uint8_t palette[256 * 4] = {};
  if (f.kind == K_I8) {
    if (!pal) return false;
    std::memcpy(palette, pal, d.palette_len * 4);
  }
  out->clear();
  level_off->clear();
  if (d.linear) {
    level_off->push_back(0);
    out->resize(size_t(d.width) * d.height * 4);
    for (uint32_t y = 0; y < d.height; y++)
      for (uint32_t x = 0; x < d.width; x++)
        to_bgra(f.kind, src + y * d.pitch + x * f.bpp, palette, out->data() + (size_t(y) * d.width + x) * 4);
    bias_signed(d.sign, out);
    return true;
  }
  const uint32_t faces = d.cube ? 6 : 1;
  uint32_t face_size = 0;
  for (uint32_t l = 0, w = d.width, h = d.height, z = d.depth; l < d.levels;
       l++, w = std::max(1u, w / 2), h = std::max(1u, h / 2), z = std::max(1u, z / 2))
    face_size += level_bytes(d, f, w, h, z);
  const uint32_t face_stride = d.cube ? (face_size + 127) & ~127u : face_size;
  for (uint32_t face = 0; face < faces; face++) {
    const uint8_t *p = src + face * face_stride;
    for (uint32_t l = 0, w = d.width, h = d.height, zd = d.depth; l < d.levels;
         l++, w = std::max(1u, w / 2), h = std::max(1u, h / 2), zd = std::max(1u, zd / 2)) {
      level_off->push_back(out->size());
      const uint32_t n = level_bytes(d, f, w, h, zd);
      if (!f.bpp) {  // DXT: blocks as they are
        out->insert(out->end(), p, p + n);
      } else {
        const size_t base = out->size();
        out->resize(base + size_t(w) * h * zd * 4);
        uint8_t *o = out->data() + base;
        for (uint32_t z = 0; z < zd; z++)
          for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++)
              to_bgra(f.kind, p + size_t(swizzle_index3(x, y, z, w, h, zd)) * f.bpp, palette,
                      o + ((size_t(z) * h + y) * w + x) * 4);
      }
      p += n;
    }
  }
  if (f.bpp) bias_signed(d.sign, out);
  return true;
}

}  // namespace uc2rt::gpu::texture
