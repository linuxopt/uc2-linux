#include "hw/mmio.h"

#include <cstdint>
#include <cstring>

#include <uc2rt/guest.h>

#include "cpu/token.h"
#include "gpu/display.h"
#include "gpu/pfifo.h"
#include "hle/xinput.h"
#include "hw/ac97.h"
#include "hw/apu.h"
#include "hw/nic.h"
#include "kernel/objects.h"

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <thread>

namespace uc2rt::hw {
namespace {

// NV2A vertical blank: 60 times a second, when Direct3D has enabled the
// CRTC's vblank interrupt, mark it pending and raise the GPU's interrupt
// (IRQ 3, vector 0x33). Direct3D's service routine acknowledges it, counts
// the vblank and wakes Present/BlockUntilVerticalBlank through its DPC.
constexpr uint32_t NV_PMC_INTR_0 = 0xFD000100u, NV_PMC_INTR_EN_0 = 0xFD000140u;
constexpr uint32_t NV_PCRTC_INTR_0 = 0xFD600100u, NV_PCRTC_INTR_EN_0 = 0xFD600140u;
constexpr uint32_t GPU_VECTOR = 0x30 + 3;

std::atomic<uint64_t> g_vblank_seq{0};
std::atomic<bool> g_dump_waits{false};
std::mutex g_vblank_mu;
std::condition_variable g_vblank_cv;

// One refresh of the monitor when it runs at about 60 Hz (59.94, 59.95, ...),
// so the game's frames line up with the ones the window shows.
std::chrono::nanoseconds vblank_period() {
  const double hz = display::refresh_hz();
  return std::chrono::nanoseconds(int64_t(1e9 / ((hz >= 58.0 && hz <= 62.0) ? hz : 60.0)));
}

void start_vblank() {
  std::thread([] {
    auto next = std::chrono::steady_clock::now();
    uint64_t n = 0, ticks = 0;
    for (;;) {
      next += vblank_period();
      std::this_thread::sleep_until(next);
      if (std::chrono::steady_clock::now() > next + std::chrono::milliseconds(100))
        next = std::chrono::steady_clock::now();  // the process was stopped: don't race to catch up
      {
        std::lock_guard<std::mutex> lk(g_vblank_mu);
        g_vblank_seq.fetch_add(1, std::memory_order_release);
      }
      g_vblank_cv.notify_all();
      if (++ticks % 300 == 0)
        log("stats: %llu vblanks, %llu GPU kick-offs, %llu methods; D3D's vblank count %u", (unsigned long long)n,
            (unsigned long long)gpu::kickoffs(), (unsigned long long)gpu::methods_seen(), M32(0x003931C8u));
      {  // how flips line up with vblanks: 1 per tick is smooth at 60 fps
        static uint64_t last_flips = 0, last_dropped = 0, hist[4] = {};
        const uint64_t f = gpu::flips();
        hist[std::min<uint64_t>(f - last_flips, 3)]++;
        last_flips = f;
        if (ticks % 600 == 0) {
          const uint64_t d = display::dropped();
          log("display: vblanks with 0/1/2/3+ flips: %llu/%llu/%llu/%llu, %llu frames dropped, longest gap %.1f ms",
              (unsigned long long)hist[0], (unsigned long long)hist[1], (unsigned long long)hist[2],
              (unsigned long long)hist[3], (unsigned long long)(d - last_dropped), gpu::longest_flip_gap_ms());
          last_dropped = d;
          hist[0] = hist[1] = hist[2] = hist[3] = 0;
        }
      }
      if (ticks % 300 == 0) token::log_shares();
      // SIGUSR1, or a GPU that has had almost no work for 10 s while the game
      // runs (a hang behind a blank screen): log what every thread waits on.
      if (g_dump_waits.exchange(false)) kernel::log_wait_state();
      if (ticks % 300 == 0) {
        static uint64_t last_methods = 0;
        static int idle = 0;
        const uint64_t m = gpu::methods_seen();
        idle = (ticks > 3600 && m - last_methods < 50000) ? idle + 1 : 0;
        last_methods = m;
        if (idle == 2) {
          log("hw: the GPU got almost no work for 10 s: logging thread state");
          kernel::log_wait_state();
        }
      }
      if (ticks % 300 == 0 && std::getenv("UC2_GPU_HIST")) gpu::log_histogram();
      if (ticks % 300 == 0) apu::log_writes();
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

void request_wait_dump() { g_dump_waits = true; }

uint64_t vblanks() { return g_vblank_seq.load(std::memory_order_acquire); }

void wait_vblank_after(uint64_t seq) {
  std::unique_lock<std::mutex> lk(g_vblank_mu);
  g_vblank_cv.wait_for(lk, std::chrono::milliseconds(50), [&] { return g_vblank_seq.load() > seq; });
}

void init() {
  struct Reg { uint32_t va, value; const char *why; };
  static const Reg kRegs[] = {
      // DSOUND start-up waits for the APU state register 0xFE820010 (& ~3) to
      // reach successive states (>= 0x20 at 0x2feb4e, >= 0x48 at 0x2fc622).
      // Interim: report the state past all of them; M5 replaces DSOUND.
      {0xFE820010u, 0xFCu, "APU state: running"},
  };
  for (const Reg &r : kRegs) {
    std::memcpy(uc2_mem + r.va, &r.value, 4);
    log("hw: 0x%08x = 0x%08x (%s)", r.va, r.value, r.why);
  }
  ac97::init();
  nic::init();
  // NV2A command FIFO status: empty. Commands are run when PUT is written, so
  // the FIFO never holds any (Direct3D's idle wait at 0x38945e).
  M32(0xFD003214u) = 0x10;  // NV_PFIFO_CACHE1_STATUS: low mark (empty)
  M32(0xFD002400u) = 0x10;  // NV_PFIFO_RUNOUT_STATUS: low mark (empty)
  M32(0xFD003220u) = 0x10;  // NV_PFIFO_CACHE1_DMA_PUSH
  token::set_tick_hook(tick);
  start_vblank();
}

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
  for (unsigned i = 0; i < g_n_mailboxes; i++)
    if (M32(g_mailboxes[i])) M32(g_mailboxes[i]) = 0;
  gpu::poll();
  hle::xinput_tick();
  apu::tick();
  nic::tick();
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
  if (addr >= apu::BASE && addr < apu::BASE + apu::SIZE) {
    apu::on_write(addr, value, size);
    return;
  }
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
  if (addr >= ac97::BASE && addr < ac97::BASE + 0x1000) ac97::on_write(addr, value, size);
  if (addr >= nic::BASE && addr < nic::BASE + nic::SIZE) nic::on_write(addr, value, size);
}

}  // namespace uc2rt::hw
