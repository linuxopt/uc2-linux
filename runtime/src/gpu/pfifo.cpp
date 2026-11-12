#include "gpu/pfifo.h"

#include <uc2rt/guest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <map>
#include <mutex>
#include <string>
#include <cstdio>
#include <cstdlib>

#include "cpu/thread.h"
#include "cpu/token.h"
#include "gpu/gfx_settings.h"
#include "gpu/kelvin.h"
#include "gpu/render.h"
#include "hw/mmio.h"
#include "mem/guest_memory.h"

namespace uc2rt::gpu {
namespace {

// The push buffer is addressed by DMA offset = physical address (Direct3D's
// DMA object starts at physical 0): guest VA = KERNEL_WINDOW + offset.
constexpr uint32_t PHYS_MASK = 0x0FFFFFFFu;

std::mutex &g_mu = *new std::mutex;
MethodHandler g_handler = nullptr;
std::atomic<uint64_t> g_methods{0};
std::atomic<uint64_t> g_kicks{0};
uint64_t g_seen[8][2048];  // [subchannel][method / 4] -> count
uint32_t g_return = 0;   // subroutine return address (NV2A has one level)
uint32_t g_sem_offset = 0;  // Kelvin SET_SEMAPHORE_OFFSET

// Where Kelvin's back-end semaphore writes land. The semaphore DMA object
// Direct3D binds covers the dword its device keeps at device+0x30 (its view
// of the GPU's progress); this reads that pointer (reference XBE: device
// pointer at 0x393888) rather than parsing the DMA object from instance
// memory.
uint32_t semaphore_base() {
  const uint32_t dev = M32(0x393888u);
  return dev ? M32(dev + 0x30) : 0;
}
bool g_in_call = false;

uint32_t word(uint32_t dma) { return M32(mem::KERNEL_WINDOW + (dma & PHYS_MASK)); }

void method(uint32_t subch, uint32_t m, uint32_t data) {
  g_methods.fetch_add(1, std::memory_order_relaxed);
  if (g_seen[subch & 7][(m >> 2) & 0x7FF]++ == 0) log("gpu: method sub %u 0x%04x first seen (data 0x%08x)", subch, m, data);
  // Channel-level methods the front-end itself handles.
  if (m == 0x0050) M32(NV_USER_REF) = data;  // SET_REFERENCE: Direct3D's fence counter
  if (m == 0x1d6c) g_sem_offset = data;      // Kelvin SET_SEMAPHORE_OFFSET
  if (m == 0x1d70) {                         // Kelvin BACK_END_WRITE_SEMAPHORE_RELEASE
    if (const uint32_t base = semaphore_base()) M32(base + g_sem_offset) = data;
    // PGRAPH keeps the released value (<< 2) in 0x400B10; Direct3D checks the
    // two agree before trusting the semaphore (0x386ad0).
    M32(0xFD400B10u) = data << 2;
    static int logged = 0;
    if (logged++ < 30) log("gpu: semaphore 0x%08x+0x%x = %u", semaphore_base(), g_sem_offset, data);
  }
  if (subch == 0) kelvin_method(m, data);  // Direct3D binds Kelvin to subchannel 0
  if (g_handler) g_handler(subch, m, data);
}

}  // namespace

void set_method_handler(MethodHandler fn) { g_handler = fn; }
uint64_t methods_seen() { return g_methods.load(std::memory_order_relaxed); }
void log_histogram() {
  std::lock_guard<std::mutex> lk(g_mu);
  std::string line;
  char buf[48];
  for (uint32_t sc = 0; sc < 8; sc++)
  for (uint32_t mi = 0; mi < 2048; mi++) {
    const uint64_t n = g_seen[sc][mi];
    if (!n) continue;
    std::snprintf(buf, sizeof buf, " %u:%04x=%llu", sc, mi << 2, (unsigned long long)n);
    line += buf;
    if (line.size() > 1500) {  // the logger truncates long lines
      log("gpu: method counts%s", line.c_str());
      line.clear();
    }
  }
  if (!line.empty()) log("gpu: method counts%s", line.c_str());
}

uint64_t kickoffs() { return g_kicks.load(std::memory_order_relaxed); }

namespace {
uint32_t g_last_put = 0;   // the PUT value last written
uint32_t g_get = 0;        // where the front-end is (published as GET)
uint32_t g_put = 0;        // where it runs to
bool g_stalled = false;    // waiting for the driver to resume PGRAPH after a trap

constexpr uint32_t PGRAPH = 0xFD400000u;
constexpr uint32_t PGRAPH_INTR = PGRAPH + 0x100, PGRAPH_NSOURCE = PGRAPH + 0x108,
                   PGRAPH_INTR_EN = PGRAPH + 0x140, PGRAPH_TRAPPED_ADDR = PGRAPH + 0x704,
                   PGRAPH_TRAPPED_DATA = PGRAPH + 0x708;
constexpr uint32_t PGRAPH_INTR_ERROR = 1u << 20;

void publish() {
  M32(NV_USER_GET) = g_get;
  // The PFIFO's own copies (Direct3D compares them after a kick-off).
  M32(0xFD003240u) = g_put;  // NV_PFIFO_CACHE1_DMA_PUT
  M32(0xFD003244u) = g_get;  // NV_PFIFO_CACHE1_DMA_GET
}

// A NO_OPERATION with a nonzero parameter traps to the driver (Direct3D
// uses it for CPU callbacks, e.g. patching the jump back from a static push
// buffer before its next use): the method is latched, PGRAPH raises an error
// interrupt and the front-end stops until the driver resumes PGRAPH.
bool trap(uint32_t subch, uint32_t m, uint32_t data) {
  if (m != 0x0100 || data == 0) return false;
  if (!(M32(PGRAPH_INTR_EN) & PGRAPH_INTR_ERROR)) {
    static bool warned = false;
    if (!warned) {
      warned = true;
      log("gpu: NOP trap 0x%08x with PGRAPH error interrupts disabled: ignored", data);
    }
    return false;
  }
  M32(PGRAPH_TRAPPED_ADDR) = (subch << 16) | m;
  M32(PGRAPH_TRAPPED_DATA) = data;
  M32(PGRAPH_NSOURCE) = 1;  // NOTIFICATION
  M32(PGRAPH_INTR) |= PGRAPH_INTR_ERROR;
  return true;
}

// Runs commands from g_get towards g_put; stops early at a trap. g_mu held.
void run() {
  uint32_t guard = 0;
  const uint32_t first_get = g_get;
  while (g_get != g_put) {
    if (++guard > (1u << 24)) {
      log("gpu: push buffer runaway from 0x%08x to 0x%08x: skipping to PUT", first_get, g_put);
      g_get = g_put;
      break;
    }
    const uint32_t h = word(g_get);
    if ((h & 0xE0000003u) == 0x20000000u) {  // old jump
      g_get = h & 0x1FFFFFFCu;
      continue;
    }
    if ((h & 3u) == 1u) {  // jump
      g_get = h & 0xFFFFFFFCu;
      continue;
    }
    if ((h & 3u) == 2u) {  // call
      g_return = g_get + 4;
      g_in_call = true;
      g_get = h & 0xFFFFFFFCu;
      continue;
    }
    if (h == 0x00020000u) {  // return
      if (g_in_call) g_get = g_return;
      else g_get += 4;
      g_in_call = false;
      continue;
    }
    const uint32_t m = h & 0x1FFCu, subch = (h >> 13) & 7u, count = (h >> 18) & 0x7FFu;
    const bool non_incr = (h & 0x40000000u) != 0;
    g_get += 4;
    for (uint32_t i = 0; i < count; i++) {
      const uint32_t mm = non_incr ? m : m + 4 * i, data = word(g_get);
      g_get += 4;
      method(subch, mm, data);
      // A trap stops after its (single-word) method; a trap inside a longer
      // run of data would need the header's state kept, so it is not taken.
      if (i + 1 == count && trap(subch, mm, data)) {
        g_stalled = true;
        publish();
        hw::gpu_interrupt();
        return;
      }
    }
  }
  publish();
}
}  // namespace

void poll() {
  const uint32_t put = M32(NV_USER_PUT);
  if (put == g_last_put || put == 0) return;
  static int logged = 0;
  if (logged++ < 5) log("gpu: PUT moved to 0x%08x without a hooked store (was 0x%08x)", put, g_last_put);
  put_written(put);
}

// FLIP_STALL: on the console the GPU stalls there until the display has
// taken the frame (the next vertical blank), which holds the game to the
// refresh rate. The kick-off that ran into it waits here, after the command
// lock is released and without the CPU token, until the frame's slot under
// the frame-rate limit (Display tab; 0 = unlimited).
namespace {
std::atomic<bool> g_flip_pending{false};

double g_pace_ms = 0.0;
uint64_t g_paced = 0;

void pace_flip() {
  if (!g_flip_pending.exchange(false, std::memory_order_acq_rel)) return;
  struct Collect {  // after the wait: the GPU has had the frame slot to finish
    ~Collect() {
      std::lock_guard<std::mutex> lk(g_mu);
      render::collect_reports();
    }
  } collect;
  const int limit = gfx_settings().fps_limit;
  if (limit <= 0) return;
  using clock = std::chrono::steady_clock;
  if (limit == 60) {
    // The console's flip waits for the vertical blank: one flip per vblank,
    // on the same clock as the game's vblank interrupt (hw/mmio.cpp). A
    // frame that took longer has missed its vblank already and doesn't wait.
    static uint64_t last = 0;
    if (hw::vblanks() <= last) {
      const auto t0 = clock::now();
      blocking_region br;
      hw::wait_vblank_after(last);
      g_pace_ms += std::chrono::duration<double, std::milli>(clock::now() - t0).count();
    }
    last = hw::vblanks();
    if (++g_paced % 600 == 0) {
      log("gpu: frame pacing: waited %.2f ms per frame for the vblank", g_pace_ms / 600.0);
      g_pace_ms = 0.0;
    }
    return;
  }
  static clock::time_point next = clock::now();
  const auto period = std::chrono::nanoseconds(1000000000ll / limit);
  const auto now = clock::now();
  if (next > now + 4 * period) next = now;  // a long pause (loading): don't race to catch up
  if (next > now) {
    blocking_region br;
    std::this_thread::sleep_until(next);
    g_pace_ms += std::chrono::duration<double, std::milli>(next - now).count();
  }
  g_paced++;
  next = std::max(next, now) + period;
  if (g_paced % 600 == 0) {
    log("gpu: frame pacing: slept %.2f ms per frame for the %d fps limit", g_pace_ms / 600.0, limit);
    g_pace_ms = 0.0;
  }
}

}  // namespace

namespace {
std::atomic<uint64_t> g_flips{0};
std::atomic<int64_t> g_last_flip_ns{0}, g_longest_gap_ns{0};
}  // namespace

void note_flip() {
  const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  const int64_t last = g_last_flip_ns.exchange(now, std::memory_order_relaxed);
  if (last && now - last > g_longest_gap_ns.load(std::memory_order_relaxed))
    g_longest_gap_ns.store(now - last, std::memory_order_relaxed);
  g_flips.fetch_add(1, std::memory_order_relaxed);
  g_flip_pending.store(true, std::memory_order_release);
}

uint64_t flips() { return g_flips.load(std::memory_order_relaxed); }
double longest_flip_gap_ms() { return g_longest_gap_ns.exchange(0, std::memory_order_relaxed) / 1e6; }

namespace {
// The wait for the flip's slot holds the thread that made the frame: the
// game's. A flip run from the DPC thread (Direct3D's interrupt DPC resuming
// PGRAPH after a trap) leaves the wait to the game thread's next kick-off;
// waiting there kept the DPC thread from servicing every other device (the
// APU's interrupts stopped, and with them the game's sound streams).
struct PaceAfter {
  ~PaceAfter() {
    if (const GuestThread *t = thread::current(); t && t->params.host_routine) return;
    pace_flip();
  }
};
}  // namespace

void put_written(uint32_t put) {
  PaceAfter pace;  // runs after the lock below is released
  std::lock_guard<std::mutex> lk(g_mu);
  g_last_put = put;
  if (g_get == 0) g_get = put & PHYS_MASK;  // first kick: nothing before it is known
  g_put = put & PHYS_MASK;
  g_kicks.fetch_add(1, std::memory_order_relaxed);
  static int kicks = 0;
  if (kicks++ < 30) log("gpu: kick-off to 0x%08x (%llu methods so far)", put, (unsigned long long)methods_seen());
  if (g_stalled) {
    M32(0xFD003240u) = g_put;
    return;  // runs on when the driver resumes PGRAPH
  }
  run();
}

void pgraph_resumed() {
  PaceAfter pace;
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_stalled || (M32(PGRAPH_INTR) & PGRAPH_INTR_ERROR)) return;
  g_stalled = false;
  run();
}

}  // namespace uc2rt::gpu
