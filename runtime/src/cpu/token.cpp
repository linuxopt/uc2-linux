// The CPU token and preemption (see token.h and thread.h).
//
// Everything reachable from on_tick() is async-signal-safe: atomics, raw
// futex syscalls, timer_settime and clock_gettime. Keep it that way: no
// locks, no allocation, no logging, no thread-local with a dynamic TLS model
// (tl_sched is initial-exec).
#include "cpu/token.h"

#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstring>
#include <string>
#include <mutex>

namespace uc2rt::token {
namespace {

std::atomic<uint32_t> g_next{0};     // next ticket to hand out
std::atomic<uint32_t> g_serving{0};  // ticket that holds the token (futex word)
std::atomic<uint32_t> g_quantum_us{2000};
Stats g_stats;

__attribute__((tls_model("initial-exec"))) thread_local SchedState *tl_sched = nullptr;

long futex(std::atomic<uint32_t> *word, int op, uint32_t val) {
  return syscall(SYS_futex, reinterpret_cast<uint32_t *>(word), op, val, nullptr, nullptr, 0);
}

int64_t now_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

void raw_acquire() {
  const uint32_t t = g_next.fetch_add(1, std::memory_order_seq_cst);
  for (;;) {
    const uint32_t s = g_serving.load(std::memory_order_seq_cst);
    if (s == t) return;
    futex(&g_serving, FUTEX_WAIT_PRIVATE, s);  // EAGAIN/EINTR: re-check
  }
}

void raw_release() {
  const uint32_t s = g_serving.fetch_add(1, std::memory_order_seq_cst) + 1;
  // Wake only when someone holds a later ticket. A thread that takes ticket s
  // after this load sees serving == s and does not sleep.
  if (g_next.load(std::memory_order_seq_cst) != s) futex(&g_serving, FUTEX_WAKE_PRIVATE, INT_MAX);
}

void arm(SchedState *s, bool on) {
  if (!s->has_timer) return;
  itimerspec it{};
  if (on) {
    const uint32_t q = g_quantum_us.load(std::memory_order_relaxed);
    it.it_value.tv_sec = q / 1000000;
    it.it_value.tv_nsec = long(q % 1000000) * 1000;
    it.it_interval = it.it_value;
  }
  timer_settime(s->timer, 0, &it, nullptr);
}

// After raw_acquire: the suspend gate, then a fresh quantum.
void on_acquired(SchedState *s) {
  for (;;) {
    uint32_t c = s->suspend_count.load(std::memory_order_seq_cst);
    if (c == 0) break;
    raw_release();
    while ((c = s->suspend_count.load(std::memory_order_seq_cst)) != 0)
      futex(&s->suspend_count, FUTEX_WAIT_PRIVATE, c);
    raw_acquire();
  }
  s->pending_yield.store(0, std::memory_order_relaxed);
  s->acquired_ns.store(now_ns(), std::memory_order_relaxed);
  std::atomic_signal_fence(std::memory_order_seq_cst);
  s->holds.store(1, std::memory_order_relaxed);
  std::atomic_signal_fence(std::memory_order_seq_cst);
  arm(s, true);
}

void on_tick(int, siginfo_t *, void *) {
  const int saved_errno = errno;
  SchedState *s = tl_sched;
  if (s && s->holds.load(std::memory_order_relaxed)) {
    // A tick queued while the handler itself waited for the token arrives
    // right after it got the token back: not a full quantum, ignore it.
    const int64_t min_slice = int64_t(g_quantum_us.load(std::memory_order_relaxed)) * 500;
    if (now_ns() - s->acquired_ns.load(std::memory_order_relaxed) >= min_slice && waiting() > 0) {
      if (!s->in_runtime.load(std::memory_order_relaxed) && preemptible(s)) {
        g_stats.handler_yields.fetch_add(1, std::memory_order_relaxed);
        yield();
      } else {
        g_stats.deferred.fetch_add(1, std::memory_order_relaxed);
        s->pending_yield.store(1, std::memory_order_relaxed);
      }
    }
  }
  errno = saved_errno;
}

}  // namespace

SchedState *self() { return tl_sched; }

void bind(SchedState *s) {
  if (s) {
    install_handler();
    sigevent sev{};
    sev.sigev_notify = SIGEV_THREAD_ID;
    sev.sigev_signo = SIGRTMIN + 1;
    sev._sigev_un._tid = int(gettid());
    if (timer_create(CLOCK_MONOTONIC, &sev, &s->timer) != 0)
      fatal(74, std::string("timer_create for a guest thread failed: ") + std::strerror(errno));
    s->has_timer = true;
    tl_sched = s;
  } else if (tl_sched) {
    if (tl_sched->has_timer) timer_delete(tl_sched->timer);
    tl_sched->has_timer = false;
    tl_sched = nullptr;
  }
}

void set_quantum_us(uint32_t us) { g_quantum_us.store(us ? us : 1, std::memory_order_relaxed); }
uint32_t quantum_us() { return g_quantum_us.load(std::memory_order_relaxed); }

void acquire() {
  raw_acquire();
  if (SchedState *s = tl_sched) on_acquired(s);
}

void release() {
  if (SchedState *s = tl_sched) {
    s->holds.store(0, std::memory_order_relaxed);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    arm(s, false);
  }
  raw_release();
}

uint32_t waiting() {
  const uint32_t n = g_next.load(std::memory_order_seq_cst), s = g_serving.load(std::memory_order_seq_cst);
  return n - s > 0 ? n - s - 1 : 0;  // the holder has ticket `serving`
}

bool yield() {
  if (waiting() == 0) return false;
  release();
  acquire();
  return true;
}

void leave_runtime(SchedState *s) {
  for (;;) {
    if (s->pending_yield.load(std::memory_order_relaxed) && preemptible(s)) {
      s->pending_yield.store(0, std::memory_order_relaxed);
      if (yield()) g_stats.deferred_yields.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    std::atomic_signal_fence(std::memory_order_seq_cst);
    s->in_runtime.store(0, std::memory_order_relaxed);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    // A tick between the check and the clear set pending_yield; take it here.
    if (!(s->pending_yield.load(std::memory_order_relaxed) && preemptible(s))) return;
    s->in_runtime.store(1, std::memory_order_relaxed);
    std::atomic_signal_fence(std::memory_order_seq_cst);
  }
}

void poll(SchedState *s) {
  if (s && s->pending_yield.load(std::memory_order_relaxed) && preemptible(s)) {
    s->pending_yield.store(0, std::memory_order_relaxed);
    if (yield()) g_stats.deferred_yields.fetch_add(1, std::memory_order_relaxed);
  }
}

void install_handler() {
  static std::once_flag once;
  std::call_once(once, [] {
    struct sigaction sa{};
    sa.sa_sigaction = on_tick;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGRTMIN + 1, &sa, nullptr) != 0)
      fatal(74, std::string("sigaction(SIGRTMIN+1) failed: ") + std::strerror(errno));
  });
}

Stats &stats() { return g_stats; }

}  // namespace uc2rt::token
