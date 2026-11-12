// The wait engine: the side table of host waiters, wait satisfaction, signal
// operations, thread objects, user APCs, and the wait exports. The model and
// the locking rules are in objects.h.
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "cpu/time.h"
#include "kernel/dispatch.h"
#include "kernel/objects.h"

namespace uc2rt::kernel {
namespace {

using Clock = std::chrono::steady_clock;

// The state below is never destroyed: the DPC and timer threads, and guest
// threads still blocked when the process exits, keep using it after main
// returns (a destroyed condition variable with waiters blocks the exit).
std::mutex &g_mu = *new std::mutex;  // the dispatcher lock

struct Waiter {
  const uint32_t *objs;
  uint32_t n;
  bool all;
  uint32_t kthread;
  bool done = false;
  uint32_t status = 0;
  std::condition_variable cv;
};

// Object VA -> its blocked waiters, FIFO. Entries exist only while non-empty.
std::unordered_map<uint32_t, std::vector<Waiter *>> &g_waiters =
    *new std::unordered_map<uint32_t, std::vector<Waiter *>>;

struct Apc {
  uint32_t routine, context, arg1, arg2;
};
struct ThreadState {
  std::deque<Apc> apcs;
  Waiter *alertable = nullptr;    // its alertable UserMode wait in progress
  std::vector<uint32_t> mutants;  // mutants it owns (for abandonment)
};
std::unordered_map<uint32_t, ThreadState> &g_threads = *new std::unordered_map<uint32_t, ThreadState>;  // by KTHREAD VA

std::atomic<uint32_t> g_next_fake{0};
thread_local uint32_t tl_fake_kthread = 0;

[[noreturn]] void bad_object(uint32_t obj, const char *what) {
  char buf[160];
  std::snprintf(buf, sizeof buf, "%s: guest object 0x%08x has dispatcher type %u, which is not waitable", what, obj,
                unsigned(M8(obj + disp::Type)));
  fatal(77, buf);
}

void check_waitable(uint32_t obj) {
  switch (M8(obj + disp::Type)) {
    case EventNotificationObject:
    case EventSynchronizationObject:
    case MutantObject:
    case SemaphoreObject:
    case ThreadObject:
    case TimerNotificationObject:
    case TimerSynchronizationObject: return;
    default: bad_object(obj, "wait");
  }
}

int32_t state(uint32_t obj) { return int32_t(M32(obj + disp::SignalState)); }
void set_state(uint32_t obj, int32_t v) { M32(obj + disp::SignalState) = uint32_t(v); }

bool signalled(uint32_t obj, uint32_t kt) {
  if (M8(obj + disp::Type) == MutantObject)
    return state(obj) > 0 || M32(obj + kmutant::OwnerThread) == kt;
  return state(obj) > 0;
}

void forget_mutant(uint32_t kt, uint32_t mut) {
  auto it = g_threads.find(kt);
  if (it == g_threads.end()) return;
  auto &v = it->second.mutants;
  for (size_t i = 0; i < v.size(); i++)
    if (v[i] == mut) {
      v.erase(v.begin() + long(i));
      return;
    }
}

// The side effect of a satisfied wait on `obj`; true when it was an
// abandoned mutant.
bool consume(uint32_t obj, uint32_t kt) {
  switch (M8(obj + disp::Type)) {
    case EventSynchronizationObject:
    case TimerSynchronizationObject: set_state(obj, 0); return false;
    case SemaphoreObject: set_state(obj, state(obj) - 1); return false;
    case MutantObject: {
      const int32_t s = state(obj);
      if (s > 0) {  // free: kt becomes the owner
        M32(obj + kmutant::OwnerThread) = kt;
        g_threads[kt].mutants.push_back(obj);
      }
      set_state(obj, s - 1);
      if (M8(obj + kmutant::Abandoned)) {
        M8(obj + kmutant::Abandoned) = 0;
        return true;
      }
      return false;
    }
    default: return false;  // notification events and timers, threads
  }
}

// NT's wait test: when the wait can be satisfied now, performs it and sets
// w.status.
bool try_satisfy(Waiter &w) {
  if (!w.all) {
    for (uint32_t i = 0; i < w.n; i++)
      if (signalled(w.objs[i], w.kthread)) {
        w.status = (consume(w.objs[i], w.kthread) ? STATUS_ABANDONED : STATUS_SUCCESS) + i;
        return true;
      }
    return false;
  }
  for (uint32_t i = 0; i < w.n; i++)
    if (!signalled(w.objs[i], w.kthread)) return false;
  bool abandoned = false;
  for (uint32_t i = 0; i < w.n; i++) abandoned |= consume(w.objs[i], w.kthread);
  w.status = abandoned ? STATUS_ABANDONED : STATUS_SUCCESS;
  return w.n > 0;
}

void unregister(Waiter &w) {
  for (uint32_t i = 0; i < w.n; i++) {
    auto it = g_waiters.find(w.objs[i]);
    if (it == g_waiters.end()) continue;
    auto &v = it->second;
    for (size_t j = 0; j < v.size(); j++)
      if (v[j] == &w) {
        v.erase(v.begin() + long(j));
        break;
      }
    if (v.empty()) g_waiters.erase(it);
  }
  auto t = g_threads.find(w.kthread);
  if (t != g_threads.end() && t->second.alertable == &w) t->second.alertable = nullptr;
}

// Ends a blocked wait with `status` (dispatcher lock held).
void complete(Waiter &w, uint32_t status) {
  unregister(w);
  w.status = status;
  w.done = true;
  w.cv.notify_one();
}

std::optional<Clock::time_point> deadline_for(const int64_t *timeout) {
  if (!timeout) return std::nullopt;
  const int64_t t = *timeout;
  int64_t rel;  // 100-ns units
  if (t < 0) rel = t == INT64_MIN ? INT64_MAX : -t;
  else rel = t - clock::system_time();  // absolute system time
  if (rel < 0) rel = 0;
  constexpr int64_t CAP = int64_t(100) * 365 * 24 * 3600 * 10000000;  // 100 years
  if (rel > CAP) rel = CAP;
  return Clock::now() + std::chrono::nanoseconds(rel * 100);
}

bool has_apcs(uint32_t kt) {
  auto it = g_threads.find(kt);
  return it != g_threads.end() && !it->second.apcs.empty();
}

// Runs the calling thread's queued user APCs (token held, no lock held).
void deliver_apcs(GuestContext &c, uint32_t kt) {
  for (;;) {
    Apc a;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      auto it = g_threads.find(kt);
      if (it == g_threads.end() || it->second.apcs.empty()) return;
      a = it->second.apcs.front();
      it->second.apcs.pop_front();
    }
    call_guest(c, a.routine, {a.context, a.arg1, a.arg2});
  }
}

}  // namespace

std::mutex &dispatcher_lock() { return g_mu; }

uint32_t current_kthread() {
  if (GuestThread *t = thread::current()) return t->ethread;
  // Host threads (tests, tools): a stand-in identity that is no guest address.
  if (!tl_fake_kthread) tl_fake_kthread = 0xFFFC0000u + 4u * (g_next_fake.fetch_add(1) & 0x3FFFu);
  return tl_fake_kthread;
}

void wake_locked(uint32_t obj) {
  auto it = g_waiters.find(obj);
  if (it == g_waiters.end()) return;
  const std::vector<Waiter *> snapshot = it->second;  // complete() edits the list
  for (Waiter *w : snapshot)
    if (!w->done && try_satisfy(*w)) complete(*w, w->status);
}

uint32_t wait(GuestContext &c, const uint32_t *objs, uint32_t n, bool wait_all, bool alertable, uint8_t mode,
              const int64_t *timeout) {
  for (uint32_t i = 0; i < n; i++) check_waitable(objs[i]);
  const bool user_apcs = alertable && mode == UserMode;
  Waiter w;
  w.objs = objs;
  w.n = n;
  w.all = wait_all;
  w.kthread = current_kthread();
  const auto deadline = deadline_for(timeout);
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (user_apcs && has_apcs(w.kthread)) {
      w.status = STATUS_USER_APC;
      w.done = true;
    } else if (n && try_satisfy(w)) {
      w.done = true;
    } else if (deadline && *deadline <= Clock::now()) {
      w.status = STATUS_TIMEOUT;
      w.done = true;
    } else {
      for (uint32_t i = 0; i < n; i++) g_waiters[objs[i]].push_back(&w);
      if (user_apcs) g_threads[w.kthread].alertable = &w;
    }
  }
  if (!w.done) {
    blocking_region b;  // gives up the token; declared before the lock, so it
    std::unique_lock<std::mutex> lk(g_mu);  // takes the token back after unlocking
    while (!w.done) {
      if (!deadline) w.cv.wait(lk);
      else if (w.cv.wait_until(lk, *deadline) == std::cv_status::timeout && !w.done) complete(w, STATUS_TIMEOUT);
    }
  }
  if (w.status == STATUS_USER_APC) deliver_apcs(c, w.kthread);
  return w.status;
}

int32_t set_event(uint32_t ev) {
  std::lock_guard<std::mutex> lk(g_mu);
  const int32_t prev = state(ev);
  set_state(ev, 1);
  wake_locked(ev);
  return prev;
}

int32_t pulse_event(uint32_t ev) {
  std::lock_guard<std::mutex> lk(g_mu);
  const int32_t prev = state(ev);
  set_state(ev, 1);
  wake_locked(ev);
  set_state(ev, 0);
  return prev;
}

uint32_t release_semaphore(uint32_t sem, int32_t count, int32_t *prev) {
  std::lock_guard<std::mutex> lk(g_mu);
  const int32_t s = state(sem), limit = int32_t(M32(sem + ksem::Limit));
  if (count <= 0 || int64_t(s) + count > limit) return STATUS_SEMAPHORE_LIMIT_EXCEEDED;
  if (prev) *prev = s;
  set_state(sem, s + count);
  wake_locked(sem);
  return STATUS_SUCCESS;
}

uint32_t release_mutant(uint32_t mut, int32_t *prev) {
  const uint32_t kt = current_kthread();
  std::lock_guard<std::mutex> lk(g_mu);
  const int32_t s = state(mut);
  if (s > 0 || M32(mut + kmutant::OwnerThread) != kt) return STATUS_MUTANT_NOT_OWNED;
  if (prev) *prev = s;
  set_state(mut, s + 1);
  if (s + 1 > 0) {
    M32(mut + kmutant::OwnerThread) = 0;
    forget_mutant(kt, mut);
    wake_locked(mut);
  }
  return STATUS_SUCCESS;
}

void init_mutant(uint32_t mut, bool owned) {
  const uint32_t kt = current_kthread();
  std::lock_guard<std::mutex> lk(g_mu);
  M8(mut + disp::Type) = MutantObject;
  M8(mut + disp::Absolute) = 0;
  M8(mut + disp::Size) = uint8_t(kmutant::SIZE / 4);
  M8(mut + disp::Inserted) = 0;
  set_state(mut, owned ? 0 : 1);
  M32(mut + disp::WaitListHead) = M32(mut + disp::WaitListHead + 4) = mut + disp::WaitListHead;
  M32(mut + kmutant::MutantListEntry) = M32(mut + kmutant::MutantListEntry + 4) = 0;
  M32(mut + kmutant::OwnerThread) = owned ? kt : 0;
  M8(mut + kmutant::Abandoned) = 0;
  if (owned) g_threads[kt].mutants.push_back(mut);
}

bool queue_user_apc(GuestThread *t, uint32_t routine, uint32_t context, uint32_t arg1, uint32_t arg2) {
  if (!t || t->terminated.load()) return false;
  std::lock_guard<std::mutex> lk(g_mu);
  ThreadState &ts = g_threads[t->ethread];
  ts.apcs.push_back({routine, context, arg1, arg2});
  if (ts.alertable) complete(*ts.alertable, STATUS_USER_APC);
  return true;
}

size_t waiter_count(uint32_t obj) {
  std::lock_guard<std::mutex> lk(g_mu);
  auto it = g_waiters.find(obj);
  return it == g_waiters.end() ? 0 : it->second.size();
}

void thread_terminated(GuestThread &t) {
  const uint32_t kt = t.ethread;
  std::lock_guard<std::mutex> lk(g_mu);
  wake_locked(kt);
  auto it = g_threads.find(kt);
  if (it == g_threads.end()) return;
  // NT abandons the mutants a thread still owns when it ends.
  const std::vector<uint32_t> owned = it->second.mutants;
  g_threads.erase(it);
  for (uint32_t m : owned) {
    if (M8(m + disp::Type) != MutantObject || M32(m + kmutant::OwnerThread) != kt) continue;
    set_state(m, 1);
    M32(m + kmutant::OwnerThread) = 0;
    M8(m + kmutant::Abandoned) = 1;
    wake_locked(m);
  }
}

void log_wait_state() {
  // Code addresses on a guest stack: dwords that point into the XBE's code
  // (0x11000-0x395000), most recent first: the likely return addresses.
  auto stack_trail = [](uint32_t esp) {
    std::string out;
    char buf[16];
    int found = 0;
    for (uint32_t i = 0; i < 256 && found < 12; i++) {
      const uint32_t v = M32(esp + 4 * i);
      if (v < 0x11000u || v >= 0x395000u) continue;
      std::snprintf(buf, sizeof buf, " %06x", v);
      out += buf;
      found++;
    }
    return out;
  };
  std::lock_guard<std::mutex> lk(g_mu);
  log("waits: %zu objects with blocked waiters", g_waiters.size());
  for (const auto &[obj, list] : g_waiters)
    for (const Waiter *w : list) {
      GuestThread *t = thread::from_kthread(w->kthread);
      log("waits:   thread %u (start 0x%06x) waits on 0x%08x (type %u, state %d)%s of %u; stack:%s", t ? t->id : 0,
          t ? t->sched.label : 0, obj, unsigned(M8(obj + disp::Type)), state(obj), w->all ? " all" : "", w->n,
          t ? stack_trail(t->ctx.r[ESP]).c_str() : "");
    }
  for (const auto &[t, host] : thread::all_threads()) {
    (void)host;
    log("waits: thread %u (start 0x%06x) token %u irql %u in_runtime %u suspend %u; stack:%s", t->id, t->sched.label,
        unsigned(t->sched.holds), unsigned(t->sched.irql), unsigned(t->sched.in_runtime),
        unsigned(t->sched.suspend_count), stack_trail(t->ctx.r[ESP]).c_str());
  }
}

}  // namespace uc2rt::kernel

// ---- Kernel exports ------------------------------------------------------------

using namespace uc2rt;
using namespace uc2rt::kernel;

namespace {

// Resolves handles to referenced objects for an Nt wait; dereferences them
// when it goes out of scope.
struct HandleRefs {
  std::vector<uint32_t> objs;
  ~HandleRefs() {
    for (uint32_t o : objs) ob_dereference(o);
  }
  uint32_t add(uint32_t h) {
    uint32_t va = 0;
    ObKind k;
    const uint32_t st = ob_reference_by_handle(h, 0, &va, &k);
    if (st != STATUS_SUCCESS) return st;
    objs.push_back(va);
    return STATUS_SUCCESS;
  }
};

// The Nt waits: handles -> referenced objects, then the wait.
uint32_t nt_wait(GuestContext &c, const std::vector<uint32_t> &handles, bool wait_all, uint8_t mode, bool alertable,
                 uint32_t timeout_va) {
  HandleRefs refs;
  for (uint32_t h : handles)
    if (const uint32_t st = refs.add(h); st != STATUS_SUCCESS) return st;
  const int64_t to = timeout_va ? int64_t(M64(timeout_va)) : 0;
  return wait(c, refs.objs.data(), uint32_t(refs.objs.size()), wait_all, alertable, mode,
              timeout_va ? &to : nullptr);
}

}  // namespace

// KeWaitForSingleObject(PVOID Object, KWAIT_REASON WaitReason,
//   KPROCESSOR_MODE WaitMode, BOOLEAN Alertable, PLARGE_INTEGER Timeout OPTIONAL)
UC2_KERNEL(KeWaitForSingleObject) {
  const uint32_t obj = a[0];
  const int64_t to = a[4] ? int64_t(M64(a[4])) : 0;
  return wait(c, &obj, 1, false, (a[3] & 0xFF) != 0, uint8_t(a[2]), a[4] ? &to : nullptr);
}

// KeWaitForMultipleObjects(ULONG Count, PVOID Object[], WAIT_TYPE WaitType,
//   KWAIT_REASON WaitReason, KPROCESSOR_MODE WaitMode, BOOLEAN Alertable,
//   PLARGE_INTEGER Timeout OPTIONAL, PKWAIT_BLOCK WaitBlockArray)
// The wait blocks live on the host; WaitBlockArray is not written.
UC2_KERNEL(KeWaitForMultipleObjects) {
  const uint32_t n = a[0];
  if (n == 0 || n > MAXIMUM_WAIT_OBJECTS || a[2] > WaitAny) return STATUS_INVALID_PARAMETER;
  std::vector<uint32_t> objs(n);
  for (uint32_t i = 0; i < n; i++) objs[i] = M32(a[1] + 4 * i);
  const int64_t to = a[6] ? int64_t(M64(a[6])) : 0;
  return wait(c, objs.data(), n, a[2] == WaitAll, (a[5] & 0xFF) != 0, uint8_t(a[4]), a[6] ? &to : nullptr);
}

// NtWaitForSingleObject(HANDLE Handle, BOOLEAN Alertable, PLARGE_INTEGER Timeout OPTIONAL):
// NtWaitForSingleObjectEx with WaitMode = UserMode.
UC2_KERNEL(NtWaitForSingleObject) { return nt_wait(c, {a[0]}, false, UserMode, (a[1] & 0xFF) != 0, a[2]); }

// NtWaitForSingleObjectEx(HANDLE Handle, KPROCESSOR_MODE WaitMode, BOOLEAN Alertable,
//   PLARGE_INTEGER Timeout OPTIONAL)
UC2_KERNEL(NtWaitForSingleObjectEx) {
  return nt_wait(c, {a[0]}, false, uint8_t(a[1]), (a[2] & 0xFF) != 0, a[3]);
}

// NtWaitForMultipleObjectsEx(ULONG Count, HANDLE Handles[], WAIT_TYPE WaitType,
//   KPROCESSOR_MODE WaitMode, BOOLEAN Alertable, PLARGE_INTEGER Timeout OPTIONAL)
UC2_KERNEL(NtWaitForMultipleObjectsEx) {
  const uint32_t n = a[0];
  if (n == 0 || n > MAXIMUM_WAIT_OBJECTS || a[2] > WaitAny) return STATUS_INVALID_PARAMETER;
  std::vector<uint32_t> hs(n);
  for (uint32_t i = 0; i < n; i++) hs[i] = M32(a[1] + 4 * i);
  return nt_wait(c, hs, a[2] == WaitAll, uint8_t(a[3]), (a[4] & 0xFF) != 0, a[5]);
}
