// The CPU token: exactly one guest thread executes guest code at a time.
// The execution model and its rationale are in cpu/thread.h.
//
// - token::acquire / token::release: a FIFO ticket handoff on a futex word
//   (`serving`): a thread takes the next ticket and waits until `serving`
//   reaches it; release advances `serving` and wakes the waiters.
// - Preemption (R11b): each guest thread has a POSIX timer (CLOCK_MONOTONIC,
//   SIGEV_THREAD_ID) that sends SIGRTMIN+1 to it every config().quantum_us
//   while it holds the token (armed on acquire, disarmed on release). The
//   handler only stores ctx->preempt = 1 in the thread's GuestContext. Lifted
//   code polls that field at every function entry and loop header and calls
//   uc2_safepoint, which runs safepoint() below in ordinary thread context:
//   it yields the token when the thread is preemptible (IRQL <
//   DISPATCH_LEVEL, IF = 1), or else sets pending_yield, which hook exits
//   (HookScope: KfLowerIrql, sti, popfd's uc2_set_if, ...) honour. Thread
//   switches therefore happen only between guest instructions, as on the
//   uniprocessor P3, never in the middle of the host code of one.
// - Signal safety: the handler is one store through an initial-exec
//   thread_local pointer. No thread ever blocks in, or hands off the token
//   from, a signal handler. A tick that lands in runtime code just leaves
//   ctx->preempt set; the next safepoint after the hook returns takes it.
#pragma once
#include <signal.h>
#include <time.h>

#include <atomic>
#include <cstdint>

#include <uc2rt/guest.h>

#include "log.h"

namespace uc2rt::token {

constexpr uint8_t DISPATCH_LEVEL = 2;

// Per-guest-thread scheduling state. The preemption handler touches none of
// it (it writes ctx->preempt only); atomics because other threads read some
// fields (tests) and write suspend_count (NtSuspendThread/NtResumeThread).
struct SchedState {
  std::atomic<uint8_t> in_runtime{1};    // inside runtime code (a hook)
  std::atomic<uint8_t> holds{0};         // holds the CPU token
  std::atomic<uint8_t> pending_yield{0}; // a safepoint found the thread not preemptible
  std::atomic<uint8_t> irql{0};          // mirror of KPCR.Irql
  std::atomic<uint8_t> if_on{1};         // mirror of EFLAGS.IF
  std::atomic<uint32_t> suspend_count{0};  // futex word (NtSuspendThread)
  std::atomic<int64_t> acquired_ns{0};   // CLOCK_MONOTONIC at the last acquire
  std::atomic<int64_t> held_ns{0};       // total time holding the token (UC2_SCHED_LOG)
  uint32_t label = 0;                    // the guest start routine (diagnostics)
  timer_t timer{};
  bool has_timer = false;
};
static_assert(std::atomic<uint8_t>::is_always_lock_free && std::atomic<int64_t>::is_always_lock_free);
static_assert(sizeof(std::atomic<uint32_t>) == 4, "futex word");

// The calling thread's scheduling state (nullptr on threads that are not
// guest threads: the test main thread, the tick thread, ...).
SchedState *self();
// Binds `s` and the thread's GuestContext `ctx` (whose preempt field the
// timer sets) to the calling thread and creates its preemption timer;
// bind(nullptr, nullptr) unbinds and deletes the timer.
void bind(SchedState *s, GuestContext *ctx);

// UC2_SCHED_LOG: logs each guest thread's share of the CPU token since the
// last call (from the 5-second stats line).
void log_shares();

// Takes the token (FIFO), then passes the suspend gate (a suspended thread
// gives the token back and sleeps until resumed) and starts a fresh quantum.
// Also callable from threads that are not guest threads (no timer).
UC2RT_API void acquire();
UC2RT_API void release();
// Passes the token to the next waiting thread and waits for it to come back.
// False (and no handoff) when no other thread is waiting, or when the caller
// is not a guest thread holding the token.
UC2RT_API bool yield();
// Number of threads waiting for the token (not counting the holder).
UC2RT_API uint32_t waiting();

// The preemption quantum (default 2000 us, config().quantum_us at boot). A
// change applies from each thread's next acquire.
UC2RT_API void set_quantum_us(uint32_t us);
UC2RT_API uint32_t quantum_us();

// True when a tick at this point may yield: the token is held, IRQL <
// DISPATCH_LEVEL and IF = 1 (in_runtime is the caller's business).
inline bool preemptible(const SchedState *s) {
  return s->holds.load(std::memory_order_relaxed) &&
         s->irql.load(std::memory_order_relaxed) < DISPATCH_LEVEL &&
         s->if_on.load(std::memory_order_relaxed);
}

// Leaves runtime code for guest code: honours pending_yield if the thread
// is preemptible, then clears in_runtime.
void leave_runtime(SchedState *s);
// The safepoint (uc2_safepoint, also KeStallExecutionProcessor's busy loop):
// clears c->preempt; then, for a thread holding the token for at least half a
// quantum with others waiting, yields if preemptible, else sets pending_yield.
// Also honours an earlier pending_yield that has become preemptible.
UC2RT_API void safepoint(GuestContext *c);
// A function run at every safepoint and kernel call of the token holder
// (hw::tick); nullptr for none.
UC2RT_API void set_tick_hook(void (*fn)());
void run_tick_hook();

// Installs the SIGRTMIN+1 handler (idempotent).
void install_handler();

// Counters for the tests.
struct Stats {
  std::atomic<uint64_t> safepoint_yields{0};  // yields made at a safepoint
  std::atomic<uint64_t> deferred{0};          // safepoints that set pending_yield
  std::atomic<uint64_t> deferred_yields{0};   // pending_yield honoured at a hook exit
};
UC2RT_API Stats &stats();

}  // namespace uc2rt::token

namespace uc2rt {

// Brackets every hook entry from lifted code: marks the thread as running
// runtime code and, when it returns to guest code (the outermost scope),
// honours a pending yield. Nests; a no-op on non-guest threads. Never
// held across guest code: hooks that run guest code (uc2_call_indirect)
// close it first, handlers that call back into the guest use GuestScope.
class HookScope {
 public:
  HookScope() : s_(token::self()) {
    if (s_) {
      prev_ = s_->in_runtime.load(std::memory_order_relaxed);
      s_->in_runtime.store(1, std::memory_order_relaxed);
    }
  }
  ~HookScope() {
    if (s_ && !prev_) token::leave_runtime(s_);
  }
  HookScope(const HookScope &) = delete;
  HookScope &operator=(const HookScope &) = delete;

 private:
  token::SchedState *s_;
  uint8_t prev_ = 1;
};

// The inverse, for runtime code that calls guest code (the thread trampoline,
// later DPC routines and exception handlers): guest code runs with
// in_runtime = 0, and runtime code resumes with it set again.
class GuestScope {
 public:
  GuestScope() : s_(token::self()) {
    if (s_) token::leave_runtime(s_);
  }
  ~GuestScope() {
    if (s_) s_->in_runtime.store(1, std::memory_order_relaxed);
  }
  GuestScope(const GuestScope &) = delete;
  GuestScope &operator=(const GuestScope &) = delete;

 private:
  token::SchedState *s_;
};

// A guest thread blocking in the runtime (KeDelayExecutionThread, Task 5's
// waits, blocking I/O) gives up the token for the duration, so the others
// run, and takes it back (FIFO, through the suspend gate) afterwards. A no-op
// on threads that do not hold the token.
class blocking_region {
 public:
  blocking_region() : held_(token::self() && token::self()->holds.load(std::memory_order_relaxed)) {
    if (held_) token::release();
  }
  ~blocking_region() {
    if (held_) token::acquire();
  }
  blocking_region(const blocking_region &) = delete;
  blocking_region &operator=(const blocking_region &) = delete;

 private:
  bool held_;
};

}  // namespace uc2rt
