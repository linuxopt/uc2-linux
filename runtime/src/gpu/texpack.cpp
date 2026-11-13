// Texture dumps and HD texture packs (see texpack.h).
#include "gpu/texpack.h"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include <cctype>

#include <uc2rt/uc2fs.h>

#include "config.h"
#include "gpu/gfx_settings.h"
#include "log.h"

namespace uc2rt::gpu::texpack {
namespace {

namespace fs = std::filesystem;

std::string dump_dir() { return config().data_dir + "/dump/textures"; }
std::string pack_dir() { return config().data_dir + "/override/textures"; }

// ---- DXT decoding (for dumps) --------------------------------------------------

void rgb565(uint16_t c, uint8_t o[3]) {
  o[0] = uint8_t(((c >> 11) & 31) * 255 / 31);
  o[1] = uint8_t(((c >> 5) & 63) * 255 / 63);
  o[2] = uint8_t((c & 31) * 255 / 31);
}

// One 4x4 block's colours (RGBA) from a BC1 colour block; `bc1`: the 3-colour
// mode with transparent black is allowed (BC2/BC3 colour blocks never use it).
void colour_block(const uint8_t *b, bool bc1, uint8_t px[16][4]) {
  const uint16_t c0 = uint16_t(b[0] | b[1] << 8), c1 = uint16_t(b[2] | b[3] << 8);
  uint8_t pal[4][4];
  rgb565(c0, pal[0]);
  rgb565(c1, pal[1]);
  pal[0][3] = pal[1][3] = pal[2][3] = pal[3][3] = 255;
  if (c0 > c1 || !bc1) {
    for (int k = 0; k < 3; k++) {
      pal[2][k] = uint8_t((2 * pal[0][k] + pal[1][k]) / 3);
      pal[3][k] = uint8_t((pal[0][k] + 2 * pal[1][k]) / 3);
    }
  } else {
    for (int k = 0; k < 3; k++) pal[2][k] = uint8_t((pal[0][k] + pal[1][k]) / 2);
    pal[3][0] = pal[3][1] = pal[3][2] = pal[3][3] = 0;
  }
  const uint32_t idx = uint32_t(b[4] | b[5] << 8 | b[6] << 16 | uint32_t(b[7]) << 24);
  for (int i = 0; i < 16; i++) std::memcpy(px[i], pal[(idx >> (2 * i)) & 3], 4);
}

// Decodes a DXT1/3/5 level (w x h) to BGRA.
void decode_dxt(texture::Out o, const uint8_t *src, uint32_t w, uint32_t h, uint8_t *bgra) {
  const uint32_t bw = std::max(1u, (w + 3) / 4), bh = std::max(1u, (h + 3) / 4);
  const uint32_t bytes = o == texture::Out::BC1 ? 8 : 16;
  for (uint32_t by = 0; by < bh; by++)
    for (uint32_t bx = 0; bx < bw; bx++) {
      const uint8_t *b = src + (size_t(by) * bw + bx) * bytes;
      uint8_t px[16][4];
      if (o == texture::Out::BC1) {
        colour_block(b, true, px);
      } else {
        colour_block(b + 8, false, px);
        if (o == texture::Out::BC2) {
          for (int i = 0; i < 16; i++) px[i][3] = uint8_t(((b[i / 2] >> (4 * (i & 1))) & 15) * 17);
        } else {
          uint8_t a[8] = {b[0], b[1]};
          if (a[0] > a[1]) {
            for (int k = 1; k < 7; k++) a[k + 1] = uint8_t(((7 - k) * a[0] + k * a[1]) / 7);
          } else {
            for (int k = 1; k < 5; k++) a[k + 1] = uint8_t(((5 - k) * a[0] + k * a[1]) / 5);
            a[6] = 0;
            a[7] = 255;
          }
          uint64_t bits = 0;
          for (int k = 0; k < 6; k++) bits |= uint64_t(b[2 + k]) << (8 * k);
          for (int i = 0; i < 16; i++) px[i][3] = a[(bits >> (3 * i)) & 7];
        }
      }
      for (int i = 0; i < 16; i++) {
        const uint32_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
        if (x >= w || y >= h) continue;
        uint8_t *p = bgra + (size_t(y) * w + x) * 4;
        p[0] = px[i][2];
        p[1] = px[i][1];
        p[2] = px[i][0];
        p[3] = px[i][3];
      }
    }
}

bool write_tga(const std::string &path, uint32_t w, uint32_t h, const uint8_t *bgra) {
  const std::string tmp = path + ".part";
  FILE *f = std::fopen(tmp.c_str(), "wb");
  if (!f) return false;
  uint8_t hdr[18] = {};
  hdr[2] = 2;  // uncompressed true-colour
  hdr[12] = uint8_t(w), hdr[13] = uint8_t(w >> 8);
  hdr[14] = uint8_t(h), hdr[15] = uint8_t(h >> 8);
  hdr[16] = 32;
  hdr[17] = 0x28;  // 8 alpha bits, top-left origin
  bool ok = std::fwrite(hdr, 1, 18, f) == 18 && std::fwrite(bgra, 4, size_t(w) * h, f) == size_t(w) * h;
  ok = std::fclose(f) == 0 && ok;
  if (ok) ok = std::rename(tmp.c_str(), path.c_str()) == 0;
  if (!ok) std::remove(tmp.c_str());
  return ok;
}

// ---- DDS loading ---------------------------------------------------------------

uint32_t rd32(const uint8_t *p) { return uint32_t(p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24); }

bool load_dds(const std::string &path, Replacement *r) {
  FILE *f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  std::vector<uint8_t> b;
  std::fseek(f, 0, SEEK_END);
  const long n = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  if (n > 128) {
    b.resize(size_t(n));
    if (std::fread(b.data(), 1, b.size(), f) != b.size()) b.clear();
  }
  std::fclose(f);
  if (b.size() <= 128 || std::memcmp(b.data(), "DDS ", 4) != 0) return false;
  const uint32_t h = rd32(&b[12]), w = rd32(&b[16]), mips = rd32(&b[28]);
  const uint32_t pf_flags = rd32(&b[80]), fourcc = rd32(&b[84]), bits = rd32(&b[88]);
  const uint32_t rmask = rd32(&b[92]), amask = rd32(&b[104]);
  if (!w || !h || w > 8192 || h > 8192) return false;
  uint32_t block = 0;
  if (pf_flags & 0x4) {  // fourCC
    if (fourcc == 0x31545844u) r->out = texture::Out::BC1, block = 8;        // DXT1
    else if (fourcc == 0x33545844u) r->out = texture::Out::BC2, block = 16;  // DXT3
    else if (fourcc == 0x35545844u) r->out = texture::Out::BC3, block = 16;  // DXT5
    else return false;
  } else if ((pf_flags & 0x40) && bits == 32) {  // RGB(A), 32 bits
    r->out = texture::Out::BGRA8;
  } else {
    return false;
  }
  r->w = w;
  r->h = h;
  r->levels = std::max(1u, mips);
  size_t off = 128;
  r->data.clear();
  r->level_off.clear();
  for (uint32_t l = 0, lw = w, lh = h; l < r->levels; l++, lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2)) {
    const size_t sz = block ? size_t(std::max(1u, (lw + 3) / 4)) * std::max(1u, (lh + 3) / 4) * block
                            : size_t(lw) * lh * 4;
    if (off + sz > b.size()) {  // fewer levels than it says: keep the whole ones
      r->levels = l;
      break;
    }
    r->level_off.push_back(r->data.size());
    r->data.insert(r->data.end(), b.begin() + long(off), b.begin() + long(off + sz));
    off += sz;
  }
  if (!r->levels) return false;
  // 32-bit with red in the low byte (RGBA): to BGRA. No alpha mask: opaque.
  if (!block) {
    const bool rgba = rmask == 0x000000FFu;
    for (size_t i = 0; i + 3 < r->data.size(); i += 4) {
      if (rgba) std::swap(r->data[i], r->data[i + 2]);
      if (!amask) r->data[i + 3] = 255;
    }
  }
  return true;
}

// ---- The worker ----------------------------------------------------------------

struct DumpJob {
  uint64_t id;
  texture::Out out;
  uint32_t w, h;
  std::vector<uint8_t> level0;
};

struct State {
  std::mutex mu;
  std::condition_variable cv;
  std::deque<DumpJob> dumps;
  std::deque<uint64_t> loads;
  std::unordered_set<uint64_t> dumped;  // ids dumped or queued (this run, and found on disk)
  std::unordered_set<uint64_t> available;  // ids the pack has
  std::unordered_map<uint64_t, std::unique_ptr<Replacement>> loaded;  // null: failed
  std::unordered_set<uint64_t> requested;
  bool started = false;
  uint64_t n_dumped = 0, n_loaded = 0;
};

State &st() {
  static State &s = *new State;
  return s;
}

bool parse_id(const std::string &stem, uint64_t *id) {
  if (stem.size() != 16) return false;
  char *end = nullptr;
  *id = std::strtoull(stem.c_str(), &end, 16);
  return end && *end == '\0';
}

void worker() {
  State &s = st();
  for (;;) {
    DumpJob job{};
    uint64_t load = 0;
    bool have_dump = false, have_load = false;
    {
      std::unique_lock<std::mutex> lk(s.mu);
      s.cv.wait(lk, [&] { return !s.dumps.empty() || !s.loads.empty(); });
      if (!s.loads.empty()) {  // loads first: they are on screen
        load = s.loads.front();
        s.loads.pop_front();
        have_load = true;
      } else {
        job = std::move(s.dumps.front());
        s.dumps.pop_front();
        have_dump = true;
      }
    }
    if (have_load) {
      auto r = std::make_unique<Replacement>();
      const std::string path = pack_dir() + "/" + id_name(load) + ".dds";
      if (!load_dds(path, r.get())) {
        log("texpack: %s could not be read (DDS: DXT1, DXT3, DXT5 or 32-bit)", path.c_str());
        r.reset();
      }
      std::lock_guard<std::mutex> lk(s.mu);
      if (r) s.n_loaded++;
      s.loaded[load] = std::move(r);
      if (s.n_loaded % 100 == 1 && s.loaded[load])
        log("texpack: %llu replacements loaded", (unsigned long long)s.n_loaded);
    }
    if (have_dump) {
      std::vector<uint8_t> bgra;
      const uint8_t *px = job.level0.data();
      if (job.out != texture::Out::BGRA8) {
        bgra.resize(size_t(job.w) * job.h * 4);
        decode_dxt(job.out, job.level0.data(), job.w, job.h, bgra.data());
        px = bgra.data();
      }
      const bool ok = write_tga(dump_dir() + "/" + id_name(job.id) + ".tga", job.w, job.h, px);
      std::lock_guard<std::mutex> lk(s.mu);
      if (ok && ++s.n_dumped % 200 == 1)
        log("texpack: %llu textures dumped to %s", (unsigned long long)s.n_dumped, dump_dir().c_str());
    }
  }
}

// Called with s.mu held.
void start_locked(State &s) {
  if (s.started) return;
  s.started = true;
  std::error_code ec;
  if (packs_on()) {
    for (const auto &e : fs::directory_iterator(pack_dir(), ec)) {
      uint64_t id;
      if (e.path().extension() == ".dds" && parse_id(e.path().stem().string(), &id)) s.available.insert(id);
    }
    if (!s.available.empty()) log("texpack: %zu replacement textures in %s", s.available.size(), pack_dir().c_str());
  }
  if (dumping()) {
    fs::create_directories(dump_dir(), ec);
    for (const auto &e : fs::directory_iterator(dump_dir(), ec)) {
      uint64_t id;
      if (e.path().extension() == ".tga" && parse_id(e.path().stem().string(), &id)) s.dumped.insert(id);
    }
    log("texpack: dumping textures to %s (%zu there already)", dump_dir().c_str(), s.dumped.size());
  }
  std::thread(worker).detach();
}

// ---- The disc's texture files -------------------------------------------------
//
// An XPR1 file: "XPR1", total size, header size, resource count, then per
// resource the offsets (from byte 12) of its name and of its D3D header.
// A texture's header is Common (type in bits 16-18: 4), Data (from the end of
// the header), Lock, Format (the SET_TEXTURE_FORMAT word) and Size.

struct XprStats {
  size_t files = 0, textures = 0, written = 0, skipped = 0;
};

void dump_xpr(const std::string &path, const std::vector<uint8_t> &b, XprStats *st, FILE *names) {
  if (b.size() < 16 || std::memcmp(b.data(), "XPR1", 4) != 0) return;
  const uint32_t header = rd32(&b[8]), count = rd32(&b[12]);
  st->files++;
  for (uint32_t i = 0; i < count && 16 + 8 * (i + 1) <= header; i++) {
    const uint32_t name_off = rd32(&b[16 + 8 * i]) + 12, res = rd32(&b[20 + 8 * i]) + 12;
    if (res + 20 > header || name_off >= header) continue;
    const uint32_t common = rd32(&b[res]), data = rd32(&b[res + 4]), format = rd32(&b[res + 12]);
    if (((common >> 16) & 7) != 4) continue;  // not a texture
    st->textures++;
    texture::Desc d;
    if (!texture::describe_format(format, &d) || !eligible(d) || d.palette_len) {
      st->skipped++;
      continue;
    }
    const uint32_t size = texture::source_size(d);
    if (uint64_t(header) + data + size > b.size()) {
      st->skipped++;
      continue;
    }
    const uint8_t *src = b.data() + header + data;
    const uint64_t id = texture_id(d, content_hash(src, size), 0);
    std::string name;
    for (uint32_t k = name_off; k < header && b[k]; k++) name += char(b[k]);
    if (names)
      std::fprintf(names, "%s %s:%s %ux%u 0x%02x\n", id_name(id).c_str(), path.c_str(), name.c_str(), d.width,
                   d.height, d.format);
    const std::string out = dump_dir() + "/" + id_name(id) + ".tga";
    std::error_code ec;
    if (fs::exists(out, ec)) continue;
    std::vector<uint8_t> px;
    std::vector<size_t> offs;
    if (!texture::decode_bytes(d, src, nullptr, &px, &offs)) {
      st->skipped++;
      continue;
    }
    std::vector<uint8_t> top(px.begin(), px.begin() + long(offs.size() > 1 ? offs[1] : px.size()));
    if (d.out != texture::Out::BGRA8) {
      std::vector<uint8_t> bgra(size_t(d.width) * d.height * 4);
      decode_dxt(d.out, top.data(), d.width, d.height, bgra.data());
      top.swap(bgra);
    }
    if (write_tga(out, d.width, d.height, top.data())) st->written++;
  }
}

}  // namespace

uint64_t content_hash(const uint8_t *p, size_t n) {
  constexpr uint64_t K = 0xFF51AFD7ED558CCDull;
  uint64_t h[4] = {0x9E3779B97F4A7C15ull ^ n, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull};
  size_t i = 0;
  for (; i + 32 <= n; i += 32) {
    uint64_t v[4];
    std::memcpy(v, p + i, 32);
    for (int l = 0; l < 4; l++) {
      h[l] = (h[l] ^ v[l]) * K;
      h[l] ^= h[l] >> 32;
    }
  }
  uint64_t r = h[0] ^ (h[1] * 3) ^ (h[2] * 5) ^ (h[3] * 7);
  for (; i < n; i++) r = (r ^ p[i]) * 0x100000001B3ull;
  return r;
}

uint64_t texture_id(const texture::Desc &d, uint64_t content, uint64_t palette_hash) {
  const uint32_t meta[5] = {d.format, d.width, d.height, d.levels, d.palette_len};
  uint64_t m = 0xCBF29CE484222325ull;
  const auto *mb = reinterpret_cast<const uint8_t *>(meta);
  for (size_t i = 0; i < sizeof meta; i++) m = (m ^ mb[i]) * 0x100000001B3ull;
  return content ^ (m * 0x9E3779B97F4A7C15ull) ^ (palette_hash * 0xC2B2AE3D27D4EB4Full);
}

size_t dump_disc(Uc2Disc *disc) {
  std::error_code ec;
  fs::create_directories(dump_dir(), ec);
  FILE *names = std::fopen((dump_dir() + "/names.txt").c_str(), "w");
  XprStats st;
  struct Ctx {
    std::vector<std::string> files;
    std::string dir;
  };
  for (const char *dir : {"XboxTextures", "Textures"}) {
    Ctx c{{}, dir};
    uc2fs_list(disc, dir,
               [](void *u, const char *name, const Uc2FsStat *s) {
                 auto *cx = static_cast<Ctx *>(u);
                 const std::string n = name;
                 if (!s->is_dir && n.size() > 4) {
                   std::string ext = n.substr(n.size() - 4);
                   for (char &ch : ext) ch = char(std::tolower(static_cast<unsigned char>(ch)));
                   if (ext == ".xpr") cx->files.push_back(cx->dir + "/" + n);
                 }
                 return 0;
               },
               &c);
    for (const std::string &f : c.files) {
      Uc2FsStat s{};
      if (uc2fs_stat(disc, f.c_str(), &s) != 0 || s.size > (256u << 20)) continue;
      std::vector<uint8_t> b(s.size);
      if (uc2fs_read(disc, f.c_str(), 0, b.data(), s.size) != int64_t(s.size)) continue;
      dump_xpr(f, b, &st, names);
    }
  }
  if (names) std::fclose(names);
  log("texpack: %zu texture files, %zu textures, %zu written to %s (%zu not dumpable: paletted, cube, "
      "linear or volume)",
      st.files, st.textures, st.written, dump_dir().c_str(), st.skipped);
  return st.written;
}

std::string id_name(uint64_t id) {
  char b[17];
  std::snprintf(b, sizeof b, "%016llx", (unsigned long long)id);
  return b;
}

bool dumping() {
  static const bool on = [] {
    if (const char *e = std::getenv("UC2_TEXTURE_DUMP")) return std::strcmp(e, "0") != 0;
    return gfx_settings().texture_dump;
  }();
  return on;
}

bool packs_on() {
  static const bool on = [] {
    if (const char *e = std::getenv("UC2_TEXTURE_PACKS")) return std::strcmp(e, "0") != 0;
    return gfx_settings().texture_packs;
  }();
  return on;
}

bool eligible(const texture::Desc &d) {
  return !d.linear && !d.cube && d.depth == 1 && d.sign == 0 && d.width >= 8 && d.height >= 8;
}

void dump(uint64_t id, const texture::Desc &d, const std::vector<uint8_t> &data,
          const std::vector<size_t> &level_off) {
  if (!dumping() || level_off.empty()) return;
  State &s = st();
  std::lock_guard<std::mutex> lk(s.mu);
  start_locked(s);
  if (!s.dumped.insert(id).second) return;
  const size_t end = level_off.size() > 1 ? level_off[1] : data.size();
  DumpJob j{id, d.out, d.width, d.height, std::vector<uint8_t>(data.begin(), data.begin() + long(end))};
  if (s.dumps.size() < 4096) {
    s.dumps.push_back(std::move(j));
    s.cv.notify_one();
  }
}

bool has(uint64_t id) {
  if (!packs_on()) return false;
  State &s = st();
  std::lock_guard<std::mutex> lk(s.mu);
  start_locked(s);
  return s.available.count(id) != 0;
}

const Replacement *find(uint64_t id) {
  if (!packs_on()) return nullptr;
  State &s = st();
  std::lock_guard<std::mutex> lk(s.mu);
  start_locked(s);
  if (!s.available.count(id)) return nullptr;
  auto it = s.loaded.find(id);
  if (it != s.loaded.end()) {
    // UC2_TEXTURE_PACK_ONLY=opaque|alpha (diagnostics): only DXT1 or only
    // other replacements.
    static const char *only = std::getenv("UC2_TEXTURE_PACK_ONLY");
    if (only && it->second) {
      const bool opaque = it->second->out == texture::Out::BC1;
      if ((!std::strcmp(only, "opaque") && !opaque) || (!std::strcmp(only, "alpha") && opaque)) return nullptr;
    }
    return it->second.get();
  }
  if (s.requested.insert(id).second) {
    s.loads.push_back(id);
    s.cv.notify_one();
  }
  return nullptr;
}

}  // namespace uc2rt::gpu::texpack
