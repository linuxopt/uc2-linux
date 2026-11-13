#include <cstdlib>
#include <cstdio>
#include <string>
// DPCs and timers (see objects.h).
//
// - The DPC queue is a host FIFO of KDPC addresses (KDPC.Inserted in guest
//   memory says whether one is queued). The DPC thread, a runtime guest
//   thread created lazily by the first KeInsertQueueDpc or KeSetTimer(Ex),
//   sits at DISPATCH_LEVEL for good: it sleeps (token released) until there
//   is work, then, holding the token, processes expired timers and runs every
//   queued DPC routine before it sleeps again.
// - Timers: KeSetTimer(Ex) records a host deadline per KTIMER (with a
//   generation, so a cancelled or re-set timer's old expiry is ignored). A
//   host timer thread sleeps until the earliest deadline and moves expired
//   timers to a list for the DPC thread; it never touches guest memory. The
//   DPC thread signals each timer (waking its waiters), re-arms periodic ones
//   and queues the timer's DPC with SystemArgument1/2 = the system time.
// All of this state is under the dispatcher lock.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <thread>

#include "cpu/time.h"
#include "kernel/dispatch.h"
#include "kernel/objects.h"

namespace uc2rt::kernel {
namespace {

using Clock = std::chrono::steady_clock;

// The state below is never destroyed: the DPC and timer threads, and guest
// threads still blocked when the process exits, keep using it after main
// returns (a destroyed condition variable with waiters blocks the exit).
std::deque<uint32_t> &g_dpcs = *new std::deque<uint32_t>;  // queued KDPCs, FIFO
struct Armed {
  uint64_t gen;
  Clock::time_point due;
};
std::map<uint32_t, Armed> &g_timers = *new std::map<uint32_t, Armed>;  // set KTIMERs
std::multimap<Clock::time_point, std::pair<uint32_t, uint64_t>> &g_timer_queue =
    *new std::multimap<Clock::time_point, std::pair<uint32_t, uint64_t>>;
std::deque<std::pair<uint32_t, uint64_t>> &g_expired = *new std::deque<std::pair<uint32_t, uint64_t>>;
uint64_t g_gen = 0;
std::condition_variable &g_dpc_cv = *new std::condition_variable;
std::condition_variable &g_timer_cv = *new std::condition_variable;

// Whether the DPC thread has work: read without the lock by dpc_pending()
// (KfLowerIrql's hot path); written under it by note_work_locked().
std::atomic<bool> g_work{false};
// Raised interrupt vectors waiting for their service routines (FIFO, each
// vector at most once: a level-style interrupt stays pending until serviced).
std::deque<uint32_t> &g_irqs = *new std::deque<uint32_t>;
std::atomic<void (*)()> g_prologues[256];
std::atomic<uint64_t> g_isr_runs[256];
void note_work_locked() {
  g_work.store(!g_dpcs.empty() || !g_expired.empty() || !g_irqs.empty(), std::memory_order_relaxed);
}

std::once_flag g_dpc_once, g_timer_once;
GuestThread *g_dpc_thread = nullptr;

bool insert_locked(uint32_t dpc, uint32_t arg1, uint32_t arg2) {
  if (M8(dpc + kdpc::Inserted)) return false;
  M8(dpc + kdpc::Inserted) = 1;
  M32(dpc + kdpc::SystemArgument1) = arg1;
  M32(dpc + kdpc::SystemArgument2) = arg2;
  g_dpcs.push_back(dpc);
  note_work_locked();
  g_dpc_cv.notify_one();
  return true;
}

// Forgets the armed state of `timer`; true when it was set.
bool cancel_locked(uint32_t timer) {
  auto it = g_timers.find(timer);
  if (it == g_timers.end()) return false;
  const uint64_t gen = it->second.gen;
  for (auto q = g_timer_queue.begin(); q != g_timer_queue.end();)
    q = q->second == std::make_pair(timer, gen) ? g_timer_queue.erase(q) : std::next(q);
  g_timers.erase(it);
  return true;
}

void arm_locked(uint32_t timer, Clock::time_point due, uint64_t gen) {
  g_timers[timer] = Armed{gen, due};
  g_timer_queue.emplace(due, std::make_pair(timer, gen));
  g_timer_cv.notify_one();
}

// DPC thread, token and dispatcher lock held.
void process_expired_locked() {
  while (!g_expired.empty()) {
    const auto [timer, gen] = g_expired.front();
    g_expired.pop_front();
    note_work_locked();
    auto it = g_timers.find(timer);
    if (it == g_timers.end() || it->second.gen != gen) continue;
    const uint8_t type = M8(timer + disp::Type);
    if (type != TimerNotificationObject && type != TimerSynchronizationObject) {
      log("timer at 0x%08x was overwritten while set (type %u); its expiry is dropped", timer, unsigned(type));
      g_timers.erase(it);
      continue;
    }
    M32(timer + disp::SignalState) = 1;
    wake_locked(timer);
    const int32_t period = int32_t(M32(timer + ktimer::Period));
    if (period > 0) {
      const Clock::time_point due = it->second.due + std::chrono::milliseconds(period);
      M64(timer + ktimer::DueTime) += uint64_t(period) * 10000;
      g_timers.erase(it);
      arm_locked(timer, due, gen);
    } else {
      g_timers.erase(it);
      M8(timer + disp::Inserted) = 0;
    }
    if (const uint32_t dpc = M32(timer + ktimer::Dpc)) {
      const uint64_t now = uint64_t(clock::system_time());
      insert_locked(dpc, uint32_t(now), uint32_t(now >> 32));
    }
  }
}

void dpc_main(GuestThread &t) {
  set_irql(t.ctx, token::DISPATCH_LEVEL);  // for good: DPC routines are never preempted
  for (;;) {
    {
      blocking_region b;
      std::unique_lock<std::mutex> lk(dispatcher_lock());
      g_dpc_cv.wait(lk, [] { return !g_dpcs.empty() || !g_expired.empty() || !g_irqs.empty(); });
    }
    // Interrupts first, at their device IRQL, as the hardware would: the
    // service routine (BOOLEAN ServiceRoutine(Interrupt, ServiceContext))
    // typically queues a DPC, which runs below.
    for (;;) {
      uint32_t vector;
      {
        std::lock_guard<std::mutex> lk(dispatcher_lock());
        if (g_irqs.empty()) break;
        vector = g_irqs.front();
        g_irqs.pop_front();
        note_work_locked();
      }
      const uint32_t intr = interrupt_for_vector(vector);
      if (!intr || !M8(intr + kintr::Connected)) continue;
      if (auto *pro = g_prologues[vector & 0xFF].load()) pro();
      g_isr_runs[vector & 0xFF]++;
      set_irql(t.ctx, M8(intr + kintr::Irql));
      call_guest(t.ctx, M32(intr + kintr::ServiceRoutine), {intr, M32(intr + kintr::ServiceContext)});
      M32(intr + kintr::ServiceCount) = M32(intr + kintr::ServiceCount) + 1;
      set_irql(t.ctx, token::DISPATCH_LEVEL);
    }
    for (;;) {
      uint32_t dpc, routine, context, arg1, arg2;
      {
        std::lock_guard<std::mutex> lk(dispatcher_lock());
        process_expired_locked();
        if (g_dpcs.empty()) break;
        dpc = g_dpcs.front();
        g_dpcs.pop_front();
        note_work_locked();
        M8(dpc + kdpc::Inserted) = 0;
        routine = M32(dpc + kdpc::DeferredRoutine);
        context = M32(dpc + kdpc::DeferredContext);
        arg1 = M32(dpc + kdpc::SystemArgument1);
        arg2 = M32(dpc + kdpc::SystemArgument2);
      }
      M32(t.kpcr + kpcr::DpcRoutineActive) = 1;
      // UC2_DPC_LOG=1: the DPC routines run, with counts, every 10 s.
      static const bool dpc_log = std::getenv("UC2_DPC_LOG") != nullptr;
      if (dpc_log) {
        static std::map<uint32_t, uint64_t> &n = *new std::map<uint32_t, uint64_t>;
        static uint64_t last = clock::mono_ns();
        n[routine]++;
        if (clock::mono_ns() - last > 10'000'000'000ull) {
          std::string line;
          for (auto &[r, k] : n) line += " " + std::to_string(k) + "x" + [&] { char b[16]; std::snprintf(b, sizeof b, "%08x", r); return std::string(b); }();
          for (int v = 0; v < 256; v++)
            if (const uint64_t k = g_isr_runs[v].exchange(0)) line += " isr" + std::to_string(v) + "=" + std::to_string(k);
          log("dpc: routines run in 10 s:%s", line.c_str());
          n.clear();
          last = clock::mono_ns();
        }
      }
      call_guest(t.ctx, routine, {dpc, context, arg1, arg2});
      M32(t.kpcr + kpcr::DpcRoutineActive) = 0;
    }
  }
}

void timer_main() {
  std::unique_lock<std::mutex> lk(dispatcher_lock());
  for (;;) {
    if (g_timer_queue.empty()) {
      g_timer_cv.wait(lk);
      continue;
    }
    const auto first = g_timer_queue.begin()->first;
    if (first > Clock::now()) {
      g_timer_cv.wait_until(lk, first);
      continue;
    }
    const auto now = Clock::now();
    while (!g_timer_queue.empty() && g_timer_queue.begin()->first <= now) {
      g_expired.push_back(g_timer_queue.begin()->second);
      g_timer_queue.erase(g_timer_queue.begin());
    }
    note_work_locked();
    g_dpc_cv.notify_one();
  }
}

// Called without the dispatcher lock.
void ensure_threads() {
  std::call_once(g_dpc_once, [] {
    ThreadParams p;
    p.stack_size = 256u << 10;
    p.host_routine = dpc_main;
    g_dpc_thread = thread::create(p);
    if (!g_dpc_thread) fatal(74, "no memory for the DPC thread");
  });
  std::call_once(g_timer_once, [] { std::thread(timer_main).detach(); });
}

// The caller's hook exit lets the DPC thread run if the caller may be preempted.
void nudge() {
  if (token::SchedState *s = token::self())
    if (s->irql.load(std::memory_order_relaxed) < token::DISPATCH_LEVEL)
      s->pending_yield.store(1, std::memory_order_relaxed);
}

uint32_t set_timer(uint32_t timer, int64_t due_time, int32_t period, uint32_t dpc) {
  ensure_threads();
  std::lock_guard<std::mutex> lk(dispatcher_lock());
  const bool was = cancel_locked(timer);
  // Due time in interrupt time (100 ns since boot), as the DueTime field holds it.
  const int64_t now_it = int64_t(clock::mono_ns() / 100);
  int64_t rel = due_time < 0 ? (due_time == INT64_MIN ? INT64_MAX : -due_time) : due_time - clock::system_time();
  if (rel < 0) rel = 0;
  constexpr int64_t CAP = int64_t(100) * 365 * 24 * 3600 * 10000000;
  if (rel > CAP) rel = CAP;
  M8(timer + disp::Absolute) = due_time >= 0 ? 1 : 0;
  M8(timer + disp::Inserted) = 1;
  M32(timer + disp::SignalState) = 0;
  M64(timer + ktimer::DueTime) = uint64_t(now_it + rel);
  M32(timer + ktimer::Dpc) = dpc;
  M32(timer + ktimer::Period) = uint32_t(period);
  arm_locked(timer, Clock::now() + std::chrono::nanoseconds(rel * 100), ++g_gen);
  return was ? 1 : 0;
}

}  // namespace

bool dpc_pending() { return g_work.load(std::memory_order_relaxed); }

void set_interrupt_prologue(uint32_t vector, void (*fn)()) { g_prologues[vector & 0xFF] = fn; }

bool service_interrupt_here(GuestContext &c, uint32_t vector) {
  const uint32_t intr = interrupt_for_vector(vector);
  if (!intr || !M8(intr + kintr::Connected)) return false;
  if (auto *pro = g_prologues[vector & 0xFF].load()) pro();
  g_isr_runs[vector & 0xFF]++;
  const uint8_t old = set_irql(c, M8(intr + kintr::Irql));
  call_guest(c, M32(intr + kintr::ServiceRoutine), {intr, M32(intr + kintr::ServiceContext)});
  M32(intr + kintr::ServiceCount) = M32(intr + kintr::ServiceCount) + 1;
  set_irql(c, old);
  return true;
}

void raise_interrupt(uint32_t vector) {
  ensure_threads();
  std::lock_guard<std::mutex> lk(dispatcher_lock());
  for (uint32_t v : g_irqs)
    if (v == vector) return;  // already pending
  g_irqs.push_back(vector);
  note_work_locked();
  g_dpc_cv.notify_one();
}

}  // namespace uc2rt::kernel

using namespace uc2rt;
using namespace uc2rt::kernel;

// KeInitializeDpc(PKDPC Dpc, PKDEFERRED_ROUTINE DeferredRoutine, PVOID DeferredContext)
UC2_KERNEL(KeInitializeDpc) {
  const uint32_t d = a[0];
  M16(d + kdpc::Type) = kdpc::DpcObject;
  M8(d + kdpc::Inserted) = 0;
  M8(d + kdpc::Inserted + 1) = 0;
  M32(d + kdpc::DeferredRoutine) = a[1];
  M32(d + kdpc::DeferredContext) = a[2];
  return 0;
}

// KeInsertQueueDpc(PRKDPC Dpc, PVOID SystemArgument1, PVOID SystemArgument2):
// FALSE when it is queued already.
UC2_KERNEL(KeInsertQueueDpc) {
  ensure_threads();
  bool queued;
  {
    std::lock_guard<std::mutex> lk(dispatcher_lock());
    queued = insert_locked(a[0], a[1], a[2]);
  }
  if (queued) nudge();
  return queued ? 1 : 0;
}

// KeRemoveQueueDpc(PRKDPC Dpc): FALSE when it was not queued.
UC2_KERNEL(KeRemoveQueueDpc) {
  const uint32_t d = a[0];
  std::lock_guard<std::mutex> lk(dispatcher_lock());
  if (!M8(d + kdpc::Inserted)) return 0;
  for (auto it = g_dpcs.begin(); it != g_dpcs.end(); ++it)
    if (*it == d) {
      g_dpcs.erase(it);
      note_work_locked();
      break;
    }
  M8(d + kdpc::Inserted) = 0;
  return 1;
}

// KeInitializeTimerEx(PKTIMER Timer, TIMER_TYPE Type): Notification (0) or Synchronization (1).
UC2_KERNEL(KeInitializeTimerEx) {
  const uint32_t t = a[0];
  std::lock_guard<std::mutex> lk(dispatcher_lock());
  cancel_locked(t);
  M8(t + disp::Type) = uint8_t(TimerNotificationObject + (a[1] & 1));
  M8(t + disp::Absolute) = 0;
  M8(t + disp::Size) = uint8_t(ktimer::SIZE / 4);
  M8(t + disp::Inserted) = 0;
  M32(t + disp::SignalState) = 0;
  M32(t + disp::WaitListHead) = M32(t + disp::WaitListHead + 4) = t + disp::WaitListHead;
  M64(t + ktimer::DueTime) = 0;
  M32(t + ktimer::TimerListEntry) = M32(t + ktimer::TimerListEntry + 4) = 0;
  M32(t + ktimer::Dpc) = 0;
  M32(t + ktimer::Period) = 0;
  return 0;
}

// KeSetTimer(PKTIMER Timer, LARGE_INTEGER DueTime, PKDPC Dpc OPTIONAL): TRUE
// when the timer was set already (it is reset).
UC2_KERNEL(KeSetTimer) { return set_timer(a[0], int64_t(a.u64(1)), 0, a[3]); }

// KeSetTimerEx(PKTIMER Timer, LARGE_INTEGER DueTime, LONG Period OPTIONAL (ms), PKDPC Dpc OPTIONAL)
UC2_KERNEL(KeSetTimerEx) { return set_timer(a[0], int64_t(a.u64(1)), int32_t(a[3]), a[4]); }

// KeCancelTimer(PKTIMER Timer): TRUE when it was set.
UC2_KERNEL(KeCancelTimer) {
  const uint32_t t = a[0];
  std::lock_guard<std::mutex> lk(dispatcher_lock());
  const bool was = cancel_locked(t);
  M8(t + disp::Inserted) = 0;
  return was ? 1 : 0;
}
