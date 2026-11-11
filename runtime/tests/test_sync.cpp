// Dispatcher objects, waits, DPCs, timers, handles and critical sections
// (Task 5). Guest threads run scripts (sync_guest.c) of kernel calls; the
// test thread takes the CPU token around its own kernel calls so that it
// never touches guest memory while a guest thread runs.
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <thread>
#include <vector>

#include "cpu/indirect.h"
#include "cpu/thread.h"
#include "cpu/time.h"
#include "cpu/token.h"
#include "kernel/dispatch.h"
#include "kernel/objects.h"
#include "mem/guest_memory.h"
#include "sync_guest.h"

using namespace uc2rt;

namespace {

enum : uint32_t {
  O_KeCancelTimer = 97, O_KeConnectInterrupt = 98, O_KeDelayExecutionThread = 99,
  O_KeDisconnectInterrupt = 100, O_KeInitializeDpc = 107, O_KeInitializeInterrupt = 109,
  O_KeInitializeTimerEx = 113, O_KeInsertQueueDpc = 119, O_KeQueryPerformanceCounter = 126,
  O_KeRaiseIrqlToDpcLevel = 129, O_KeRemoveQueueDpc = 137, O_KeSetEvent = 145, O_KeSetTimer = 149,
  O_KeSetTimerEx = 150, O_KeSynchronizeExecution = 153, O_KeWaitForMultipleObjects = 158,
  O_KeWaitForSingleObject = 159, O_KfLowerIrql = 161, O_NtClearEvent = 186, O_NtClose = 187,
  O_NtCreateEvent = 189, O_NtCreateMutant = 192, O_NtCreateSemaphore = 193, O_NtDuplicateObject = 197,
  O_NtPulseEvent = 205, O_NtReleaseMutant = 221, O_NtReleaseSemaphore = 222, O_NtSetEvent = 225,
  O_NtWaitForSingleObject = 233, O_NtWaitForSingleObjectEx = 234, O_NtWaitForMultipleObjectsEx = 235,
  O_NtYieldExecution = 238, O_ObReferenceObjectByHandle = 246, O_PsCreateSystemThreadEx = 255,
  O_RtlEnterCriticalSection = 277, O_RtlInitializeCriticalSection = 291, O_RtlLeaveCriticalSection = 294,
  O_RtlTryEnterCriticalSection = 306, O_ExEventObjectType = 16, O_PsThreadObjectType = 259
};
constexpr uint32_t STATUS_TIMEOUT = 0x102, STATUS_ABANDONED = 0x80, STATUS_USER_APC = 0xC0,
                   STATUS_INVALID_HANDLE = 0xC0000008, STATUS_OBJECT_TYPE_MISMATCH = 0xC0000024,
                   STATUS_MUTANT_NOT_OWNED = 0xC0000046, STATUS_SEMAPHORE_LIMIT_EXCEEDED = 0xC0000047,
                   STATUS_OBJECT_NAME_EXISTS = 0x40000000, STATUS_NO_YIELD_PERFORMED = 0x40000024;
constexpr uint64_t TICKS_PER_MS = clock::TSC_HZ / 1000;

const UC2FuncEntry kTable[] = {
    {A_SG_RUN, sg_run}, {A_SG_DPC, sg_dpc}, {A_SG_APC, sg_apc}, {A_SG_SYNC, sg_sync_routine}};

uint32_t g_scratch = 0;  // host-call stack and slots
uint32_t g_data = 0;     // 64 KiB of test data: objects, scripts, results

void env() {
  static bool done = false;
  if (done) return;
  REQUIRE(mem::init());
  static mem::PhysAlloc phys;
  static mem::VirtAlloc virt(phys);
  kernel::init(phys);
  thread::init(phys, virt);
  const uint32_t pa = phys.alloc(0x10000, 0, mem::phys_bytes(), mem::PAGE_SIZE);
  REQUIRE(pa != mem::UNMAPPED);
  g_scratch = mem::KERNEL_WINDOW + pa;
  const uint32_t dpa = phys.alloc(0x10000, 0, mem::phys_bytes(), mem::PAGE_SIZE);
  REQUIRE(dpa != mem::UNMAPPED);
  g_data = mem::KERNEL_WINDOW + dpa;
  sg_scratch = g_data + 0xFFF0;
  // The object-type data exports the game imports (ObReferenceObjectByHandle's ObjectType).
  const uint32_t ords[] = {O_ExEventObjectType, O_PsThreadObjectType};
  kernel::init_thunks(g_scratch + 0x9000, ords, 2);
  set_func_table(kTable, sizeof kTable / sizeof kTable[0]);
  done = true;
}

void reset(uint32_t quantum_us = 2000) {
  env();
  std::memset(uc2_mem + g_data, 0, 0x10000);
  token::set_quantum_us(quantum_us);
}

// Data areas inside g_data.
uint32_t obj(uint32_t i) { return g_data + 0x100 + 0x40 * i; }    // objects (0x40 apart)
uint32_t slot(uint32_t i) { return g_data + 0x1000 + 4 * i; }     // result words
uint32_t script_area(uint32_t i) { return g_data + 0x4000 + 0x800 * i; }

// A kernel call from the test thread, on the scratch stack, holding the token.
// take_token = false: the caller holds it, or the call must not wait for it.
uint64_t hk(uint32_t ord, std::initializer_list<uint32_t> args, bool take_token = true) {
  if (take_token) token::acquire();
  GuestContext c;
  std::memset(&c, 0, sizeof c);
  c.r[ESP] = g_scratch + 0x8000;
  c.eflags_rest = 0x202;
  c.fcw = 0x037F;
  c.mxcsr = 0x1F80;
  std::vector<uint32_t> v(args);
  for (size_t i = v.size(); i-- > 0;) {
    c.r[ESP] -= 4;
    M32(c.r[ESP]) = v[i];
  }
  c.r[ESP] -= 4;
  M32(c.r[ESP]) = 0x00011FF0u;
  uc2_kernel_call(&c, ord);
  const uint64_t r = c.r[EAX] | (uint64_t(c.r[EDX]) << 32);
  if (take_token) token::release();
  return r;
}
uint32_t hk32(uint32_t ord, std::initializer_list<uint32_t> args, bool take_token = true) {
  return uint32_t(hk(ord, args, take_token));
}

class Script {
 public:
  explicit Script(uint32_t area) : va_(area), at_(area) { std::memset(uc2_mem + area, 0, 0x800); }
  Script &op(uint32_t op, uint32_t ord, std::initializer_list<uint32_t> args, uint32_t res = 0,
             uint32_t ind = 0) {
    M32(at_ + SG_R_OP) = op;
    M32(at_ + SG_R_ORD) = ord;
    M32(at_ + SG_R_N) = uint32_t(args.size()) | (ind << 8);
    uint32_t i = 0;
    for (uint32_t a : args) M32(at_ + SG_R_ARGS + 4 * i++) = a;
    M32(at_ + SG_R_RES) = res;
    at_ += SG_REC;
    REQUIRE(at_ < va_ + 0x800);
    return *this;
  }
  Script &k(uint32_t ord, std::initializer_list<uint32_t> args, uint32_t res = 0, uint32_t ind = 0) {
    return op(SG_KCALL, ord, args, res, ind);
  }
  Script &tsc(uint32_t res) { return op(SG_KCALL64, O_KeQueryPerformanceCounter, {}, res); }
  Script &spin(uint32_t n) { return op(SG_SPIN, 0, {n}); }
  Script &store(uint32_t addr, uint32_t v) { return op(SG_STORE, 0, {addr, v}); }
  Script &inc(uint32_t addr) { return op(SG_INC, 0, {addr}); }
  Script &waitflag(uint32_t addr) { return op(SG_WAITFLAG, 0, {addr}); }
  Script &copy(uint32_t from, uint32_t to) { return op(SG_COPY, 0, {from, to}); }
  uint32_t va() const { return va_; }

 private:
  uint32_t va_, at_;
};

struct Spawned {
  GuestThread *t;
  uint32_t handle;
};

Spawned spawn(const Script &s, bool take_token = true) {
  const uint32_t hslot = g_scratch + 0x100;
  M32(hslot) = 0;
  const uint32_t st =
      hk32(O_PsCreateSystemThreadEx, {hslot, 0, 0, 0, 0, A_SG_RUN, s.va(), 0, 0, 0}, take_token);
  REQUIRE(st == 0);
  Spawned r{thread::from_handle(M32(hslot)), M32(hslot)};
  REQUIRE(r.t != nullptr);
  return r;
}

bool join(const Spawned &s, double seconds = 10) { return thread::wait_terminated(s.t, int64_t(seconds * 1e9)); }

template <class F>
bool eventually(F f, double seconds = 5) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
  while (std::chrono::steady_clock::now() < end) {
    if (f()) return true;
    usleep(500);
  }
  return f();
}

bool waiters(uint32_t va, size_t n) {
  return eventually([&] { return kernel::waiter_count(va) == n; });
}

// A KEVENT initialized inline, the way XAPI and D3D do (KeInitializeEvent is
// not imported): Type, Size in dwords, SignalState, empty wait list.
void init_event(uint32_t va, uint8_t type, uint32_t state = 0) {
  M8(va) = type;
  M8(va + 1) = 0;
  M8(va + 2) = 4;
  M8(va + 3) = 0;
  M32(va + 4) = state;
  M32(va + 8) = va + 8;
  M32(va + 12) = va + 8;
}

// LARGE_INTEGER relative timeout in guest memory (100-ns units).
uint32_t timeout_ms(uint32_t at, int64_t ms) {
  M64(at) = uint64_t(-ms * 10000);
  return at;
}

double tsc_ms(uint32_t at0, uint32_t at1) { return double(M64(at1) - M64(at0)) / double(TICKS_PER_MS); }

class Watchdog {
 public:
  Watchdog(int seconds, const char *name)
      : th_([this, seconds, name] {
          for (int i = 0; i < seconds * 100 && !done_.load(); i++) usleep(10000);
          if (!done_.load()) {
            std::fprintf(stderr, "watchdog: %s did not finish within %d s\n", name, seconds);
            _exit(97);
          }
        }) {}
  ~Watchdog() {
    done_.store(true);
    th_.join();
  }

 private:
  std::atomic<bool> done_{false};
  std::thread th_;
};

}  // namespace

// ---- layouts -------------------------------------------------------------------

TEST_CASE("layouts", "[sync]") {
  // The MSVC i386 offsets (nxdk xboxkrnl.h structs, clang -target
  // i686-pc-windows-msvc probe) are also static_asserts in objects.h.
  using namespace kernel;
  STATIC_REQUIRE(disp::SignalState == 4);
  STATIC_REQUIRE(ksem::Limit == 0x10);
  STATIC_REQUIRE(kmutant::OwnerThread == 0x18);
  STATIC_REQUIRE(ktimer::Dpc == 0x20);
  STATIC_REQUIRE(kdpc::DeferredRoutine == 0x0C);
  STATIC_REQUIRE(critsec::OwningThread == 0x18);
}

// ---- events --------------------------------------------------------------------

TEST_CASE("event_auto_reset", "[sync]") {
  Watchdog wd(20, "event_auto_reset");
  reset();
  const uint32_t ev = obj(0), done = slot(0);
  init_event(ev, kernel::EventSynchronizationObject);
  Script s1(script_area(0)), s2(script_area(1));
  s1.k(O_KeWaitForSingleObject, {ev, 0, 0, 0, 0}, slot(1)).inc(done).op(SG_END, 0, {});
  s2.k(O_KeWaitForSingleObject, {ev, 0, 0, 0, 0}, slot(2)).inc(done).op(SG_END, 0, {});
  M32(slot(1)) = M32(slot(2)) = 0xFFFFFFFF;
  Spawned a = spawn(s1), b = spawn(s2);
  REQUIRE(waiters(ev, 2));
  REQUIRE(hk32(O_KeSetEvent, {ev, 0, 0}) == 0);
  REQUIRE(eventually([&] { return M32(done) == 1; }));
  usleep(50000);
  CHECK(M32(done) == 1);  // exactly one of the two woke
  CHECK(kernel::waiter_count(ev) == 1);
  CHECK(M32(ev + 4) == 0);  // the wake consumed the signal
  REQUIRE(hk32(O_KeSetEvent, {ev, 0, 0}) == 0);
  REQUIRE(join(a));
  REQUIRE(join(b));
  CHECK(M32(done) == 2);
  CHECK(M32(slot(1)) == 0);
  CHECK(M32(slot(2)) == 0);
  CHECK(M32(ev + 4) == 0);
}

TEST_CASE("event_manual", "[sync]") {
  Watchdog wd(20, "event_manual");
  reset();
  const uint32_t ev = obj(0), done = slot(0);
  init_event(ev, kernel::EventNotificationObject);
  Script s1(script_area(0)), s2(script_area(1));
  s1.k(O_KeWaitForSingleObject, {ev, 0, 0, 0, 0}, slot(1)).inc(done).op(SG_END, 0, {});
  s2.k(O_KeWaitForSingleObject, {ev, 0, 0, 0, 0}, slot(2)).inc(done).op(SG_END, 0, {});
  Spawned a = spawn(s1), b = spawn(s2);
  REQUIRE(waiters(ev, 2));
  REQUIRE(hk32(O_KeSetEvent, {ev, 0, 0}) == 0);
  REQUIRE(join(a));
  REQUIRE(join(b));
  CHECK(M32(done) == 2);
  CHECK(M32(ev + 4) == 1);  // a notification event stays signalled
  // NtPulseEvent / NtClearEvent through a handle.
  const uint32_t h = slot(10);
  REQUIRE(hk32(O_NtCreateEvent, {h, 0, 0, 1}) == 0);
  REQUIRE(hk32(O_NtClearEvent, {M32(h)}) == 0);
  REQUIRE(hk32(O_NtPulseEvent, {M32(h), slot(11)}) == 0);
  CHECK(M32(slot(11)) == 0);
  REQUIRE(hk32(O_NtClose, {M32(h)}) == 0);
}

// ---- semaphores and mutants ------------------------------------------------------

TEST_CASE("semaphore_count", "[sync]") {
  Watchdog wd(20, "semaphore_count");
  reset();
  const uint32_t h = slot(0), va = slot(1);
  REQUIRE(hk32(O_NtCreateSemaphore, {h, 0, 0, 10}) == 0);
  REQUIRE(hk32(O_ObReferenceObjectByHandle, {M32(h), 0, va}) == 0);
  const uint32_t sem = M32(va);
  CHECK(M8(sem) == kernel::SemaphoreObject);
  Script s1(script_area(0)), s2(script_area(1)), s3(script_area(2));
  s1.k(O_NtWaitForSingleObject, {M32(h), 0, 0}, slot(2)).op(SG_END, 0, {});
  s2.k(O_NtWaitForSingleObject, {M32(h), 0, 0}, slot(3)).op(SG_END, 0, {});
  M32(slot(2)) = M32(slot(3)) = M32(slot(4)) = 0xFFFFFFFF;
  Spawned a = spawn(s1), b = spawn(s2);
  REQUIRE(waiters(sem, 2));
  REQUIRE(hk32(O_NtReleaseSemaphore, {M32(h), 2, slot(5)}) == 0);
  CHECK(M32(slot(5)) == 0);
  REQUIRE(join(a));
  REQUIRE(join(b));
  CHECK(M32(slot(2)) == 0);
  CHECK(M32(slot(3)) == 0);
  CHECK(M32(sem + 4) == 0);
  // The third waiter times out after its 20 ms relative timeout.
  s3.tsc(slot(20))
      .k(O_NtWaitForSingleObject, {M32(h), 0, timeout_ms(slot(30), 20)}, slot(4))
      .tsc(slot(22))
      .op(SG_END, 0, {});
  Spawned c = spawn(s3);
  REQUIRE(join(c));
  CHECK(M32(slot(4)) == STATUS_TIMEOUT);
  const double ms = tsc_ms(slot(20), slot(22));
  CHECK(ms >= 19.9);
  CHECK(ms < 1000);
  // Limit 10.
  CHECK(hk32(O_NtReleaseSemaphore, {M32(h), 11, 0}) == STATUS_SEMAPHORE_LIMIT_EXCEEDED);
  CHECK(M32(sem + 4) == 0);
  REQUIRE(hk32(O_NtClose, {M32(h)}) == 0);
}

TEST_CASE("mutant_recursion_owner", "[sync]") {
  Watchdog wd(20, "mutant_recursion_owner");
  reset();
  const uint32_t h = slot(0), go = slot(1), owns = slot(2);
  Script sa(script_area(0));
  sa.k(O_NtCreateMutant, {h, 0, 0}, slot(3))
      .k(O_NtWaitForSingleObject, {h, 0, 0}, slot(4), 1)
      .k(O_NtWaitForSingleObject, {h, 0, 0}, slot(5), 1)
      .store(owns, 1)
      .waitflag(go)
      .k(O_NtReleaseMutant, {h, slot(6)}, slot(7), 1)
      .k(O_NtReleaseMutant, {h, slot(8)}, slot(9), 1)
      .k(O_NtReleaseMutant, {h, 0}, slot(10), 1)
      .op(SG_END, 0, {});
  Spawned a = spawn(sa);
  REQUIRE(eventually([&] { return M32(owns) == 1; }));
  CHECK(M32(slot(3)) == 0);
  CHECK(M32(slot(4)) == 0);
  CHECK(M32(slot(5)) == 0);
  REQUIRE(hk32(O_ObReferenceObjectByHandle, {M32(h), 0, slot(11)}) == 0);
  const uint32_t m = M32(slot(11));
  CHECK(M8(m) == kernel::MutantObject);
  CHECK(int32_t(M32(m + 4)) == -1);  // owned, recursion 2
  CHECK(M32(m + kernel::kmutant::OwnerThread) == a.t->ethread);
  // Release by a thread that does not own it.
  Script sb(script_area(1));
  sb.k(O_NtReleaseMutant, {M32(h), 0}, slot(12)).op(SG_END, 0, {});
  Spawned b = spawn(sb);
  REQUIRE(join(b));
  CHECK(M32(slot(12)) == STATUS_MUTANT_NOT_OWNED);
  M32(go) = 1;
  REQUIRE(join(a));
  CHECK(M32(slot(7)) == 0);
  CHECK(int32_t(M32(slot(6))) == -1);  // previous counts
  CHECK(M32(slot(9)) == 0);
  CHECK(int32_t(M32(slot(8))) == 0);
  CHECK(M32(slot(10)) == STATUS_MUTANT_NOT_OWNED);
  CHECK(M32(m + 4) == 1);
  CHECK(M32(m + kernel::kmutant::OwnerThread) == 0);
  // A thread that ends owning it abandons it: the next waiter gets STATUS_ABANDONED.
  Script sc(script_area(2)), sd(script_area(3));
  sc.k(O_NtWaitForSingleObject, {M32(h), 0, 0}, slot(13)).op(SG_END, 0, {});
  Spawned c = spawn(sc);
  REQUIRE(join(c));
  CHECK(M32(slot(13)) == 0);
  sd.k(O_NtWaitForSingleObject, {M32(h), 0, 0}, slot(14))
      .k(O_NtReleaseMutant, {M32(h), 0}, slot(15))
      .op(SG_END, 0, {});
  Spawned d = spawn(sd);
  REQUIRE(join(d));
  CHECK(M32(slot(14)) == STATUS_ABANDONED);
  CHECK(M32(slot(15)) == 0);
  CHECK(M8(m + kernel::kmutant::Abandoned) == 0);
  REQUIRE(hk32(O_NtClose, {M32(h)}) == 0);
}

// ---- multiple-object waits ----------------------------------------------------

TEST_CASE("wait_any_index", "[sync]") {
  Watchdog wd(20, "wait_any_index");
  reset();
  const uint32_t arr = slot(40);
  for (uint32_t i = 0; i < 3; i++) {
    init_event(obj(i), kernel::EventNotificationObject);
    M32(arr + 4 * i) = obj(i);
  }
  Script s(script_area(0));
  // KeWaitForMultipleObjects(Count, Object[], WaitAny = 1, WaitReason, WaitMode, Alertable, Timeout, WaitBlockArray)
  s.k(O_KeWaitForMultipleObjects, {3, arr, 1, 0, 0, 0, 0, g_data + 0x3000}, slot(0)).op(SG_END, 0, {});
  M32(slot(0)) = 0xFFFFFFFF;
  Spawned a = spawn(s);
  REQUIRE(waiters(obj(0), 1));
  REQUIRE(hk32(O_KeSetEvent, {obj(2), 0, 0}) == 0);
  REQUIRE(join(a));
  CHECK(M32(slot(0)) == 2);
  CHECK(kernel::waiter_count(obj(0)) == 0);
  CHECK(kernel::waiter_count(obj(1)) == 0);
  // Already signalled: no wait, lowest signalled index.
  Script s2(script_area(1));
  s2.k(O_KeWaitForMultipleObjects, {3, arr, 1, 0, 0, 0, 0, g_data + 0x3000}, slot(1)).op(SG_END, 0, {});
  Spawned b = spawn(s2);
  REQUIRE(join(b));
  CHECK(M32(slot(1)) == 2);
}

TEST_CASE("wait_all", "[sync]") {
  Watchdog wd(20, "wait_all");
  reset();
  const uint32_t arr = slot(40);
  for (uint32_t i = 0; i < 3; i++) {
    init_event(obj(i), kernel::EventSynchronizationObject);
    M32(arr + 4 * i) = obj(i);
  }
  Script s(script_area(0));
  s.k(O_KeWaitForMultipleObjects, {3, arr, 0, 0, 0, 0, 0, g_data + 0x3000}, slot(0))
      .store(slot(1), 1)
      .op(SG_END, 0, {});
  M32(slot(0)) = 0xFFFFFFFF;
  Spawned a = spawn(s);
  REQUIRE(waiters(obj(0), 1));
  REQUIRE(hk32(O_KeSetEvent, {obj(0), 0, 0}) == 0);
  REQUIRE(hk32(O_KeSetEvent, {obj(1), 0, 0}) == 0);
  usleep(30000);
  CHECK(M32(slot(1)) == 0);       // still waiting
  CHECK(M32(obj(0) + 4) == 1);    // not consumed until all are signalled
  CHECK(M32(obj(1) + 4) == 1);
  REQUIRE(hk32(O_KeSetEvent, {obj(2), 0, 0}) == 0);
  REQUIRE(join(a));
  CHECK(M32(slot(0)) == 0);
  CHECK(M32(slot(1)) == 1);
  for (uint32_t i = 0; i < 3; i++) CHECK(M32(obj(i) + 4) == 0);  // all three consumed
  // NtWaitForMultipleObjectsEx through handles, WaitAll with a timeout.
  const uint32_t hs = slot(50);
  REQUIRE(hk32(O_NtCreateEvent, {hs, 0, 0, 1}) == 0);
  REQUIRE(hk32(O_NtCreateEvent, {hs + 4, 0, 0, 0}) == 0);
  Script s2(script_area(1));
  s2.k(O_NtWaitForMultipleObjectsEx, {2, hs, 0, 1, 0, timeout_ms(slot(60), 20)}, slot(2)).op(SG_END, 0, {});
  Spawned b = spawn(s2);
  REQUIRE(join(b));
  CHECK(M32(slot(2)) == STATUS_TIMEOUT);
  REQUIRE(hk32(O_NtClose, {M32(hs)}) == 0);
  REQUIRE(hk32(O_NtClose, {M32(hs + 4)}) == 0);
}

// ---- timers and DPCs ---------------------------------------------------------------

TEST_CASE("timer_dpc", "[sync]") {
  Watchdog wd(20, "timer_dpc");
  reset();
  const uint32_t tm = obj(0), dpc = obj(1), rec = slot(20);
  hk(O_KeInitializeTimerEx, {tm, 0});
  CHECK(M8(tm) == kernel::TimerNotificationObject);
  hk(O_KeInitializeDpc, {dpc, A_SG_DPC, rec});
  const uint64_t t0 = clock::tsc();
  const int64_t due = -100000;  // 10 ms, relative
  CHECK(hk32(O_KeSetTimer, {tm, uint32_t(due), uint32_t(uint64_t(due) >> 32), dpc}) == 0);
  usleep(150000);
  CHECK(M32(rec) == 1);  // ran once
  CHECK(M32(rec + 4) == dpc);
  CHECK(M32(rec + 16) == token::DISPATCH_LEVEL);
  CHECK(M32(rec + 20) == 1);  // KPCR DpcRoutineActive while it runs
  const double ms = double(M64(rec + 24) - t0) / double(TICKS_PER_MS);
  INFO("DPC ran after " << ms << " ms");
  CHECK(ms >= 9.9);
  CHECK(ms <= 50);
  CHECK(M32(tm + 4) == 1);  // the timer is signalled
  CHECK(M8(tm + 3) == 0);   // no longer inserted
  CHECK(hk32(O_KeCancelTimer, {tm}) == 0);
  // A waiter on a timer (no DPC), with KeSetTimerEx.
  Script s(script_area(0));
  s.k(O_KeWaitForSingleObject, {tm, 0, 0, 0, 0}, slot(0)).op(SG_END, 0, {});
  M32(slot(0)) = 0xFFFFFFFF;
  CHECK(hk32(O_KeSetTimerEx, {tm, uint32_t(due), uint32_t(uint64_t(due) >> 32), 0, 0}) == 0);
  CHECK(M32(tm + 4) == 0);
  Spawned a = spawn(s);
  REQUIRE(join(a, 5));
  CHECK(M32(slot(0)) == 0);
  CHECK(M32(rec) == 1);  // no DPC this time
  // Cancelled before it fires: nothing happens.
  hk(O_KeInitializeTimerEx, {tm, 0});
  CHECK(hk32(O_KeSetTimer, {tm, uint32_t(due), uint32_t(uint64_t(due) >> 32), dpc}) == 0);
  CHECK(hk32(O_KeCancelTimer, {tm}) == 1);
  usleep(40000);
  CHECK(M32(rec) == 1);
  CHECK(M32(tm + 4) == 0);
}

TEST_CASE("dpc_queue_remove", "[sync]") {
  Watchdog wd(20, "dpc_queue_remove");
  reset();
  const uint32_t dpc = obj(0), rec = slot(20);
  hk(O_KeInitializeDpc, {dpc, A_SG_DPC, rec});
  CHECK(M16(dpc) == kernel::kdpc::DpcObject);
  CHECK(hk32(O_KeInsertQueueDpc, {dpc, 0x11, 0x22}) == 1);
  REQUIRE(eventually([&] { return M32(rec) == 1; }));
  CHECK(M32(rec + 4) == dpc);
  CHECK(M32(rec + 8) == 0x11);
  CHECK(M32(rec + 12) == 0x22);
  CHECK(M32(rec + 16) == token::DISPATCH_LEVEL);
  CHECK(M8(dpc + kernel::kdpc::Inserted) == 0);
  // Inserted and removed while the test thread holds the token: it never runs.
  token::acquire();
  CHECK(hk32(O_KeInsertQueueDpc, {dpc, 0x33, 0x44}, false) == 1);
  CHECK(hk32(O_KeInsertQueueDpc, {dpc, 0x55, 0x66}, false) == 0);  // already queued
  CHECK(M8(dpc + kernel::kdpc::Inserted) == 1);
  CHECK(hk32(O_KeRemoveQueueDpc, {dpc}, false) == 1);
  token::release();
  usleep(30000);
  CHECK(M32(rec) == 1);
  CHECK(hk32(O_KeRemoveQueueDpc, {dpc}) == 0);  // not queued
}

// ---- guest-visible state and the token ----------------------------------------------

TEST_CASE("guest_visible_state", "[sync]") {
  Watchdog wd(20, "guest_visible_state");
  reset();
  const uint32_t ev = obj(0);
  init_event(ev, kernel::EventNotificationObject);
  REQUIRE(hk32(O_KeSetEvent, {ev, 0, 0}) == 0);
  CHECK(M32(ev + 4) == 1);
  Script s(script_area(0));
  s.copy(ev + 4, slot(0))  // the guest reads SignalState = 1
      .store(ev + 4, 0)    // and clears it directly, with no kernel call
      .tsc(slot(2))
      .k(O_KeWaitForSingleObject, {ev, 0, 0, 0, timeout_ms(slot(10), 20)}, slot(1))
      .tsc(slot(4))
      .op(SG_END, 0, {});
  Spawned a = spawn(s);
  REQUIRE(join(a));
  CHECK(M32(slot(0)) == 1);
  CHECK(M32(slot(1)) == STATUS_TIMEOUT);  // the next wait blocked
  CHECK(tsc_ms(slot(2), slot(4)) >= 19.9);
}

TEST_CASE("blocked_waiter_releases_token", "[sync]") {
  Watchdog wd(20, "blocked_waiter_releases_token");
  reset(1000000);  // no preemption: B runs only because A's wait gave up the token
  const uint32_t ev = obj(0), done = slot(0);
  init_event(ev, kernel::EventSynchronizationObject);
  Script sa(script_area(0)), sb(script_area(1));
  sa.k(O_KeWaitForSingleObject, {ev, 0, 0, 0, 0}, slot(1)).inc(done).op(SG_END, 0, {});
  sb.spin(1000).k(O_KeSetEvent, {ev, 0, 0}).inc(done).op(SG_END, 0, {});
  M32(slot(1)) = 0xFFFFFFFF;
  Spawned a = spawn(sa);
  Spawned b = spawn(sb);
  REQUIRE(join(a, 5));
  REQUIRE(join(b, 5));
  CHECK(M32(done) == 2);
  CHECK(M32(slot(1)) == 0);
  CHECK(M32(sg_scratch) == 1000);
}

TEST_CASE("yield_requires_token", "[sync]") {
  // Task 4 review: NtYieldExecution and KeDelayExecutionThread(0) from a
  // thread that does not hold the token must not hand the token on.
  Watchdog wd(20, "yield_requires_token");
  reset(2000);
  const uint32_t go = slot(0), started = slot(1);
  Script sa(script_area(0)), sb(script_area(1));
  sa.k(O_KeRaiseIrqlToDpcLevel, {}).store(started, 1).waitflag(go).op(SG_KFAST, O_KfLowerIrql, {0, 0}).op(SG_END, 0, {});
  sb.inc(slot(2)).op(SG_END, 0, {});
  Spawned a = spawn(sa);
  REQUIRE(eventually([&] { return M32(started) == 1; }));
  Spawned b = spawn(sb, false);  // A holds the token at DISPATCH_LEVEL
  REQUIRE(eventually([] { return token::waiting() >= 1; }));
  // The test thread holds no token here (plain host_kcall, no acquire).
  GuestContext c;
  std::memset(&c, 0, sizeof c);
  c.r[ESP] = g_scratch + 0x8000;
  c.r[ESP] -= 4;
  M32(c.r[ESP]) = 0x00011FF0u;
  uc2_kernel_call(&c, O_NtYieldExecution);
  CHECK(c.r[EAX] == STATUS_NO_YIELD_PERFORMED);
  M64(slot(10)) = 0;
  c.r[ESP] = g_scratch + 0x8000;
  for (uint32_t v : {slot(10), 0u, 0u}) {
    c.r[ESP] -= 4;
    M32(c.r[ESP]) = v;
  }
  c.r[ESP] -= 4;
  M32(c.r[ESP]) = 0x00011FF0u;
  uc2_kernel_call(&c, O_KeDelayExecutionThread);
  CHECK(c.r[EAX] == 0);
  usleep(20000);
  CHECK(M32(slot(2)) == 0);  // B did not get to run while A holds the token
  M32(go) = 1;
  REQUIRE(join(a, 5));
  REQUIRE(join(b, 5));
  CHECK(M32(slot(2)) == 1);
}

// ---- critical sections -----------------------------------------------------------

TEST_CASE("critsec_recursion", "[sync]") {
  Watchdog wd(20, "critsec_recursion");
  reset();
  const uint32_t cs = obj(0), aown = slot(0), go = slot(1);
  Script sa(script_area(0)), sb(script_area(1));
  sa.k(O_RtlInitializeCriticalSection, {cs})
      .k(O_RtlEnterCriticalSection, {cs})
      .k(O_RtlEnterCriticalSection, {cs})
      .k(O_RtlTryEnterCriticalSection, {cs}, slot(2))
      .store(aown, 1)
      .waitflag(go)
      .copy(cs + kernel::critsec::RecursionCount, slot(3))
      .k(O_RtlLeaveCriticalSection, {cs})
      .k(O_RtlLeaveCriticalSection, {cs})
      .k(O_RtlLeaveCriticalSection, {cs})
      .op(SG_END, 0, {});
  sb.k(O_RtlTryEnterCriticalSection, {cs}, slot(4))
      .k(O_RtlEnterCriticalSection, {cs})
      .copy(cs + kernel::critsec::OwningThread, slot(5))
      .copy(cs + kernel::critsec::RecursionCount, slot(6))
      .k(O_RtlLeaveCriticalSection, {cs})
      .op(SG_END, 0, {});
  Spawned a = spawn(sa);
  REQUIRE(eventually([&] { return M32(aown) == 1; }));
  CHECK(M32(slot(2)) == 1);  // TryEnter by the owner recurses
  CHECK(M8(cs) == kernel::EventSynchronizationObject);
  CHECK(M32(cs + kernel::critsec::RecursionCount) == 3);
  CHECK(int32_t(M32(cs + kernel::critsec::LockCount)) == 2);
  CHECK(M32(cs + kernel::critsec::OwningThread) == a.t->ethread);
  Spawned b = spawn(sb);
  REQUIRE(waiters(cs, 1));  // B blocks on the embedded event
  CHECK(M32(slot(4)) == 0);  // B's TryEnter failed
  CHECK(int32_t(M32(cs + kernel::critsec::LockCount)) == 3);
  M32(go) = 1;
  REQUIRE(join(a));
  REQUIRE(join(b));
  CHECK(M32(slot(3)) == 3);
  CHECK(M32(slot(5)) == b.t->ethread);
  CHECK(M32(slot(6)) == 1);
  CHECK(int32_t(M32(cs + kernel::critsec::LockCount)) == -1);
  CHECK(M32(cs + kernel::critsec::RecursionCount) == 0);
  CHECK(M32(cs + kernel::critsec::OwningThread) == 0);
}

// ---- handles and thread objects -----------------------------------------------------

TEST_CASE("handles", "[sync]") {
  Watchdog wd(20, "handles");
  reset();
  const uint32_t ev_type = kernel::kdata_va(O_ExEventObjectType);
  const uint32_t th_type = kernel::kdata_va(O_PsThreadObjectType);
  REQUIRE(ev_type != 0);
  REQUIRE(th_type != 0);
  const uint32_t h1 = slot(0), h2 = slot(1);
  REQUIRE(hk32(O_NtCreateEvent, {h1, 0, 0, 0}) == 0);
  CHECK(M32(h1) % 4 == 0);
  CHECK(M32(h1) >= 4);
  REQUIRE(hk32(O_NtDuplicateObject, {M32(h1), h2, 0}) == 0);
  CHECK(M32(h2) != M32(h1));
  CHECK(M32(h2) % 4 == 0);
  REQUIRE(hk32(O_ObReferenceObjectByHandle, {M32(h1), ev_type, slot(2)}) == 0);
  REQUIRE(hk32(O_ObReferenceObjectByHandle, {M32(h2), ev_type, slot(3)}) == 0);
  CHECK(M32(slot(2)) == M32(slot(3)));
  CHECK(M8(M32(slot(2))) == kernel::EventNotificationObject);
  CHECK(hk32(O_ObReferenceObjectByHandle, {M32(h1), th_type, slot(4)}) == STATUS_OBJECT_TYPE_MISMATCH);
  REQUIRE(hk32(O_NtSetEvent, {M32(h2), slot(5)}) == 0);
  CHECK(M32(slot(5)) == 0);
  CHECK(M32(M32(slot(2)) + 4) == 1);
  CHECK(hk32(O_NtReleaseSemaphore, {M32(h1), 1, 0}) == STATUS_OBJECT_TYPE_MISMATCH);
  CHECK(hk32(O_NtClose, {M32(h1)}) == 0);
  CHECK(hk32(O_NtClose, {M32(h1)}) == STATUS_INVALID_HANDLE);
  CHECK(hk32(O_NtClose, {0x1234}) == STATUS_INVALID_HANDLE);
  CHECK(hk32(O_NtSetEvent, {M32(h1), 0}) == STATUS_INVALID_HANDLE);
  CHECK(hk32(O_NtClose, {M32(h2)}) == 0);
  // Named objects: a second create opens the first.
  const uint32_t name = g_data + 0x3800, attr = g_data + 0x3820, str = g_data + 0x3840;
  std::memcpy(uc2_mem + name, "UC2Test", 7);
  M16(str) = 7;
  M16(str + 2) = 8;
  M32(str + 4) = name;
  M32(attr) = 0;
  M32(attr + 4) = str;
  M32(attr + 8) = 0x40;  // OBJ_CASE_INSENSITIVE
  REQUIRE(hk32(O_NtCreateEvent, {slot(6), attr, 1, 0}) == 0);
  CHECK(hk32(O_NtCreateEvent, {slot(7), attr, 1, 0}) == STATUS_OBJECT_NAME_EXISTS);
  REQUIRE(hk32(O_ObReferenceObjectByHandle, {M32(slot(6)), 0, slot(8)}) == 0);
  REQUIRE(hk32(O_ObReferenceObjectByHandle, {M32(slot(7)), 0, slot(9)}) == 0);
  CHECK(M32(slot(8)) == M32(slot(9)));
  CHECK(hk32(O_NtClose, {M32(slot(6))}) == 0);
  CHECK(hk32(O_NtClose, {M32(slot(7))}) == 0);
  // NtCurrentThread() (-2) names the calling thread.
  Script s(script_area(0));
  s.k(O_ObReferenceObjectByHandle, {0xFFFFFFFEu, th_type, slot(10)}, slot(11)).op(SG_END, 0, {});
  Spawned a = spawn(s);
  REQUIRE(join(a));
  CHECK(M32(slot(11)) == 0);
  CHECK(M32(slot(10)) == a.t->ethread);
  CHECK(a.handle % 4 == 0);  // thread handles come from the same table
  CHECK(a.handle < 0x10000);
  CHECK(hk32(O_NtClose, {a.handle}) == 0);
}

TEST_CASE("thread_waitable", "[sync]") {
  Watchdog wd(20, "thread_waitable");
  reset();
  const uint32_t go = slot(0);
  Script sw(script_area(0)), sx(script_area(1));
  sw.waitflag(go).op(SG_END, 0, {});
  Spawned w = spawn(sw);
  sx.k(O_NtWaitForSingleObjectEx, {w.handle, 1, 0, 0}, slot(1)).op(SG_END, 0, {});
  M32(slot(1)) = 0xFFFFFFFF;
  Spawned x = spawn(sx);
  REQUIRE(waiters(w.t->ethread, 1));
  CHECK(M32(slot(1)) == 0xFFFFFFFF);
  M32(go) = 1;
  REQUIRE(join(w));
  REQUIRE(join(x));
  CHECK(M32(slot(1)) == 0);
  CHECK(M32(w.t->ethread + 4) == 1);
  CHECK(hk32(O_NtClose, {w.handle}) == 0);
  CHECK(hk32(O_NtClose, {x.handle}) == 0);
}

// ---- alertable waits and user APCs -------------------------------------------------

TEST_CASE("alertable_apc", "[sync]") {
  Watchdog wd(20, "alertable_apc");
  reset();
  const uint32_t ev = obj(0), rec = slot(20);
  init_event(ev, kernel::EventNotificationObject);
  Script s(script_area(0));
  // KeWaitForSingleObject(ev, Executive, UserMode, Alertable = TRUE, forever)
  s.k(O_KeWaitForSingleObject, {ev, 0, 1, 1, 0}, slot(0)).op(SG_END, 0, {});
  M32(slot(0)) = 0xFFFFFFFF;
  Spawned a = spawn(s);
  REQUIRE(waiters(ev, 1));
  token::acquire();
  CHECK(kernel::queue_user_apc(a.t, A_SG_APC, rec, 7, 9));
  token::release();
  REQUIRE(join(a));
  CHECK(M32(slot(0)) == STATUS_USER_APC);
  CHECK(M32(rec) == 1);
  CHECK(M32(rec + 4) == 7);
  CHECK(M32(rec + 8) == 9);
  CHECK(M32(rec + 12) == a.t->ethread);  // ran on the waiting thread
  // An APC queued before an alertable delay ends it at once.
  Script s2(script_area(1));
  s2.waitflag(slot(1)).k(O_KeDelayExecutionThread, {1, 1, timeout_ms(slot(30), 5000)}, slot(2)).op(SG_END, 0, {});
  Spawned b = spawn(s2);
  token::acquire();
  CHECK(kernel::queue_user_apc(b.t, A_SG_APC, rec, 1, 2));
  token::release();
  M32(slot(1)) = 1;
  REQUIRE(join(b, 3));
  CHECK(M32(slot(2)) == STATUS_USER_APC);
  CHECK(M32(rec) == 2);
}

// ---- interrupt objects --------------------------------------------------------------

TEST_CASE("interrupt_objects", "[sync]") {
  Watchdog wd(20, "interrupt_objects");
  reset();
  const uint32_t intr = g_data + 0x3000, rec = slot(20);
  // KeInitializeInterrupt(Interrupt, ServiceRoutine, ServiceContext, Vector, Irql, Mode, ShareVector)
  hk(O_KeInitializeInterrupt, {intr, 0x12340, 0x55, 0x33, 5, 1, 0});
  CHECK(M32(intr + 0x00) == 0x12340u);
  CHECK(M32(intr + 0x04) == 0x55u);
  CHECK(M32(intr + 0x08) == 0x33u - 0x30u);  // BusInterruptLevel
  CHECK(M32(intr + 0x0C) == 5u);
  CHECK(M8(intr + 0x10) == 0);  // not connected
  CHECK(hk32(O_KeConnectInterrupt, {intr}) == 1);
  CHECK(M8(intr + 0x10) == 1);
  CHECK(hk32(O_KeConnectInterrupt, {intr}) == 0);
  CHECK(kernel::interrupt_for_vector(0x33) == intr);
  Script s(script_area(0));
  s.k(O_KeSynchronizeExecution, {intr, A_SG_SYNC, rec}, slot(0)).op(SG_END, 0, {});
  Spawned a = spawn(s);
  REQUIRE(join(a));
  CHECK((M32(slot(0)) & 0xFF) == 1);
  CHECK(M32(rec) == 1);
  CHECK(M32(rec + 4) == 5);  // ran at the interrupt's IRQL
  CHECK(M8(a.t->kpcr + kpcr::Irql) == 0);  // and restored it
  CHECK(hk32(O_KeDisconnectInterrupt, {intr}) == 1);
  CHECK(hk32(O_KeDisconnectInterrupt, {intr}) == 0);
  CHECK(kernel::interrupt_for_vector(0x33) == 0);
}
