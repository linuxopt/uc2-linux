#include "hw/apu.h"

#include <SDL3/SDL.h>
#include <uc2rt/guest.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "kernel/objects.h"
#include "mem/guest_memory.h"

namespace uc2rt::hw::apu {
namespace {

// ---- Registers (offsets from BASE) -----------------------------------------------
constexpr uint32_t ISTS = 0x1000, IEN = 0x1004, FENADDR = 0x115C, VPVADDR = 0x202C, VPSGEADDR = 0x2030, VPSSLADDR = 0x2034;
constexpr uint32_t METHODS = 0x20000;  // the voice processor's method port (NV1BA0 PIO)
// DirectSound's sync with the front end (0x2f9311, at the start of each pass
// over the voice notifications): it writes a counter to FESEMDATA and waits,
// up to 100 x 1 us, for the hardware to store it at FESEMADDR.
constexpr uint32_t FESEMADDR = 0x1324, FESEMDATA = 0x1334;
// The setup engine's sequencer: SECTL's XCNTMODE (bits 3-4) runs it, XGSCNT
// counts the samples it has made, and each time the count reaches SSL (the
// sample limit) it raises ISTS bit 3. DirectSound programs SSL to 2048 and
// services its streams on that interrupt, handing the voices their next
// packets.
constexpr uint32_t SECTL = 0x2000, SSL = 0x2008, XGSCNT = 0x200C, SECTL_XCNTMODE = 0x18;
// The front end. A voice that went inactive while still linked in a voice
// list is reported to DirectSound by a trap: FECTL's method mode becomes
// TRAPPED, FEDECMETH = SE2FE_IDLE_VOICE, FEDECPARAM = the voice, ISTS bit 4.
// DirectSound's handler unlinks and frees the voice and resumes the front
// end (FECTL). Methods written meanwhile wait in the FIFO.
constexpr uint32_t FECTL = 0x1100, FEAV = 0x1118, FEDECMETH = 0x1300, FEDECPARAM = 0x1304, FETFORCE1 = 0x1504;
constexpr uint32_t FECTL_MODE = 0xE0, FECTL_TRAPPED = 0xE0, FECTL_REASON = 0xF00, FECTL_REQUESTED = 0xF00;
constexpr uint32_t FETFORCE1_IDLE_VOICE = 1u << 15, SE2FE_IDLE_VOICE = 0x8000;
// Voice list tops: 2D, 3D, multipass (selected by FEAV bits 16-17, 1-3).
constexpr uint32_t TVL[3] = {0x2054, 0x2060, 0x206C};

// ---- Methods (offsets in the method port) -------------------------------------------
enum : uint32_t {
  M_SET_ANTECEDENT_VOICE = 0x120, M_VOICE_ON = 0x124, M_VOICE_OFF = 0x128, M_VOICE_RELEASE = 0x12C,
  M_VOICE_PAUSE = 0x140, M_SET_CURRENT_SSL = 0x190, M_SET_SUBMIX_HEADROOM = 0x200, M_SET_HRTF_HEADROOM = 0x280,
  M_SET_CURRENT_VOICE = 0x2F8, M_SET_VOICE_SSL_A = 0x320, M_SET_VOICE_SSL_B = 0x35C, M_SET_VOICE_TAR_PITCH = 0x37C,
  M_SET_VOICE_BUF_BASE = 0x3A0, M_SET_VOICE_BUF_LBO = 0x3A4, M_SET_VOICE_BUF_CBO = 0x3D8,
  M_SET_VOICE_BUF_EBO = 0x3DC, M_SSL_SEGMENT = 0x600,  // offset / length pairs up to 0x7FF
};

// ---- Voice records (0x80 bytes each in VPV memory) ---------------------------------------
enum : uint32_t {
  V_CFG_VBIN = 0x00, V_CFG_FMT = 0x04, V_BUF_BASE = 0x20, V_BUF_LBO = 0x24, V_PAR_STATE = 0x54,
  V_PAR_OFFSET = 0x58, V_PAR_NEXT = 0x5C, V_TAR_VOLA = 0x60, V_TAR_VOLB = 0x64, V_TAR_VOLC = 0x68,
  V_TAR_PITCH_LINK = 0x7C, VOICE_SIZE = 0x80,
};
constexpr uint32_t FMT_PERSIST = 1u << 23, FMT_STREAM = 1u << 24, FMT_LOOP = 1u << 25, FMT_STEREO = 1u << 27;
constexpr uint32_t STATE_PAUSED = 1u << 18, STATE_NEW = 1u << 20, STATE_ACTIVE = 1u << 21;
constexpr uint32_t MAX_VOICES = 256, RATE = 48000, FRAME = 32;
// The mix's overall level: the hardware mixes with headroom; summed voices
// otherwise clip.
constexpr float MASTER_GAIN = 0.8f;

// Methods that write a voice field directly: method -> field (mask).
struct Field { uint32_t method, offset, mask; };
constexpr Field FIELDS[] = {
    {0x300, 0x00, ~0u}, {0x304, 0x04, ~0u}, {0x308, 0x08, ~0u}, {0x30C, 0x0C, ~0u}, {0x310, 0x10, ~0u},
    {0x314, 0x14, ~0u}, {0x318, 0x18, ~0u}, {0x31C, 0x1C, 0xFFFFu}, {0x360, 0x60, ~0u}, {0x364, 0x64, ~0u},
    {0x368, 0x68, ~0u}, {0x36C, 0x6C, ~0u}, {0x374, 0x74, ~0u}, {0x378, 0x78, ~0u},
    {M_SET_VOICE_TAR_PITCH, V_TAR_PITCH_LINK, 0xFFFF0000u}, {M_SET_VOICE_BUF_BASE, V_BUF_BASE, 0xFFFFFFu},
    {M_SET_VOICE_BUF_LBO, V_BUF_LBO, 0xFFFFFFu}, {M_SET_VOICE_BUF_CBO, V_PAR_OFFSET, 0xFFFFFFu},
    {M_SET_VOICE_BUF_EBO, V_PAR_NEXT, 0xFFFFFFu},
};

// Host-side voice state the hardware keeps internally.
struct Voice {
  bool on = false;
  double frac = 0;              // position between samples
  uint32_t ssl_base[2] = {}, ssl_count[2] = {};
  uint32_t ssl_index = 0, ssl_seg = 0;
  bool idle_notified = false;  // a persistent stream told DirectSound it has no data
  // ADPCM: the decoded block and its index.
  int32_t adpcm_block = -1;
  int16_t adpcm[2][65] = {};
};

std::mutex &g_mu = *new std::mutex;
Voice g_voices[MAX_VOICES];
uint32_t g_current = 0, g_ssl_base_page = 0;
uint32_t g_submix_headroom[32] = {};
SDL_AudioStream *g_out = nullptr;
std::atomic<bool> g_running{false};
// The interrupt status (write 1 to clear) and whether an interrupt is due.
uint32_t g_ists = 0;
bool g_irq_due = false;
constexpr uint32_t ISTS_GINTSTS = 1, ISTS_SSLINTSTS = 0x08, ISTS_FETINTSTS = 0x10, ISTS_FENINTSTS = 0x20,
                   ISTS_FEVINTSTS = 0x40;
bool g_trapped = false;
uint64_t g_reports = 0;  // idle-voice reports (diagnostics)                                    // an idle-voice trap is pending
std::vector<std::pair<uint32_t, uint32_t>> g_fifo;         // methods written while trapped
const bool g_idle_reports = [] {
  const char *v = std::getenv("UC2_APU_IDLE_TRAP");
  return !(v && *v == '0');
}();
uint32_t g_sample_count = 0;  // XGSCNT
uint32_t reg(uint32_t off);

// Advances the sequencer by one frame (g_mu held): the sample-limit interrupt.
void sequencer_frame(uint32_t samples) {
  if (!(reg(SECTL) & SECTL_XCNTMODE)) return;
  g_sample_count += samples;
  const uint32_t limit = reg(SSL) & 0xFFFFFFu;
  if (limit && g_sample_count >= limit) {
    g_sample_count %= limit;
    g_ists |= ISTS_GINTSTS | ISTS_SSLINTSTS;
    M32(BASE + ISTS) = g_ists;
    if (reg(IEN) & ISTS_SSLINTSTS) g_irq_due = true;
  }
  M32(BASE + XGSCNT) = g_sample_count;
}
constexpr uint32_t VECTOR = 0x30 + 5;  // IRQ 5

// ---- Diagnostics -------------------------------------------------------------
struct Seen {
  uint64_t count = 0;
  std::vector<uint32_t> values;
};
std::mutex &g_log_mu = *new std::mutex;
std::map<uint32_t, Seen> &g_seen = *new std::map<uint32_t, Seen>;
// UC2_APU_LOG=1 logs voices and the first stream events; 2 logs every one.
const int g_logging = [] {
  const char *v = std::getenv("UC2_APU_LOG");
  return v ? std::atoi(v) : 0;
}();
bool log_event(int &shown, int cap) { return g_logging >= 2 || (g_logging && shown++ < cap); }

// The encoder DSP's program keeps this word of its memory at 0xCCCCCC while
// it runs; DirectSound resets the DSP (with a 10 ms stall) whenever it finds
// anything else (0x2f975b). The runtime mixes the output itself rather than
// running the DSP's code, so the "program" is always running.
constexpr uint32_t EP_HEARTBEAT = 0xFE85A018u, EP_ALIVE = 0x00CCCCCCu;

// ---- Guest memory helpers ------------------------------------------------------
uint32_t reg(uint32_t off) { return M32(BASE + off); }
bool phys_ok(uint32_t phys, uint32_t len) { return uint64_t(phys) + len <= mem::phys_bytes(); }
uint32_t voice_va(uint32_t v) { return mem::KERNEL_WINDOW + ((reg(VPVADDR) & 0x0FFFFFFFu) + v * VOICE_SIZE); }
uint32_t vfield(uint32_t v, uint32_t off) { return M32(voice_va(v) + off); }
void set_vfield(uint32_t v, uint32_t off, uint32_t value) { M32(voice_va(v) + off) = value; }
// The voice-list link: the next voice's handle, in TAR_PITCH_LINK's low half.
uint32_t vlink(uint32_t v) { return vfield(v, V_TAR_PITCH_LINK) & 0xFFFF; }
void set_vlink(uint32_t v, uint32_t next) {
  set_vfield(v, V_TAR_PITCH_LINK, (vfield(v, V_TAR_PITCH_LINK) & 0xFFFF0000u) | (next & 0xFFFF));
}

// A linear offset in the voice processor's scatter-gather space -> guest VA
// (0 when unmapped). Each 8-byte entry maps one 4 KB page.
uint32_t sge_va(uint32_t linear) {
  const uint32_t table = reg(VPSGEADDR) & 0x0FFFFFFFu;
  const uint32_t entry = table + (linear >> 12) * 8;
  if (!phys_ok(entry, 8)) return 0;
  const uint32_t page = M32(mem::KERNEL_WINDOW + entry) & 0x0FFFF000u;
  // An entry DirectSound never filled in (page 0) reads as silence.
  if (!page || !phys_ok(page, 4096)) return 0;
  return mem::KERNEL_WINDOW + page + (linear & 0xFFFu);
}

// A data address: buffers use the scatter-gather space, stream segments
// physical memory.
uint32_t data_va(bool physical, uint32_t at) {
  if (!physical) return sge_va(at);
  const uint32_t phys = at & 0x0FFFFFFFu;
  return phys_ok(phys, 4) ? mem::KERNEL_WINDOW + phys : 0;
}

// The hardware's completion notice: status DONE_SUCCESS for voice v's
// notifier n (0: SSL A / buffer, 1: SSL B; four slots a voice), which
// DirectSound polls.
void notify(uint32_t v, uint32_t n) {
  const uint32_t at = (reg(FENADDR) & 0x0FFFFFFFu) + 16 * (2 + v * 4 + n);
  if (!phys_ok(at, 16)) return;
  static int shown = 0;
  if (log_event(shown, 30)) log("apu: notify voice %u list %u at 0x%08x", v, n, at);
  uc2_mem[mem::KERNEL_WINDOW + at + 14] = 1;
  uc2_mem[mem::KERNEL_WINDOW + at + 15] = 0x01;
  // DirectSound's interrupt routine (0x2f9ccc) wants the global bit with the
  // voice-notification bits, then queues the DPC that completes packets.
  g_ists |= ISTS_GINTSTS | ISTS_FENINTSTS | ISTS_FEVINTSTS;
  M32(BASE + ISTS) = g_ists;
  if (reg(IEN) & ISTS_FEVINTSTS) g_irq_due = true;
}

uint8_t notifier_status(uint32_t v, uint32_t n) {
  const uint32_t at = (reg(FENADDR) & 0x0FFFFFFFu) + 16 * (2 + v * 4 + n);
  return phys_ok(at, 16) ? uc2_mem[mem::KERNEL_WINDOW + at + 15] : 0;
}

void voice_off(uint32_t v, bool send_notice) {
  Voice &s = g_voices[v];
  if (!s.on) return;
  s.on = false;
  set_vfield(v, V_PAR_STATE, vfield(v, V_PAR_STATE) & ~STATE_ACTIVE);
  if (send_notice) notify(v, 0);
}

// ---- Samples -------------------------------------------------------------------
constexpr int ADPCM_INDEX[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};
constexpr int ADPCM_STEP[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
    130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
    544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
    9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};

// Decodes one Xbox ADPCM block (36 bytes a channel) at linear offset `at`.
bool decode_adpcm(bool physical, uint32_t at, int channels, int16_t out[2][65]) {
  const uint32_t bytes = 36u * uint32_t(channels);
  uint8_t blk[72];
  for (uint32_t i = 0; i < bytes; i++) {
    const uint32_t va = data_va(physical, at + i);
    blk[i] = va ? uc2_mem[va] : 0;
  }
  for (int c = 0; c < channels; c++) {
    int pred = int16_t(blk[4 * c] | (blk[4 * c + 1] << 8));
    int index = std::min<int>(blk[4 * c + 2], 88);
    out[c][0] = int16_t(pred);
    int n = 1;
    // Data: 4-byte chunks alternating between channels, low nibble first.
    for (int chunk = 0; chunk < 8; chunk++) {
      const uint8_t *p = blk + 4 * channels + (chunk * channels + c) * 4;
      for (int b = 0; b < 4; b++)
        for (int half = 0; half < 2; half++) {
          const int nib = (p[b] >> (4 * half)) & 0xF;
          const int step = ADPCM_STEP[index];
          int diff = step >> 3;
          if (nib & 1) diff += step >> 2;
          if (nib & 2) diff += step >> 1;
          if (nib & 4) diff += step;
          pred = (nib & 8) ? std::max(pred - diff, -32768) : std::min(pred + diff, 32767);
          index = std::clamp(index + ADPCM_INDEX[nib], 0, 88);
          if (n < 65) out[c][n++] = int16_t(pred);
        }
    }
  }
  return true;
}

// Sample `pos` of a voice whose data starts at linear offset `base`: one or
// two channels, as floats in [-1, 1). False past mapped memory.
bool fetch(Voice &s, uint32_t fmt, bool physical, uint32_t base, uint32_t pos, float out[2]) {
  const int channels = (fmt & FMT_STEREO) ? 2 : 1;
  const uint32_t container = fmt >> 30, sample_size = (fmt >> 28) & 3;
  if (container == 2) {  // ADPCM: 64 samples a block
    const uint32_t block = pos / 64;
    if (s.adpcm_block != int32_t(block)) {
      if (!decode_adpcm(physical, base + block * 36u * uint32_t(channels), channels, s.adpcm)) return false;
      s.adpcm_block = int32_t(block);
    }
    out[0] = s.adpcm[0][pos % 64] / 32768.0f;
    out[1] = channels == 2 ? s.adpcm[1][pos % 64] / 32768.0f : out[0];
    return true;
  }
  const uint32_t bytes = container == 0 ? 1 : container == 1 ? 2 : 4;
  for (int c = 0; c < channels; c++) {
    const uint32_t va = data_va(physical, base + (pos * uint32_t(channels) + uint32_t(c)) * bytes);
    if (!va) {
      out[c] = 0.0f;
      continue;
    }
    float v;
    switch (sample_size) {
      case 0: v = (float(uc2_mem[va]) - 128.0f) / 128.0f; break;
      case 1: v = int16_t(M16(va)) / 32768.0f; break;
      case 2: v = float(int32_t(M32(va) << 8) >> 8) / 8388608.0f; break;
      default: v = float(int32_t(M32(va))) / 2147483648.0f; break;
    }
    out[c] = v;
  }
  if (channels == 1) out[1] = out[0];
  return true;
}

float attenuation(uint32_t vol) { return vol >= 0xFFF ? 0.0f : std::pow(10.0f, -float(vol) / 1280.0f); }

// The voice's eight (bin, gain) targets.
void targets(uint32_t v, uint32_t bins[8], float gains[8]) {
  const uint32_t vbin = vfield(v, V_CFG_VBIN), fmt = vfield(v, V_CFG_FMT);
  const uint32_t a = vfield(v, V_TAR_VOLA), b = vfield(v, V_TAR_VOLB), c = vfield(v, V_TAR_VOLC);
  bins[0] = vbin & 31;
  bins[1] = (vbin >> 5) & 31;
  bins[2] = (vbin >> 10) & 31;
  bins[3] = (vbin >> 16) & 31;
  bins[4] = (vbin >> 21) & 31;
  bins[5] = (vbin >> 26) & 31;
  bins[6] = fmt & 31;
  bins[7] = (fmt >> 5) & 31;
  const uint32_t vols[8] = {(a >> 4) & 0xFFF, a >> 20, (b >> 4) & 0xFFF, b >> 20, (c >> 4) & 0xFFF, c >> 20,
                            (a & 0xF) | ((b & 0xF) << 4) | ((c & 0xF) << 8),
                            ((a >> 16) & 0xF) | (((b >> 16) & 0xF) << 4) | (((c >> 16) & 0xF) << 8)};
  // The bins carry the headroom DirectSound asks for; the output stage
  // multiplies it back, and the runtime is the output stage: plain gains.
  for (int i = 0; i < 8; i++) gains[i] = attenuation(vols[i]);
}

// One mixbin's share of the left and right outputs (DirectSound's bins:
// front L/R, centre, LFE, back L/R, then cross-talk; the effect sends feed
// the DSP effects, which are not run).
void bin_to_stereo(uint32_t bin, float *l, float *r) {
  switch (bin) {
    case 0: case 4: case 6: case 8: *l = 1.0f; *r = 0.0f; break;
    case 1: case 5: case 7: case 9: *l = 0.0f; *r = 1.0f; break;
    case 2: *l = *r = 0.7071f; break;
    case 3: *l = *r = 0.5f; break;
    default: *l = *r = 0.0f; break;
  }
}

// Mixes voice v's next `n` output samples into out (stereo, interleaved).
void mix_voice(uint32_t v, float *out, uint32_t n) {
  Voice &s = g_voices[v];
  const uint32_t state = vfield(v, V_PAR_STATE);
  if (state & STATE_PAUSED) return;
  const uint32_t fmt = vfield(v, V_CFG_FMT);
  const bool stream = fmt & FMT_STREAM;
  const int16_t pitch = int16_t(vfield(v, V_TAR_PITCH_LINK) >> 16);
  const double step = std::clamp(std::exp2(double(pitch) / 4096.0), 0.0, 32.0);
  uint32_t bins[8];
  float gains[8], gl = 0, gr = 0, glr[2][2] = {};
  targets(v, bins, gains);
  for (int i = 0; i < 8; i++) {
    float l, r;
    bin_to_stereo(bins[i], &l, &r);
    // Stereo voices send channel 0 to the even targets, channel 1 to the odd.
    glr[i & 1][0] += gains[i] * l;
    glr[i & 1][1] += gains[i] * r;
    gl += gains[i] * l;
    gr += gains[i] * r;
  }
  const bool stereo_src = fmt & FMT_STEREO;
  uint32_t cbo = vfield(v, V_PAR_OFFSET) & 0xFFFFFFu;
  for (uint32_t i = 0; i < n && s.on; i++) {
    // Where this voice's data is.
    uint32_t base, ebo;
    if (stream) {
      const uint32_t idx = s.ssl_index;
      if (s.ssl_count[idx] == 0) {  // nothing queued
        if (!(fmt & FMT_PERSIST)) {
          voice_off(v, true);
        } else if (!s.idle_notified) {
          // A persistent stream reports its empty list (DirectSound then
          // queues the next packets).
          s.idle_notified = true;
          notify(v, idx);
        }
        break;
      }
      s.idle_notified = false;
      const uint32_t prd = (reg(VPSSLADDR) & 0x0FFFFFFFu) + (s.ssl_base[idx] + s.ssl_seg) * 8;
      if (!phys_ok(prd, 8)) break;
      base = M32(mem::KERNEL_WINDOW + prd);
      ebo = (M32(mem::KERNEL_WINDOW + prd + 4) & 0xFFFF) - 1;
    } else {
      base = vfield(v, V_BUF_BASE) & 0xFFFFFFu;
      ebo = vfield(v, V_PAR_NEXT) & 0xFFFFFFu;
    }
    float smp[2];
    if (!fetch(s, fmt, stream, base, cbo, smp)) {
      voice_off(v, true);
      break;
    }
    if (stereo_src) {
      out[2 * i] += smp[0] * glr[0][0] + smp[1] * glr[1][0];
      out[2 * i + 1] += smp[0] * glr[0][1] + smp[1] * glr[1][1];
    } else {
      out[2 * i] += smp[0] * gl;
      out[2 * i + 1] += smp[0] * gr;
    }
    // Advance by the pitch.
    s.frac += step;
    while (s.frac >= 1.0 && s.on) {
      s.frac -= 1.0;
      if (cbo < ebo) {
        cbo++;
        continue;
      }
      // End of the data.
      s.adpcm_block = -1;
      if (stream) {
        cbo = 0;
        if (++s.ssl_seg >= s.ssl_count[s.ssl_index]) {
          if (g_logging >= 2) {
            uint32_t sum = 0;
            for (uint32_t k = 0; k < 256; k += 4)
              if (const uint32_t va = data_va(true, base + k)) sum = sum * 31 + M32(va);
            log("apu: voice %u list %u done, last segment at %06x (data %08x)", v, s.ssl_index, base, sum);
          }
          notify(v, s.ssl_index);
          s.ssl_count[s.ssl_index] = 0;  // played; DirectSound queues the next
          s.ssl_index ^= 1;
          s.ssl_seg = 0;
        }
      } else if (fmt & FMT_LOOP) {
        cbo = vfield(v, V_BUF_LBO) & 0xFFFFFFu;
      } else {
        voice_off(v, true);
      }
    }
  }
  set_vfield(v, V_PAR_OFFSET, (vfield(v, V_PAR_OFFSET) & 0xFF000000u) | (cbo & 0xFFFFFFu));
}

void mixer_thread() {
  using clock = std::chrono::steady_clock;
  const auto start = clock::now();
  uint64_t produced = 0;  // samples
  std::vector<float> buf;
  for (;;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    // Run in step with real time (a little ahead, for the output's queue).
    const double t = std::chrono::duration<double>(clock::now() - start).count() + 0.03;
    const uint64_t want = uint64_t(t * RATE) / FRAME * FRAME;
    if (want <= produced) continue;
    const uint32_t n = uint32_t(std::min<uint64_t>(want - produced, RATE / 10));
    buf.assign(size_t(n) * 2, 0.0f);
    {
      std::lock_guard<std::mutex> lk(g_mu);
      for (uint32_t off = 0; off < n; off += FRAME) {
        const uint32_t len = std::min(FRAME, n - off);
        if (reg(VPVADDR))
          for (uint32_t v = 0; v < MAX_VOICES; v++)
            if (g_voices[v].on) mix_voice(v, buf.data() + 2 * off, len);
        sequencer_frame(len);
      }
    }
    produced += n;
    bool raise = false;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      raise = g_irq_due;
      g_irq_due = false;
    }
    if (raise) kernel::raise_interrupt(VECTOR);
    {  // diagnostics: voices and level every 5 s
      static float peak = 0;
      static uint64_t last = 0;
      for (float f : buf) peak = std::max(peak, std::fabs(f));
      if (produced - last >= RATE * 5) {
        uint32_t on = 0;
        for (const Voice &s : g_voices) on += s.on;
        // 0x313388: DirectSound's count of voice stops it forced after the
        // 0.5 s timeout (0x2fbbc4; hle/dsound.cpp makes them immediate).
        log("apu: %u voices playing, peak level %.3f, %u stops forced, %llu idle reports%s", on, double(peak),
            M32(0x313388u), (unsigned long long)g_reports, g_trapped ? " (one pending)" : "");
        if (g_logging)
          for (uint32_t v = 0; v < MAX_VOICES; v++)
            if (g_voices[v].on)
              log("apu:   voice %u fmt %08x vbin %08x base %06x cbo %06x ebo %06x lbo %06x pitch %04x vol %08x %08x %08x "
                  "state %08x ssl %u/%u+%u notifiers %02x %02x",
                  v, vfield(v, V_CFG_FMT), vfield(v, V_CFG_VBIN), vfield(v, V_BUF_BASE) & 0xFFFFFF,
                  vfield(v, V_PAR_OFFSET) & 0xFFFFFF, vfield(v, V_PAR_NEXT) & 0xFFFFFF, vfield(v, V_BUF_LBO) & 0xFFFFFF,
                  vfield(v, V_TAR_PITCH_LINK) >> 16, vfield(v, V_TAR_VOLA), vfield(v, V_TAR_VOLB),
                  vfield(v, V_TAR_VOLC), vfield(v, V_PAR_STATE), g_voices[v].ssl_index, g_voices[v].ssl_count[0],
                  g_voices[v].ssl_count[1], unsigned(notifier_status(v, 0)), unsigned(notifier_status(v, 1)));
        peak = 0;
        last = produced;
      }
    }
    for (float &f : buf) f = std::clamp(f * MASTER_GAIN, -1.0f, 1.0f);
    // UC2_AUDIO_WAV=path: the mix as a 48 kHz stereo float WAV (for checks).
    static FILE *wav = [] {
      const char *p = std::getenv("UC2_AUDIO_WAV");
      FILE *f = p ? std::fopen(p, "wb") : nullptr;
      if (f) {
        const uint8_t hdr[44] = {'R', 'I', 'F', 'F', 0xFF, 0xFF, 0xFF, 0x7F, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0,
                                 3, 0, 2, 0, 0x80, 0xBB, 0, 0, 0, 0xDC, 5, 0, 8, 0, 32, 0, 'd', 'a', 't', 'a',
                                 0xFF, 0xFF, 0xFF, 0x7F};
        std::fwrite(hdr, 1, 44, f);
      }
      return f;
    }();
    if (wav) std::fwrite(buf.data(), sizeof(float), buf.size(), wav), std::fflush(wav);
    if (g_out) {
      // Keep the queue short: drop audio if the device fell behind.
      if (SDL_GetAudioStreamQueued(g_out) < int(RATE * 2 * sizeof(float) / 5))
        SDL_PutAudioStreamData(g_out, buf.data(), int(buf.size() * sizeof(float)));
    }
  }
}

void start_mixer() {
  bool expected = false;
  if (!g_running.compare_exchange_strong(expected, true)) return;
  std::thread(mixer_thread).detach();
}

// ---- Methods -----------------------------------------------------------------------
void method(uint32_t m, uint32_t value) {
  const uint32_t v = g_current;
  for (const Field &f : FIELDS)
    if (f.method == m) {
      if (v < MAX_VOICES) set_vfield(v, f.offset, (vfield(v, f.offset) & ~f.mask) | (value & f.mask));
      return;
    }
  switch (m) {
    case M_SET_CURRENT_VOICE:
      g_current = value & 0xFFFF;
      return;
    case M_SET_ANTECEDENT_VOICE:
      M32(BASE + FEAV) = value;
      return;
    case M_VOICE_ON: {
      const uint32_t h = value & 0xFFFF;
      if (h >= MAX_VOICES) return;
      Voice &s = g_voices[h];
      if (g_logging >= 2) log("apu: voice %u on, fmt %08x", h, vfield(h, V_CFG_FMT));
      if (g_idle_reports) {  // link it into a list: at the top of one, or after the antecedent voice
        const uint32_t feav = reg(FEAV), list = (feav >> 16) & 3;
        if (list) {
          set_vlink(h, reg(TVL[list - 1]));
          M32(BASE + TVL[list - 1]) = h;
        } else if ((feav & 0xFFFF) < MAX_VOICES) {
          const uint32_t ante = feav & 0xFFFF;
          set_vlink(h, vlink(ante));
          set_vlink(ante, h);
        }
      }
      s.on = true;
      s.frac = 0;
      s.ssl_index = s.ssl_seg = 0;
      s.adpcm_block = -1;
      set_vfield(h, V_PAR_OFFSET, vfield(h, V_PAR_OFFSET) & 0xFF000000u);
      set_vfield(h, V_PAR_STATE, (vfield(h, V_PAR_STATE) | STATE_ACTIVE) & ~STATE_NEW);
      start_mixer();
      return;
    }
    case M_VOICE_OFF:
    case M_VOICE_RELEASE:
      if (g_logging >= 2) log("apu: voice %u %s", value & 0xFFFF, m == M_VOICE_OFF ? "off" : "release");
      if ((value & 0xFFFF) < MAX_VOICES) voice_off(value & 0xFFFF, true);
      return;
    case M_VOICE_PAUSE: {
      const uint32_t h = value & 0xFFFF;
      if (h >= MAX_VOICES) return;
      const uint32_t st = vfield(h, V_PAR_STATE);
      if (g_logging >= 2) log("apu: voice %u %s", h, (value & (1u << 18)) ? "paused" : "resumed");
      set_vfield(h, V_PAR_STATE, (value & (1u << 18)) ? st | STATE_PAUSED : st & ~STATE_PAUSED);
      return;
    }
    case M_SET_VOICE_SSL_A:
    case M_SET_VOICE_SSL_B:
      if (v < MAX_VOICES) {
        const uint32_t i = m == M_SET_VOICE_SSL_B ? 1 : 0;
        static int shown = 0;
        if (log_event(shown, 20)) log("apu: voice %u SSL %c base %x count %u", v, 'A' + i, value >> 8, value & 0xFF);
        g_voices[v].ssl_base[i] = value >> 8;
        g_voices[v].ssl_count[i] = value & 0xFF;
      }
      return;
    case M_SET_CURRENT_SSL:
      g_ssl_base_page = value;
      return;
    default:
      break;
  }
  if (m >= M_SET_SUBMIX_HEADROOM && m < M_SET_SUBMIX_HEADROOM + 0x80) {
    g_submix_headroom[(m - M_SET_SUBMIX_HEADROOM) / 4] = value & 7;
    return;
  }
  if (m >= M_SSL_SEGMENT && m < M_SSL_SEGMENT + 0x200) {
    // The current SSL's segment entries (offset, length pairs).
    const uint32_t at = (reg(VPSSLADDR) & 0x0FFFFFFFu) + g_ssl_base_page * 8 + (m - M_SSL_SEGMENT);
    if (phys_ok(at, 4)) M32(mem::KERNEL_WINDOW + at) = value;
  }
}

}  // namespace

void before_interrupt() {
  if (!g_idle_reports) return;
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_trapped || !reg(VPVADDR) || !(reg(FETFORCE1) & FETFORCE1_IDLE_VOICE)) return;
  for (uint32_t list = 0; list < 3; list++) {
    uint32_t v = reg(TVL[list]) & 0xFFFF;
    for (uint32_t steps = 0; v < MAX_VOICES && steps < MAX_VOICES; steps++, v = vlink(v)) {
      if (vfield(v, V_PAR_STATE) & STATE_ACTIVE) continue;
      g_voices[v].on = false;
      g_trapped = true;
      M32(BASE + FECTL) = (reg(FECTL) & ~(FECTL_MODE | FECTL_REASON)) | FECTL_TRAPPED | FECTL_REQUESTED;
      M32(BASE + FEDECMETH) = SE2FE_IDLE_VOICE;
      M32(BASE + FEDECPARAM) = v;
      g_ists |= ISTS_GINTSTS | ISTS_FETINTSTS;
      M32(BASE + ISTS) = g_ists;
      static uint64_t traps = 0;
      g_reports++;
      if (g_logging >= 2 || ++traps % 1000 == 1) log("apu: voice %u idle, reported (%llu reports)", v, (unsigned long long)traps);
      return;
    }
  }
}

bool idle_reports() { return g_idle_reports; }
uint32_t vector() { return VECTOR; }
bool trap_pending() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_trapped;
}

void tick() {
  if (M32(EP_HEARTBEAT) != EP_ALIVE) M32(EP_HEARTBEAT) = EP_ALIVE;
}

void open_output() {
  if (g_out) return;
  if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
    log("apu: no audio output: %s", SDL_GetError());
    return;
  }
  const SDL_AudioSpec spec{SDL_AUDIO_F32, 2, int(RATE)};
  g_out = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
  if (!g_out) {
    log("apu: no audio output: %s", SDL_GetError());
    return;
  }
  SDL_ResumeAudioStreamDevice(g_out);
  kernel::set_interrupt_prologue(VECTOR, before_interrupt);
  log("apu: audio output opened (48 kHz stereo)");
}

void on_write(uint32_t addr, uint32_t value, int size) {
  if (g_logging) {
    std::lock_guard<std::mutex> lk(g_log_mu);
    Seen &s = g_seen[addr];
    if (s.values.size() < 6) s.values.push_back(value);
    s.count++;
  }
  if (addr == BASE + ISTS && size == 4) {  // write 1 to clear
    std::lock_guard<std::mutex> lk(g_mu);
    g_ists &= ~value;
    M32(BASE + ISTS) = g_ists;
    static uint64_t acks = 0, bits[8] = {};
    for (int b = 0; b < 8; b++) bits[b] += (value >> b) & 1;
    if (++acks % 200 == 1 || (g_logging && acks < 30))
      log("apu: interrupt acknowledged %llu times (sample limit %llu, trap %llu, notify %llu)", (unsigned long long)acks,
          (unsigned long long)bits[3], (unsigned long long)bits[4], (unsigned long long)bits[6]);
    return;
  }
  if (addr == BASE + XGSCNT && size == 4) {  // restarts the sample count
    std::lock_guard<std::mutex> lk(g_mu);
    g_sample_count = value;
    return;
  }
  if (addr == BASE + SECTL && (value & SECTL_XCNTMODE)) {  // the sequencer runs: so does the mixer
    start_mixer();
    return;
  }
  if (addr == BASE + FESEMDATA && size == 4) {  // the front end stores it at FESEMADDR
    const uint32_t at = reg(FESEMADDR) & 0x0FFFFFFFu;
    if (phys_ok(at, 4)) M32(mem::KERNEL_WINDOW + at) = value;
    return;
  }
  if (addr >= BASE + METHODS && addr < BASE + METHODS + 0x10000 && size == 4) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_trapped)
      g_fifo.emplace_back(addr - BASE - METHODS, value);  // the front end is halted
    else
      method(addr - BASE - METHODS, value);
    return;
  }
  if (addr == BASE + FECTL && size == 4) {  // DirectSound resumes the front end
    bool resumed = false;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      if (g_trapped && (value & FECTL_MODE) != FECTL_TRAPPED) {
        g_trapped = false;
        resumed = true;
        std::vector<std::pair<uint32_t, uint32_t>> q;
        q.swap(g_fifo);
        for (const auto &[m, v] : q) method(m, v);
      }
    }
    // Look for the next idle voice at once.
    if (resumed) kernel::raise_interrupt(VECTOR);
    return;
  }
}

void log_writes() {
  if (!g_logging) return;
  std::lock_guard<std::mutex> lk(g_log_mu);
  std::string line;
  char buf[96];
  for (const auto &[addr, s] : g_seen) {
    std::snprintf(buf, sizeof buf, " %05x:%llu[", addr - BASE, (unsigned long long)s.count);
    line += buf;
    for (size_t i = 0; i < s.values.size(); i++) {
      std::snprintf(buf, sizeof buf, "%s%x", i ? "," : "", s.values[i]);
      line += buf;
    }
    line += "]";
    if (line.size() > 1400) {
      log("apu writes%s", line.c_str());
      line.clear();
    }
  }
  if (!line.empty()) log("apu writes%s", line.c_str());
}

}  // namespace uc2rt::hw::apu
