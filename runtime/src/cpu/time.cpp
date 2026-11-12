// Guest time (see time.h) and the time kernel exports.
#include "cpu/time.h"

#include <time.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>

#include "cpu/thread.h"
#include "cpu/token.h"
#include "kernel/dispatch.h"
#include "kernel/objects.h"

namespace uc2rt::clock {
namespace {

int64_t host_mono() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

const int64_t g_boot_ns = host_mono();
std::atomic<int64_t> g_offset{0};  // NtSetSystemTime, 100-ns units

int64_t host_system_time() {
  timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return EPOCH_1601_TO_1970 + int64_t(ts.tv_sec) * 10000000 + ts.tv_nsec / 100;
}

timespec to_timespec(int64_t ns) {
  if (ns < 0) ns = 0;
  return timespec{time_t(ns / 1000000000), long(ns % 1000000000)};
}

// ---- KeTickCount: milliseconds since boot, rewritten every 1 ms by a host
// thread (not a guest thread: it never takes the token). The 32-bit store is
// atomic for the guest's reads.
std::atomic<uint32_t *> g_tick{nullptr};

void tick_thread() {
  int64_t next = host_mono();
  for (;;) {
    next += 1000000;
    timespec ts = to_timespec(next);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {
    }
    if (uint32_t *p = g_tick.load(std::memory_order_relaxed))
      __atomic_store_n(p, uint32_t(mono_ns() / 1000000), __ATOMIC_RELAXED);
  }
}

void init_tick_count(uint8_t *host, uint32_t, uint32_t) {
  uint32_t *p = reinterpret_cast<uint32_t *>(host);
  __atomic_store_n(p, uint32_t(mono_ns() / 1000000), __ATOMIC_RELAXED);
  g_tick.store(p, std::memory_order_relaxed);
  static std::once_flag once;
  std::call_once(once, [] { std::thread(tick_thread).detach(); });
}

// KeTimeIncrement: the clock interrupt period in 100-ns units (1 ms).
void init_time_increment(uint8_t *host, uint32_t, uint32_t) {
  const uint32_t v = 10000;
  std::memcpy(host, &v, 4);
}

}  // namespace

uint64_t mono_ns() { return uint64_t(host_mono() - g_boot_ns); }
uint64_t tsc() { return uint64_t((unsigned __int128)mono_ns() * TSC_HZ / 1000000000u); }
int64_t system_time() { return host_system_time() + g_offset.load(std::memory_order_relaxed); }
int64_t system_time_offset() { return g_offset.load(std::memory_order_relaxed); }

}  // namespace uc2rt::clock

using namespace uc2rt;

UC2_KDATA(KeTickCount, 0, clock::init_tick_count);
UC2_KDATA(KeTimeIncrement, 0, clock::init_time_increment);
namespace {
// Code that polls the clock is usually waiting for something an interrupt
// will do (DirectSound's stop, 0x2fc900, spins on KeQuerySystemTime until
// the audio interrupt's DPC confirms it). On the console the interrupt cuts
// in at once; here its DPC needs the token, so a clock read with interrupt
// work pending hands the token over when the call returns (as KfLowerIrql
// does), instead of spinning out the rest of the quantum.
void let_interrupts_in() {
  if (!kernel::dpc_pending()) return;
  if (token::SchedState *s = token::self())
    if (s->irql.load(std::memory_order_relaxed) < token::DISPATCH_LEVEL)
      s->pending_yield.store(1, std::memory_order_relaxed);
}
}  // namespace


UC2_KERNEL(KeQueryPerformanceCounter) {
  let_interrupts_in();
  return clock::tsc();
}
UC2_KERNEL(KeQueryPerformanceFrequency) { return clock::TSC_HZ; }


// KeQuerySystemTime(OUT PLARGE_INTEGER CurrentTime): VOID.
UC2_KERNEL(KeQuerySystemTime) {
  M64(a[0]) = uint64_t(clock::system_time());
  let_interrupts_in();
  return 0;
}

// NtSetSystemTime(PLARGE_INTEGER SystemTime OPTIONAL, OUT PLARGE_INTEGER
// PreviousTime OPTIONAL): the guest's clock moves, the host's does not (an
// offset applied to KeQuerySystemTime and absolute delays).
UC2_KERNEL(NtSetSystemTime) {
  const int64_t now = clock::system_time();
  if (a[1]) M64(a[1]) = uint64_t(now);
  if (a[0]) {
    const int64_t want = int64_t(M64(a[0]));
    clock::g_offset.fetch_add(want - now, std::memory_order_relaxed);
  }
  return 0;
}

// KeStallExecutionProcessor(ULONG MicroSeconds): busy-waits with the token
// held, as the CPU does; a tick during the stall still preempts the thread
// when it is preemptible (the stall loop is a safepoint, like a guest loop).
UC2_KERNEL(KeStallExecutionProcessor) {
  const uint64_t end = clock::mono_ns() + uint64_t(a[0]) * 1000u;
  while (clock::mono_ns() < end) {
    if (c.preempt) token::safepoint(&c);
    __builtin_ia32_pause();
  }
  let_interrupts_in();
  return 0;
}

// KeDelayExecutionThread(KPROCESSOR_MODE WaitMode, BOOLEAN Alertable,
// PLARGE_INTEGER Interval): negative = relative 100-ns units, positive =
// absolute system time, 0 = yield. The token is released while sleeping.
// An alertable UserMode delay is a wait on no objects (kernel/wait.cpp): a
// queued user APC ends it with STATUS_USER_APC after running the APC.
UC2_KERNEL(KeDelayExecutionThread) {
  const int64_t iv = int64_t(M64(a[2]));
  if ((a[1] & 0xFF) && uint8_t(a[0]) == kernel::UserMode) {
    const uint32_t st = kernel::wait(c, nullptr, 0, false, true, kernel::UserMode, &iv);
    if (st == kernel::STATUS_USER_APC) return st;
    if (iv == 0) token::yield();
    return 0;
  }
  if (iv == 0) {
    token::yield();
    return 0;
  }
  clockid_t clk;
  timespec ts;
  if (iv < 0) {
    const int64_t rel = iv == INT64_MIN ? INT64_MAX / 100 : (-iv > INT64_MAX / 100 ? INT64_MAX / 100 : -iv);
    clk = CLOCK_MONOTONIC;
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    const __int128 t = __int128(now.tv_sec) * 1000000000 + now.tv_nsec + __int128(rel) * 100;
    const __int128 cap = __int128(INT64_MAX);
    ts = clock::to_timespec(int64_t(t > cap ? cap : t));
  } else {
    // Guest system time -> host CLOCK_REALTIME.
    clk = CLOCK_REALTIME;
    const int64_t host_100ns = iv - clock::system_time_offset() - clock::EPOCH_1601_TO_1970;
    if (host_100ns <= 0) return 0;
    ts = clock::to_timespec(host_100ns > INT64_MAX / 100 ? INT64_MAX : host_100ns * 100);
  }
  {
    blocking_region b;
    while (clock_nanosleep(clk, TIMER_ABSTIME, &ts, nullptr) == EINTR) {
    }
  }
  return 0;  // STATUS_SUCCESS
}
