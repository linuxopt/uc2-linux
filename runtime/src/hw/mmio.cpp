#include "hw/mmio.h"

#include <cstdint>
#include <cstring>

#include <uc2rt/guest.h>

#include "cpu/token.h"

namespace uc2rt::hw {
namespace {

// MCPX AC'97 controller: bus-master channels at 0xFEC00100 + 0x10*n (PCM in,
// PCM out, mic, ... and S/PDIF at 0xFEC00170), each with a control byte at
// +0x0B whose bit 1 (RR, reset registers) the hardware clears when the reset
// is done, and a status word at +0x06 (bit 0: DMA halted).
constexpr uint32_t AC97_NABM = 0xFEC00100u;
constexpr uint32_t AC97_CHANNELS = 8;

}  // namespace

void init() {
  struct Reg { uint32_t va, value; const char *why; };
  static const Reg kRegs[] = {
      // DSOUND start-up waits for the APU state register 0xFE820010 (& ~3) to
      // reach successive states (>= 0x20 at 0x2feb4e, >= 0x48 at 0x2fc622).
      // Interim: report the state past all of them; M5 replaces DSOUND.
      {0xFE820010u, 0xFCu, "APU state: running"},
      // DSOUND's AC'97 start-up (0x2ff7ac): the primary codec ready bit in the
      // AC'97 global status register.
      {0xFEC00130u, 0x100u, "AC'97 global status: primary codec ready"},
  };
  for (const Reg &r : kRegs) {
    std::memcpy(uc2_mem + r.va, &r.value, 4);
    log("hw: 0x%08x = 0x%08x (%s)", r.va, r.value, r.why);
  }
  for (uint32_t n = 0; n < AC97_CHANNELS; n++) M16(AC97_NABM + 0x10 * n + 0x06) = 1;  // DMA halted
  token::set_tick_hook(tick);
}

namespace {
// A channel reset completes at once: its registers return to their defaults.
void ac97_reset_channel(uint32_t ch) {
  uc2_mem[ch + 0x0B] = 0;  // CR
  M32(ch + 0x00) = 0;      // BDBAR
  uc2_mem[ch + 0x04] = 0;  // CIV
  uc2_mem[ch + 0x05] = 0;  // LVI
  M16(ch + 0x06) = 1;      // SR: DMA controller halted
  M16(ch + 0x08) = 0;      // PICB
}
}  // namespace

void tick() {
  for (uint32_t n = 0; n < AC97_CHANNELS; n++) {
    const uint32_t ch = AC97_NABM + 0x10 * n;
    if (uc2_mem[ch + 0x0B] & 0x02) ac97_reset_channel(ch);
  }
}

void on_write(uint32_t addr, uint32_t value, int size) {
  // AC'97 bus-master control bytes (CR, +0x0B), written alone or as part of
  // a wider store.
  if (addr >= AC97_NABM && addr < AC97_NABM + 0x10 * AC97_CHANNELS) {
    for (uint32_t ch = AC97_NABM; ch < AC97_NABM + 0x10 * AC97_CHANNELS; ch += 0x10) {
      const uint32_t cr = ch + 0x0B;
      if (cr >= addr && cr < addr + uint32_t(size) && ((value >> (8 * (cr - addr))) & 0x02))
        ac97_reset_channel(ch);
    }
  }
}

}  // namespace uc2rt::hw
