#include "hw/mmio.h"

#include <cstdint>
#include <cstring>

#include <uc2rt/guest.h>

#include "cpu/token.h"
#include "gpu/pfifo.h"
#include "hle/xinput.h"
#include "kernel/objects.h"

#include <chrono>
#include <cstdlib>
#include <thread>

namespace uc2rt::hw {
namespace {

// MCPX AC'97 controller: bus-master channels at 0xFEC00100 + 0x10*n (PCM in,
// PCM out, mic, ... and S/PDIF at 0xFEC00170), each with a control byte at
// +0x0B whose bit 1 (RR, reset registers) the hardware clears when the reset
// is done, and a status word at +0x06 (bit 0: DMA halted).
constexpr uint32_t AC97_NABM = 0xFEC00100u;
constexpr uint32_t AC97_CHANNELS = 8;

// NV2A vertical blank: 60 times a second, when Direct3D has enabled the
// CRTC's vblank interrupt, mark it pending and raise the GPU's interrupt
// (IRQ 3, vector 0x33). Direct3D's service routine acknowledges it, counts
// the vblank and wakes Present/BlockUntilVerticalBlank through its DPC.
constexpr uint32_t NV_PMC_INTR_0 = 0xFD000100u, NV_PMC_INTR_EN_0 = 0xFD000140u;
constexpr uint32_t NV_PCRTC_INTR_0 = 0xFD600100u, NV_PCRTC_INTR_EN_0 = 0xFD600140u;
constexpr uint32_t GPU_VECTOR = 0x30 + 3;

void start_vblank() {
  std::thread([] {
    auto next = std::chrono::steady_clock::now();
    uint64_t n = 0, ticks = 0;
    for (;;) {
      next += std::chrono::microseconds(16667);
      std::this_thread::sleep_until(next);
      if (++ticks % 300 == 0)
        log("stats: %llu vblanks, %llu GPU kick-offs, %llu methods", (unsigned long long)n,
            (unsigned long long)gpu::kickoffs(), (unsigned long long)gpu::methods_seen());
      if (ticks % 300 == 0 && std::getenv("UC2_GPU_HIST")) gpu::log_histogram();
      if (ticks == 600 && std::getenv("UC2_APU_SCAN"))
        for (uint32_t a = 0xFE800000u; a < 0xFE880000u; a += 4)
          if (M32(a)) log("apu: [0x%08x] = 0x%08x", a, M32(a));
      if (!(M32(NV_PCRTC_INTR_EN_0) & 1) || !(M32(NV_PMC_INTR_EN_0) & 1)) continue;
      M32(NV_PCRTC_INTR_0) = M32(NV_PCRTC_INTR_0) | 1;          // vblank
      M32(NV_PMC_INTR_0) = M32(NV_PMC_INTR_0) | 0x01000000u;    // PCRTC pending
      kernel::raise_interrupt(GPU_VECTOR);
      if (n++ == 0) log("hw: first vblank interrupt raised");
    }
  }).detach();
}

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
  // NV2A command FIFO status: empty. Commands are run when PUT is written, so
  // the FIFO never holds any (Direct3D's idle wait at 0x38945e).
  M32(0xFD003214u) = 0x10;  // NV_PFIFO_CACHE1_STATUS: low mark (empty)
  M32(0xFD002400u) = 0x10;  // NV_PFIFO_RUNOUT_STATUS: low mark (empty)
  M32(0xFD003220u) = 0x10;  // NV_PFIFO_CACHE1_DMA_PUSH
  token::set_tick_hook(tick);
  start_vblank();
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

namespace {
// Only touched with the CPU token held (hooks and ticks run on guest threads).
uint32_t g_mailboxes[8];
unsigned g_n_mailboxes = 0;
}  // namespace

void add_dsp_mailbox(uint32_t addr) {
  for (unsigned i = 0; i < g_n_mailboxes; i++)
    if (g_mailboxes[i] == addr) return;
  if (g_n_mailboxes == 8) return;
  g_mailboxes[g_n_mailboxes++] = addr;
  log("hw: audio DSP command mailbox at 0x%08x (commands acknowledged without a DSP)", addr);
}

void tick() {
  for (uint32_t n = 0; n < AC97_CHANNELS; n++) {
    const uint32_t ch = AC97_NABM + 0x10 * n;
    if (uc2_mem[ch + 0x0B] & 0x02) ac97_reset_channel(ch);
  }
  for (unsigned i = 0; i < g_n_mailboxes; i++)
    if (M32(g_mailboxes[i])) M32(g_mailboxes[i]) = 0;
  gpu::poll();
  hle::xinput_tick();
}

// NV2A (GPU) registers, base 0xFD000000. Only behaviour Direct3D waits for.
constexpr uint32_t NV2A = 0xFD000000u;
constexpr uint32_t NV_PFB_WBC = NV2A + 0x100410;  // write-back cache: bit 16 = flush pending

// NV_PMC_INTR_0 mirrors which units have an enabled interrupt pending
// (Direct3D's service routine acknowledges the CRTC, then spins until the
// summary bit drops: 0x38d200).
void update_pmc_intr() {
  struct Unit { uint32_t status, enable, bit; };
  static constexpr Unit units[] = {
      {NV2A + 0x002100, NV2A + 0x002140, 1u << 8},   // PFIFO
      {NV2A + 0x400100, NV2A + 0x400140, 1u << 12},  // PGRAPH
      {NV2A + 0x009100, NV2A + 0x009140, 1u << 20},  // PTIMER
      {NV_PCRTC_INTR_0, NV_PCRTC_INTR_EN_0, 1u << 24},
  };
  uint32_t v = 0;
  for (const Unit &u : units)
    if (M32(u.status) & M32(u.enable)) v |= u.bit;
  M32(NV_PMC_INTR_0) = v;
}

void gpu_interrupt() {
  update_pmc_intr();
  if (M32(NV_PMC_INTR_0) && (M32(NV_PMC_INTR_EN_0) & 1)) kernel::raise_interrupt(GPU_VECTOR);
}

void on_write(uint32_t addr, uint32_t value, int size) {
  if (addr >= NV2A && addr < NV2A + 0x1000000) {
    // A write-back-cache flush completes at once (D3D waits at 0x386fa0).
    if (addr == NV_PFB_WBC && (value & 0x10000)) M32(NV_PFB_WBC) = value & ~0x10000u;
    // Interrupt status registers are write-1-to-clear; the runtime raises no
    // GPU interrupts, so after any write nothing is pending.
    switch (addr - NV2A) {
      case 0x002100:  // NV_PFIFO_INTR_0
      case 0x008100:  // NV_PVIDEO_INTR
      case 0x009100:  // NV_PTIMER_INTR_0
      case 0x400100:  // NV_PGRAPH_INTR
      case 0x600100:  // NV_PCRTC_INTR_0
        M32(addr) = 0;
        [[fallthrough]];
      case 0x000100:  // NV_PMC_INTR_0: a read-only summary of the units above
        update_pmc_intr();
        break;
      case 0x003214:  // status registers are read-only: they stay "empty"
      case 0x002400:
        M32(addr) |= 0x10;
        break;
      default:
        break;
    }
    // PGRAPH resumed after the driver handled a trap.
    if (addr == NV2A + 0x400720 && (value & 1)) gpu::pgraph_resumed();
    // The command channel: new commands up to PUT (Direct3D waits for GET).
    if (addr == gpu::NV_USER_PUT && size == 4) gpu::put_written(value);
    return;
  }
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
