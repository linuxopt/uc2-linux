#include "hw/ac97.h"

#include <uc2rt/guest.h>

#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

#include "kernel/objects.h"
#include "mem/guest_memory.h"

namespace uc2rt::hw::ac97 {
namespace {

// Channel registers (offsets from the channel base NABM + 0x10 * n).
constexpr uint32_t BDBAR = 0x00, CIV = 0x04, LVI = 0x05, SR = 0x06, PICB = 0x08, PIV = 0x0A, CR = 0x0B;
// SR bits.
constexpr uint16_t SR_DCH = 1, SR_CELV = 2, SR_LVBCI = 4, SR_BCIS = 8, SR_FIFOE = 16;
constexpr uint16_t SR_PENDING = SR_LVBCI | SR_BCIS | SR_FIFOE;  // write 1 to clear
// CR bits.
constexpr uint8_t CR_RPBM = 1, CR_RR = 2, CR_LVBIE = 4, CR_FEIE = 8, CR_IOCE = 16;
constexpr uint32_t CHANNELS = 8;
constexpr uint32_t RATE = 48000;

struct Channel {
  uint16_t sr = SR_DCH;
  bool running = false;
  std::chrono::steady_clock::time_point started;  // when the current buffer began
  double duration = 0;                            // seconds
};

std::mutex &g_mu = *new std::mutex;
Channel g_ch[CHANNELS];
Sink g_sink = nullptr;

uint32_t base(uint32_t n) { return NABM + 0x10 * n; }

// The global status bit that reflects channel n's interrupt (DirectSound's
// table: PCM out bit 6, S/PDIF bit 4; ICH: PCM in bit 5, mic bit 7).
uint32_t glob_bit(uint32_t n) {
  switch (n) {
    case 0: return 1u << 5;
    case 1: return 1u << 6;
    case 2: return 1u << 7;
    case 7: return 1u << 4;
    default: return 0;
  }
}

void store_sr(uint32_t n) { M16(base(n) + SR) = g_ch[n].sr; }

// Mirrors channel n's pending interrupt into the global status; true when an
// enabled interrupt is pending.
bool update_irq(uint32_t n) {
  const uint8_t cr = uc2_mem[base(n) + CR];
  const uint16_t sr = g_ch[n].sr;
  const bool pending = ((sr & SR_BCIS) && (cr & CR_IOCE)) || ((sr & SR_LVBCI) && (cr & CR_LVBIE)) ||
                       ((sr & SR_FIFOE) && (cr & CR_FEIE));
  if (const uint32_t b = glob_bit(n)) {
    if (pending) M32(GLOB_STA) = M32(GLOB_STA) | b;
    else M32(GLOB_STA) = M32(GLOB_STA) & ~b;
  }
  return pending;
}

// The current descriptor's buffer: (guest address, length in 16-bit samples, flags).
void descriptor(uint32_t n, uint32_t *addr, uint32_t *samples, uint16_t *flags) {
  const uint32_t bdl = M32(base(n) + BDBAR) & ~7u;
  const uint32_t civ = uc2_mem[base(n) + CIV] & 31;
  const uint32_t e = mem::KERNEL_WINDOW + ((bdl + 8 * civ) & 0x0FFFFFFFu);
  *addr = M32(e) & ~1u;
  *samples = M16(e + 4);
  *flags = M16(e + 6);
}

void start_buffer(uint32_t n, std::chrono::steady_clock::time_point at) {
  uint32_t addr, samples;
  uint16_t flags;
  descriptor(n, &addr, &samples, &flags);
  M16(base(n) + PICB) = uint16_t(samples);
  uc2_mem[base(n) + PIV] = uint8_t((uc2_mem[base(n) + CIV] + 1) & 31);
  Channel &c = g_ch[n];
  c.started = at;
  // Stereo 16-bit: two samples a frame. An empty buffer still takes a frame.
  c.duration = double(std::max(samples / 2, 1u)) / RATE;
}

void reset(uint32_t n) {
  uc2_mem[base(n) + CR] = 0;
  M32(base(n) + BDBAR) = 0;
  uc2_mem[base(n) + CIV] = 0;
  uc2_mem[base(n) + LVI] = 0;
  M16(base(n) + PICB) = 0;
  uc2_mem[base(n) + PIV] = 0;
  g_ch[n] = Channel{};
  store_sr(n);
  update_irq(n);
}

// The current buffer has played: hand it to the sink, then interrupt and
// move on (or stop at the last valid buffer). g_mu held.
bool complete_buffer(uint32_t n) {
  Channel &c = g_ch[n];
  uint32_t addr, samples;
  uint16_t flags;
  descriptor(n, &addr, &samples, &flags);
  if (g_sink && samples >= 2) {
    const uint32_t phys = addr & 0x0FFFFFFFu;
    if (uint64_t(phys) + samples * 2 <= mem::phys_bytes())
      g_sink(n * 0x10, reinterpret_cast<const int16_t *>(uc2_mem + mem::KERNEL_WINDOW + phys), samples / 2);
  }
  if (flags & 0x8000) c.sr |= SR_BCIS;  // IOC
  const uint8_t civ = uc2_mem[base(n) + CIV] & 31, lvi = uc2_mem[base(n) + LVI] & 31;
  const auto end = c.started + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                   std::chrono::duration<double>(c.duration));
  if (civ == lvi) {
    // The MCPX's output keeps running at the last valid buffer: DirectSound
    // sets up one descriptor (index 0, LVI 0) and never extends the list, so
    // the ring wraps there, with the last-valid interrupt each time.
    c.sr |= SR_LVBCI;
    start_buffer(n, end);
  } else {
    uc2_mem[base(n) + CIV] = uint8_t((civ + 1) & 31);
    start_buffer(n, end);
  }
  store_sr(n);
  return update_irq(n);
}

void dma_thread() {
  for (;;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    bool raise = false;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      const auto now = std::chrono::steady_clock::now();
      for (uint32_t n = 0; n < CHANNELS; n++) {
        Channel &c = g_ch[n];
        // A few buffers at most per pass (catching up after a stall).
        for (int k = 0; k < 4 && c.running && now - c.started >= std::chrono::duration<double>(c.duration); k++)
          raise |= complete_buffer(n);
      }
    }
    if (raise) {
      static uint64_t irqs = 0;
      if (++irqs % 500 == 1) log("ac97: %llu buffer interrupts", (unsigned long long)irqs);
      kernel::raise_interrupt(VECTOR);
    }
  }
}

}  // namespace

void set_sink(Sink s) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_sink = s;
}

void init() {
  std::lock_guard<std::mutex> lk(g_mu);
  M32(GLOB_STA) = 0x100;  // primary codec ready (DirectSound waits for it, 0x2ff7ac)
  for (uint32_t n = 0; n < CHANNELS; n++) {
    g_ch[n] = Channel{};
    store_sr(n);
  }
  std::thread(dma_thread).detach();
}

void on_write(uint32_t addr, uint32_t value, int size) {
  bool raise = false;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    // The global status: the codec-ready bit stays; channel bits are
    // reflections of the channels (restored after the store).
    if (addr <= GLOB_STA + 3 && addr + uint32_t(size) > GLOB_STA) {
      uint32_t keep = 0x100;
      for (uint32_t n = 0; n < CHANNELS; n++)
        if (update_irq(n)) keep |= glob_bit(n);
      M32(GLOB_STA) = (M32(GLOB_STA) & keep) | keep;
    }
    if (addr < NABM || addr >= NABM + 0x10 * CHANNELS) return;
    for (uint32_t n = 0; n < CHANNELS; n++) {
      const uint32_t b = base(n);
      if (addr + uint32_t(size) <= b || addr >= b + 0x10) continue;
      auto byte_at = [&](uint32_t reg) -> int {  // the stored byte, -1 if not written
        return (b + reg >= addr && b + reg < addr + uint32_t(size)) ? int((value >> (8 * (b + reg - addr))) & 0xFF)
                                                                     : -1;
      };
      Channel &c = g_ch[n];
      // SR: write 1 to clear the interrupt bits; the rest is read-only.
      const int sr_lo = byte_at(SR);
      if (sr_lo >= 0) c.sr &= uint16_t(~(sr_lo & SR_PENDING));
      store_sr(n);
      // CR: reset, run, stop.
      const int cr = byte_at(CR);
      if (cr >= 0) {
        if (cr & CR_RR) {
          reset(n);
          continue;
        }
        if ((cr & CR_RPBM) && !c.running && !(c.sr & SR_CELV)) {
          static int starts = 0;
          if (starts++ < 4) log("ac97: channel %u started", n);
          c.running = true;
          c.sr &= uint16_t(~SR_DCH);
          start_buffer(n, std::chrono::steady_clock::now());
          store_sr(n);
        } else if (!(cr & CR_RPBM) && c.running) {
          c.running = false;
          c.sr |= SR_DCH;
          store_sr(n);
        }
      }
      // A new last valid index restarts a channel that ran out.
      if (byte_at(LVI) >= 0 && (c.sr & SR_CELV) && (uc2_mem[b + CR] & CR_RPBM)) {
        const uint8_t civ = uc2_mem[b + CIV] & 31, lvi = uc2_mem[b + LVI] & 31;
        if (civ != lvi) {
          uc2_mem[b + CIV] = uint8_t((civ + 1) & 31);
          c.sr &= uint16_t(~(SR_CELV | SR_DCH));
          c.running = true;
          start_buffer(n, std::chrono::steady_clock::now());
          store_sr(n);
        }
      }
      raise |= update_irq(n);
    }
  }
  if (raise) kernel::raise_interrupt(VECTOR);
}

}  // namespace uc2rt::hw::ac97
