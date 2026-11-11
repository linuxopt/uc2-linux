// The CPU token and safepoint preemption (see token.h and thread.h).
//
// on_tick() is the only code that runs in signal context, and it is a
// single store. Everything else runs in ordinary thread context.
#include "cpu/token.h"

#include <cstdio>

#include <cstdlib>

#include <vector>

#include <map>

#include <algorithm>

#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstring>
#include <mutex>
#include <string>

namespace uc2rt::token {
namespace {

std::atomic<uint32_t> g_next{0};     // next ticket to hand out
std::atomic<uint32_t> g_serving{0};  // ticket that holds the token (futex word)
std::atomic<uint32_t> g_quantum_us{2000};
Stats g_stats;

thread_local SchedState *tl_sched = nullptr;
// Read by the signal handler: initial-exec, so no __tls_get_addr.
__attribute__((tls_model("initial-exec"))) thread_local GuestContext *tl_ctx = nullptr;

long futex(std::atomic<uint32_t> *word, int op, uint32_t val) {
  return syscall(SYS_futex, reinterpret_cast<uint32_t *>(word), op, val, nullptr, nullptr, 0);
}

int64_t now_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

uint32_t take_ticket() { return g_next.fetch_add(1, std::memory_order_seq_cst); }

std::mutex g_all_mu;
std::vector<SchedState *> g_all;  // bound guest threads (UC2_SCHED_LOG)

void wait_turn(uint32_t t) {
  for (;;) {
    const uint32_t s = g_serving.load(std::memory_order_seq_cst);
    if (s == t) return;
    futex(&g_serving, FUTEX_WAIT_PRIVATE, s);  // EAGAIN/EINTR: re-check
  }
}

void raw_acquire() { wait_turn(take_ticket()); }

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
  if (tl_ctx) tl_ctx->preempt = 0;  // a tick from before the wait is stale
  s->holds.store(1, std::memory_order_relaxed);
  arm(s, true);
}

// SIGRTMIN+1: request a safepoint. Nothing else.
void on_tick(int, siginfo_t *, void *) {
  if (GuestContext *c = tl_ctx) c->preempt = 1;
}

}  // namespace

SchedState *self() { return tl_sched; }

void log_shares() {
  static const bool on = std::getenv("UC2_SCHED_LOG") != nullptr;
  if (!on) return;
  static std::map<SchedState *, int64_t> &last = *new std::map<SchedState *, int64_t>;
  std::string line = "sched: token held (ms) by start routine:";
  std::lock_guard<std::mutex> lk(g_all_mu);
  for (SchedState *s : g_all) {
    int64_t held = s->held_ns.load(std::memory_order_relaxed);
    if (s->holds.load(std::memory_order_relaxed)) held += now_ns() - s->acquired_ns.load(std::memory_order_relaxed);
    const int64_t d = held - last[s];
    last[s] = held;
    char b[48];
    std::snprintf(b, sizeof b, " %08x=%lld", s->label, (long long)(d / 1000000));
    line += b;
  }
  log("%s", line.c_str());
}

void bind(SchedState *s, GuestContext *ctx) {
  if (s) {
    install_handler();
    sigevent sev{};
    sev.sigev_notify = SIGEV_THREAD_ID;
    sev.sigev_signo = SIGRTMIN + 1;
    sev._sigev_un._tid = int(gettid());
    if (timer_create(CLOCK_MONOTONIC, &sev, &s->timer) != 0)
      fatal(74, std::string("timer_create for a guest thread failed: ") + std::strerror(errno));
    s->has_timer = true;
    {
      std::lock_guard<std::mutex> lk(g_all_mu);
      g_all.push_back(s);
    }
    tl_sched = s;
    tl_ctx = ctx;
  } else if (tl_sched) {
    {
      std::lock_guard<std::mutex> lk(g_all_mu);
      g_all.erase(std::remove(g_all.begin(), g_all.end(), tl_sched), g_all.end());
    }
    if (tl_sched->has_timer) timer_delete(tl_sched->timer);
    tl_sched->has_timer = false;
    tl_ctx = nullptr;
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
    if (s->holds.load(std::memory_order_relaxed))
      s->held_ns.fetch_add(now_ns() - s->acquired_ns.load(std::memory_order_relaxed), std::memory_order_relaxed);
    s->holds.store(0, std::memory_order_relaxed);
    arm(s, false);
  }
  raw_release();
}

uint32_t waiting() {
  // serving first: next only grows, so next >= serving holds for the pair
  // as read (loading next first could see a serving that advanced past it).
  const uint32_t s = g_serving.load(std::memory_order_seq_cst);
  const uint32_t n = g_next.load(std::memory_order_seq_cst);
  return n != s ? n - s - 1 : 0;  // the holder has ticket `serving`
}

bool yield() {
  // Only the holder can pass the token on (NtYieldExecution and
  // KeDelayExecutionThread(0) also reach here from threads without it).
  if (!tl_sched || !tl_sched->holds.load(std::memory_order_relaxed)) return false;
  if (waiting() == 0) return false;
  // Queue up behind the current waiters before passing the token on, so the
  // next holder already sees this thread waiting (a release-then-acquire
  // would leave a window in which it is in neither place).
  SchedState *s = tl_sched;
  if (s) {
    s->held_ns.fetch_add(now_ns() - s->acquired_ns.load(std::memory_order_relaxed), std::memory_order_relaxed);
    s->holds.store(0, std::memory_order_relaxed);
    arm(s, false);
  }
  const uint32_t t = take_ticket();
  raw_release();
  wait_turn(t);
  if (s) on_acquired(s);
  return true;
}

void leave_runtime(SchedState *s) {
  if (s->pending_yield.load(std::memory_order_relaxed) && preemptible(s)) {
    s->pending_yield.store(0, std::memory_order_relaxed);
    if (yield()) g_stats.deferred_yields.fetch_add(1, std::memory_order_relaxed);
  }
  s->in_runtime.store(0, std::memory_order_relaxed);
}

namespace {
void (*g_tick_hook)() = nullptr;
}
void set_tick_hook(void (*fn)()) { g_tick_hook = fn; }
void run_tick_hook() {
  if (g_tick_hook) g_tick_hook();
}

void safepoint(GuestContext *c) {
  c->preempt = 0;
  run_tick_hook();
  SchedState *s = tl_sched;
  if (!s || !s->holds.load(std::memory_order_relaxed)) return;
  if (s->pending_yield.load(std::memory_order_relaxed) && preemptible(s)) {
    s->pending_yield.store(0, std::memory_order_relaxed);
    if (yield()) g_stats.deferred_yields.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  // A tick queued just before the thread got the token back is not a full
  // quantum of running: ignore it.
  const int64_t min_slice = int64_t(g_quantum_us.load(std::memory_order_relaxed)) * 500;
  if (now_ns() - s->acquired_ns.load(std::memory_order_relaxed) < min_slice || waiting() == 0) return;
  if (preemptible(s)) {
    g_stats.safepoint_yields.fetch_add(1, std::memory_order_relaxed);
    yield();
  } else {
    g_stats.deferred.fetch_add(1, std::memory_order_relaxed);
    s->pending_yield.store(1, std::memory_order_relaxed);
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
