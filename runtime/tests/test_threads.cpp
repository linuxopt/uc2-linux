// Guest threads, the CPU token, IRQL, cli and time (Task 4). Guest code is the
// hand-written lifted-style C in thread_guest.c.
#include <catch2/catch_test_macros.hpp>

#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "config.h"
#include "cpu/fpu_guard.h"
#include "cpu/indirect.h"
#include "cpu/thread.h"
#include "cpu/time.h"
#include "cpu/token.h"
#include "kernel/dispatch.h"
#include "mem/guest_memory.h"
#include "thread_guest.h"

using namespace uc2rt;
namespace fs = std::filesystem;

// ---- environment -------------------------------------------------------------

namespace {

constexpr uint32_t O_PsCreateSystemThreadEx = 255, O_NtSuspendThread = 231, O_NtResumeThread = 224,
                   O_KeQueryPerformanceCounter = 126, O_KeQueryPerformanceFrequency = 127,
                   O_KeQuerySystemTime = 128, O_NtSetSystemTime = 228, O_KeSaveFloatingPointState = 142,
                   O_KeRestoreFloatingPointState = 139, O_KeSetBasePriorityThread = 143,
                   O_KeQueryBasePriorityThread = 124, O_KeStallExecutionProcessor = 151;

const UC2FuncEntry kTable[] = {
    {A_INC_WORKER, tg_inc_worker},       {A_SPIN_FLAG, tg_spin_flag},
    {A_DELAY_THEN_SET, tg_delay_then_set}, {A_COUNTER_SPIN, tg_counter_spin},
    {A_IRQL_HOLDER, tg_irql_holder},     {A_CLI_HOLDER, tg_cli_holder},
    {A_STRESS_WORKER, tg_stress_worker}, {A_TLS_READER, tg_tls_reader},
    {A_TLS_KERNEL, tg_tls_kernel},       {A_YIELD_COUNTER, tg_yield_counter},
    {A_HOOKS_PENDING, tg_hooks_pending}, {A_NOP, tg_nop},
    {A_TERMINATE_DEEP, tg_terminate_deep}, {A_SET_FLAG, tg_set_flag},
    {A_KPCR_PROBE, tg_kpcr_probe},       {A_SYSTEM_ROUTINE, tg_system_routine},
    {A_DELAY_ARG, tg_delay_arg},         {A_RMW_WORKER, tg_rmw_worker},
};

uint32_t g_scratch = 0;  // 64 KiB of kernel-window scratch: host-call stack, slots, buffers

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
  const uint32_t dpa = phys.alloc(0x4000, 0, mem::phys_bytes(), mem::PAGE_SIZE);
  REQUIRE(dpa != mem::UNMAPPED);
  tg_base = mem::KERNEL_WINDOW + dpa;
  set_func_table(kTable, sizeof kTable / sizeof kTable[0]);
  done = true;
}

// Fresh shared data and the quantum for a test.
void reset(uint32_t quantum_us) {
  env();
  std::memset(uc2_mem + tg_base, 0, 0x4000);
  token::set_quantum_us(quantum_us);
  set_func_table(kTable, sizeof kTable / sizeof kTable[0]);
}

GuestContext scratch_ctx() {
  GuestContext c;
  std::memset(&c, 0, sizeof c);
  c.r[ESP] = g_scratch + 0x8000;
  c.eflags_rest = 0x202;
  c.fcw = 0x037F;
  c.mxcsr = 0x1F80;
  return c;
}

// A kernel call from the test (host) thread, on the scratch stack.
uint64_t host_kcall(uint32_t ord, std::initializer_list<uint32_t> args, uint32_t ecx = 0, uint32_t edx = 0) {
  GuestContext c = scratch_ctx();
  std::vector<uint32_t> v(args);
  for (size_t i = v.size(); i-- > 0;) {
    c.r[ESP] -= 4;
    M32(c.r[ESP]) = v[i];
  }
  c.r[ESP] -= 4;
  M32(c.r[ESP]) = 0x00011FF0u;
  c.r[ECX] = ecx;
  c.r[EDX] = edx;
  uc2_kernel_call(&c, ord);
  return c.r[EAX] | (uint64_t(c.r[EDX]) << 32);
}

struct Spawned {
  GuestThread *t;
  uint32_t handle, id;
};

Spawned spawn(uint32_t start, uint32_t context, uint32_t system_routine = 0, bool suspended = false,
              uint32_t tls = 0) {
  const uint32_t hslot = g_scratch + 0x100, idslot = g_scratch + 0x104;
  M32(hslot) = 0;
  M32(idslot) = 0;
  const uint32_t st = uint32_t(host_kcall(O_PsCreateSystemThreadEx,
                                          {hslot, 0, 0, tls, idslot, start, context, suspended ? 1u : 0u, 0,
                                           system_routine}));
  REQUIRE(st == 0);
  Spawned s{thread::from_handle(M32(hslot)), M32(hslot), M32(idslot)};
  REQUIRE(s.t != nullptr);
  return s;
}

bool join(const Spawned &s, double seconds = 10) {
  return thread::wait_terminated(s.t, int64_t(seconds * 1e9));
}

// Ends the process if a test runs past its deadline (a deadlock must fail,
// not hang the suite).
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

struct Child {
  int status = 0;
  std::string err;
  bool exited_with(int code) const { return WIFEXITED(status) && WEXITSTATUS(status) == code; }
};

template <class F>
Child run_child(F f) {
  env();
  int fds[2];
  REQUIRE(pipe(fds) == 0);
  fflush(nullptr);
  pid_t pid = fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    close(fds[0]);
    dup2(fds[1], 2);
    f();
    _exit(0);
  }
  close(fds[1]);
  Child r;
  char buf[512];
  ssize_t n;
  while ((n = read(fds[0], buf, sizeof buf)) > 0) r.err.append(buf, size_t(n));
  close(fds[0]);
  REQUIRE(waitpid(pid, &r.status, 0) == pid);
  return r;
}

double since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

}  // namespace

extern "C" void tg_set_pending(void) { token::self()->pending_yield.store(1); }

// The stress export: runtime work that takes malloc's and the log's locks.
UC2_KERNEL(FscGetCacheSize) {
  std::string s(48, 'x');
  for (int i = 0; i < 16; i++) s += std::to_string(c.r[ESP] + uint32_t(i));
  std::vector<std::string> v;
  for (int i = 0; i < 16; i++) v.push_back(s.substr(size_t(i)));
  void *p = std::malloc(256 + (s.size() & 63));
  std::memset(p, 0x5A, 256);
  std::free(p);
  log("stress %zu", s.size() + v.size());
  return s.size();
}

// ---- execution model ----------------------------------------------------------

TEST_CASE("create_join", "[threads]") {
  reset(1000000);  // no timer preemption: interleaving only at the explicit yields
  std::vector<Spawned> ts;
  for (int i = 0; i < 4; i++) ts.push_back(spawn(A_INC_WORKER, 0, i & 1 ? A_SYSTEM_ROUTINE : 0));
  for (auto &s : ts) REQUIRE(join(s));
  REQUIRE(M32(tg_base + D_COUNT) == 4000);
  REQUIRE(M32(tg_base + D_VIOL) == 0);
  std::set<uint32_t> handles, ids;
  for (int i = 0; i < 4; i++) {
    const Spawned &s = ts[size_t(i)];
    handles.insert(s.handle);
    ids.insert(s.id);
    // Direct start routine: exit status 0; through the SystemRoutine wrapper:
    // its PsTerminateSystemThread(0x77).
    const int32_t want = i & 1 ? 0x77 : 0;
    REQUIRE(s.t->exit_status == want);
    REQUIRE(M32(s.t->ethread + kthread::ExitStatus) == uint32_t(want));
    REQUIRE(M8(s.t->ethread + kthread::HasTerminated) == 1);
    REQUIRE(M32(s.t->ethread + kthread::SignalState) == 1);
    REQUIRE(M32(s.t->ethread + kthread::UniqueThread) == s.id);
    // The MSVC i386 offsets themselves (nxdk structs, clang
    // -target i686-pc-windows-msvc probe), not just the named constants.
    REQUIRE(M32(s.t->ethread + 0x120) == uint32_t(want));       // ETHREAD.ExitStatus
    REQUIRE(M32(s.t->ethread + 0x12C) == s.id);                 // ETHREAD.UniqueThread
    REQUIRE(M32(s.t->ethread + 0x130) == A_INC_WORKER);         // ETHREAD.StartAddress
    REQUIRE(M8(s.t->ethread + 0x02) == 0x110 / 4);              // Header.Size, in dwords
  }
  REQUIRE(handles.size() == 4);
  REQUIRE(ids.size() == 4);
}

TEST_CASE("spinner_preempted", "[threads]") {
  reset(2000);
  const auto t0 = std::chrono::steady_clock::now();
  Spawned a = spawn(A_SPIN_FLAG, 0);
  Spawned b = spawn(A_DELAY_THEN_SET, 0);
  REQUIRE(join(a, 1.0));
  REQUIRE(join(b, 1.0));
  REQUIRE(since(t0) < 1.0);
  REQUIRE(M32(tg_base + D_ORDER) == 21);  // B set the flag (2), then A saw it (1)
  REQUIRE(M32(tg_base + D_C1) > M32(tg_base + D_C0));  // the delay released the token
}

TEST_CASE("delays_overlap", "[threads]") {
  // Two threads sleeping 100 ms each finish in about 100 ms, not 200: a
  // delay gives up the token.
  reset(2000);
  const auto t0 = std::chrono::steady_clock::now();
  Spawned a = spawn(A_DELAY_ARG, 100);
  Spawned b = spawn(A_DELAY_ARG, 100);
  REQUIRE(join(a));
  REQUIRE(join(b));
  const double dt = since(t0);
  REQUIRE(dt >= 0.1);
  REQUIRE(dt < 0.19);
}

TEST_CASE("irql_blocks_preemption", "[threads]") {
  reset(2000);
  tg_spin_ticks = uint32_t(clock::TSC_HZ / 20);  // 50 ms
  const uint64_t deferred0 = token::stats().deferred.load(),
                 deferred_yields0 = token::stats().deferred_yields.load();
  Spawned b = spawn(A_COUNTER_SPIN, 0);
  Spawned a = spawn(A_IRQL_HOLDER, 0);
  REQUIRE(join(a));
  REQUIRE(join(b));
  REQUIRE(M32(tg_base + D_OLDIRQL) == 0);
  REQUIRE(M32(tg_base + D_IRQL_SEEN) == 2);  // KPCR.Irql as guest code reads it
  REQUIRE(M32(tg_base + D_C0) > 0);
  REQUIRE(M32(tg_base + D_C0) == M32(tg_base + D_C1));  // B made no progress at DISPATCH_LEVEL
  REQUIRE(M32(tg_base + D_IRQL_AFTER) == 0);
  REQUIRE(M32(tg_base + D_B_AFTER) == 1);  // and ran after KfLowerIrql
  REQUIRE(token::stats().deferred.load() > deferred0);  // safepoints at DISPATCH_LEVEL left it pending
  REQUIRE(token::stats().deferred_yields.load() > deferred_yields0);  // and KfLowerIrql's exit took it
}

TEST_CASE("cli_blocks_preemption", "[threads]") {
  reset(2000);
  tg_spin_ticks = uint32_t(clock::TSC_HZ / 20);
  Spawned b = spawn(A_COUNTER_SPIN, 0);
  Spawned a = spawn(A_CLI_HOLDER, 0);
  REQUIRE(join(a));
  REQUIRE(join(b));
  REQUIRE(M32(tg_base + D_IF_SEEN) == 0);  // pushfd sees IF = 0 after cli
  REQUIRE(M32(tg_base + D_C0) > 0);
  REQUIRE(M32(tg_base + D_C0) == M32(tg_base + D_C1));
  REQUIRE(M32(tg_base + D_IF_AFTER) == 0x200);
  REQUIRE(M32(tg_base + D_B_AFTER) == 1);
}

TEST_CASE("runtime_preemption_stress", "[threads]") {
  Watchdog wd(20, "runtime_preemption_stress");
  reset(50);
  const uint64_t sy0 = token::stats().safepoint_yields.load();
  const auto t0 = std::chrono::steady_clock::now();
  std::vector<Spawned> ts;
  for (int i = 0; i < 8; i++) ts.push_back(spawn(A_STRESS_WORKER, 0));
  for (auto &s : ts) REQUIRE(join(s, 20));
  REQUIRE(M32(tg_base + D_DONE) == 8);
  const uint64_t sy = token::stats().safepoint_yields.load() - sy0;
  std::printf("runtime_preemption_stress: %.3f s, %llu safepoint yields\n", since(t0), (unsigned long long)sy);
  // Ticks landed in guest code and in the handler's malloc/log work alike;
  // either way the switch happened at a guest safepoint.
  REQUIRE(sy > 0);
}

TEST_CASE("rmw_not_split", "[threads]") {
  // Four threads, 100000 non-atomic increments each (one guest instruction
  // apiece), 50 us quantum: preemption only at safepoints never splits one.
  Watchdog wd(20, "rmw_not_split");
  reset(50);
  const uint64_t sy0 = token::stats().safepoint_yields.load();
  std::vector<Spawned> ts;
  for (int i = 0; i < 4; i++) ts.push_back(spawn(A_RMW_WORKER, 0));
  for (auto &s : ts) REQUIRE(join(s, 20));
  REQUIRE(M32(tg_base + D_DONE) == 4);
  const uint64_t sy = token::stats().safepoint_yields.load() - sy0;
  std::printf("rmw_not_split: count %u, %llu safepoint yields\n", M32(tg_base + D_COUNT), (unsigned long long)sy);
  REQUIRE(sy > 10);  // the threads really were interleaved
  REQUIRE(M32(tg_base + D_COUNT) == 400000);
}

TEST_CASE("hooks_honour_pending_yield", "[threads]") {
  reset(1000000);
  Spawned b = spawn(A_YIELD_COUNTER, 0);
  Spawned a = spawn(A_HOOKS_PENDING, 0);
  REQUIRE(join(a));
  REQUIRE(join(b));
  REQUIRE(M32(tg_base + D_HOOKMASK) == uint32_t(H_ALL));
}

TEST_CASE("terminate_mid_stack", "[threads]") {
  reset(2000);
  Spawned s = spawn(A_TERMINATE_DEEP, 0);
  REQUIRE(join(s));
  REQUIRE(s.t->exit_status == 0x1234);
  REQUIRE(M32(s.t->ethread + kthread::ExitStatus) == 0x1234);
  REQUIRE(M32(tg_base + D_AFTER_TERM) == 0);
  // The token was released: another thread runs.
  Spawned f = spawn(A_SET_FLAG, 9);
  REQUIRE(join(f));
  REQUIRE(M32(tg_base + D_FLAG) == 9);
}

TEST_CASE("create_suspended_resume", "[threads]") {
  reset(2000);
  Spawned s = spawn(A_SET_FLAG, 5, 0, true);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  REQUIRE(M32(tg_base + D_FLAG) == 0);
  REQUIRE_FALSE(s.t->terminated.load());
  const uint32_t slot = g_scratch + 0x110;
  // Suspend once more (count 2), then resume twice.
  REQUIRE(host_kcall(O_NtSuspendThread, {s.handle, slot}) == 0);
  REQUIRE(M32(slot) == 1);
  REQUIRE(host_kcall(O_NtResumeThread, {s.handle, slot}) == 0);
  REQUIRE(M32(slot) == 2);
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  REQUIRE(M32(tg_base + D_FLAG) == 0);
  REQUIRE(host_kcall(O_NtResumeThread, {s.handle, slot}) == 0);
  REQUIRE(M32(slot) == 1);
  REQUIRE(join(s));
  REQUIRE(M32(tg_base + D_FLAG) == 5);
  REQUIRE(host_kcall(O_NtResumeThread, {0x1234, 0}) == 0xC0000008u);  // STATUS_INVALID_HANDLE
}

TEST_CASE("kpcr_layout", "[threads]") {
  reset(2000);
  const uint32_t r = tg_base + D_RESULTS;
  Spawned s = spawn(A_KPCR_PROBE, r);
  REQUIRE(join(s));
  const GuestThread &t = *s.t;
  REQUIRE(M32(r + 0x00) == 0xFFFFFFFFu);  // ExceptionList
  REQUIRE(M32(r + 0x04) == t.stack_base);
  REQUIRE(M32(r + 0x08) == t.stack_limit);
  REQUIRE(M32(r + 0x0C) == t.kpcr);  // NtTib.Self
  REQUIRE(M32(r + 0x10) == t.kpcr);  // SelfPcr
  REQUIRE(M32(r + 0x14) == t.kpcr + 0x28);  // Prcb
  REQUIRE(M32(r + 0x18) == 0);  // Irql
  REQUIRE(M32(r + 0x1C) == t.ethread);  // PrcbData.CurrentThread
  REQUIRE(M32(r + 0x20) == 0);  // DpcRoutineActive
  REQUIRE(M32(r + 0x24) == (t.tls_data & ~15u) - 8);  // ESP: StartContext and the return address pushed
  REQUIRE(M32(r + 0x28) == 0x202);  // eflags_rest = 0x202, no status flags
  REQUIRE(M32(r + 0x2C) == 0x027F);
  REQUIRE(M32(r + 0x30) == 0x027F);  // host FCW is the guest's
  REQUIRE((M32(r + 0x34) & 0xFFC0) == 0x1F80);
  REQUIRE(M32(r + 0x38) == 0);
  REQUIRE(M32(r + 0x3C) == t.kpcr);
  REQUIRE(t.stack_limit - t.stack_region == mem::PAGE_SIZE);  // guard page below the stack
  REQUIRE(mem::va_to_pa(t.kpcr) != mem::UNMAPPED);
  REQUIRE(t.kpcr >= mem::KERNEL_WINDOW);
  REQUIRE(M8(t.ethread + kthread::Type) == kthread::ThreadObject);
  REQUIRE(M32(t.ethread + kthread::StackBase) == t.stack_base);
  REQUIRE(M32(t.ethread + kthread::TlsData) == 0);  // TlsDataSize 0
  REQUIRE(M32(t.ethread + kthread::StartAddress) == A_KPCR_PROBE);
}

TEST_CASE("tls_copy", "[threads]") {
  reset(2000);
  // An XBE TLS directory: 20 template bytes, 20 zero-fill bytes.
  const uint32_t raw = g_scratch + 0x2000, index_addr = g_scratch + 0x2100;
  const char tmpl[] = "TLS template 0123456";  // 20 bytes + NUL
  std::memcpy(uc2_mem + raw, tmpl, 20);
  M32(index_addr) = 0x5555;
  const Uc2XbeTls tls{raw, raw + 20, index_addr, 0, 20};
  tg_tls_index_addr = index_addr;
  tg_tls_bytes = 40;
  tg_nthreads = 3;
  std::vector<GuestThread *> ts;
  for (int i = 0; i < 3; i++) {
    ThreadParams p;
    p.tls_template = &tls;
    p.start_routine = A_TLS_READER;
    p.start_context = tg_base + D_RESULTS + RESULT_STRIDE * uint32_t(i);
    GuestThread *t = thread::create(p);
    REQUIRE(t);
    ts.push_back(t);
  }
  for (GuestThread *t : ts) REQUIRE(thread::wait_terminated(t, int64_t(10e9)));
  // XAPI's sizes: ((20 + 20 + 15) & ~15) + 4 = 52 bytes, index -13.
  REQUIRE(M32(index_addr) == uint32_t(-13));
  std::set<uint32_t> blocks;
  for (int i = 0; i < 3; i++) {
    const uint32_t r = tg_base + D_RESULTS + RESULT_STRIDE * uint32_t(i);
    const GuestThread &t = *ts[size_t(i)];
    REQUIRE(t.tls_size == 52);
    REQUIRE(t.tls_data == t.stack_base - 52);
    REQUIRE(M32(r + 0) == t.tls_data + 4);  // [StackBase + index * 4] = TlsData[0] = the block
    REQUIRE(M32(r + 4) == t.tls_data);      // KTHREAD.TlsData
    REQUIRE(M32(r + 8) == t.stack_base);    // fs:[4]
    REQUIRE(std::memcmp(uc2_mem + r + 16, tmpl, 20) == 0);
    for (int k = 20; k < 40; k++) REQUIRE(uc2_mem[r + 16 + uint32_t(k)] == 0);
    REQUIRE(M32(r + 12) == r);  // its own scribble survived the others'
    blocks.insert(M32(r));
  }
  REQUIRE(blocks.size() == 3);

  // PsCreateSystemThreadEx(TlsDataSize): the kernel only reserves the area.
  reset(2000);
  tg_tls_bytes = 0x34;
  tg_nthreads = 2;
  Spawned a = spawn(A_TLS_KERNEL, tg_base + D_RESULTS, 0, false, 0x34);
  Spawned b = spawn(A_TLS_KERNEL, tg_base + D_RESULTS + RESULT_STRIDE, 0, false, 0x34);
  REQUIRE(join(a));
  REQUIRE(join(b));
  for (uint32_t r : {tg_base + D_RESULTS, tg_base + D_RESULTS + RESULT_STRIDE}) {
    REQUIRE(M32(r + 0) == M32(r + 4) - 0x34);  // TlsData = StackBase - TlsDataSize
    REQUIRE(M32(r + 8) == 0);                  // zero-filled
  }
  REQUIRE(M32(tg_base + D_RESULTS) != M32(tg_base + D_RESULTS + RESULT_STRIDE));
}

// ---- time ------------------------------------------------------------------------

TEST_CASE("qpc_rate", "[time]") {
  env();
  REQUIRE(host_kcall(O_KeQueryPerformanceFrequency, {}) == 733333333u);
  GuestContext c = scratch_ctx();
  const auto t0 = std::chrono::steady_clock::now();
  const uint64_t q0 = host_kcall(O_KeQueryPerformanceCounter, {});
  const uint64_t r0 = uc2_rdtsc(&c);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const uint64_t q1 = host_kcall(O_KeQueryPerformanceCounter, {});
  const uint64_t r1 = uc2_rdtsc(&c);
  const double dt = since(t0);
  REQUIRE(dt >= 0.1);
  const double rate = double(q1 - q0) / dt, trate = double(r1 - r0) / dt;
  REQUIRE(rate > 733333333.0 * 0.95);
  REQUIRE(rate < 733333333.0 * 1.05);
  REQUIRE(trate > 733333333.0 * 0.95);
  REQUIRE(trate < 733333333.0 * 1.05);
  REQUIRE(q1 - q0 >= uint64_t(733333333.0 * 0.1 * 0.95));
}

TEST_CASE("system_time", "[time]") {
  env();
  const uint32_t buf = g_scratch + 0x300, prev = g_scratch + 0x308;
  auto host_now = [] {
    const auto d = std::chrono::system_clock::now().time_since_epoch();
    return clock::EPOCH_1601_TO_1970 + std::chrono::duration_cast<std::chrono::nanoseconds>(d).count() / 100;
  };
  host_kcall(O_KeQuerySystemTime, {buf});
  REQUIRE(std::llabs(int64_t(M64(buf)) - host_now()) < 10000000);  // within 1 s
  // NtSetSystemTime moves the guest clock by an hour; the host's is untouched.
  const int64_t hour = 36000000000;
  M64(buf) = uint64_t(host_now() + hour);
  REQUIRE(host_kcall(O_NtSetSystemTime, {buf, prev}) == 0);
  REQUIRE(std::llabs(int64_t(M64(prev)) - host_now()) < 10000000);
  host_kcall(O_KeQuerySystemTime, {buf});
  REQUIRE(std::llabs(int64_t(M64(buf)) - (host_now() + hour)) < 10000000);
  M64(buf) = uint64_t(host_now());
  REQUIRE(host_kcall(O_NtSetSystemTime, {buf, 0}) == 0);
  REQUIRE(std::llabs(clock::system_time_offset()) < 10000000);
}

TEST_CASE("tick_count", "[time]") {
  env();
  const uint32_t thunk = g_scratch + 0x3000;
  const uint32_t ords[] = {156, 157};  // KeTickCount, KeTimeIncrement
  kernel::init_thunks(thunk, ords, 2);
  const uint32_t tick = M32(thunk), inc = M32(thunk + 4);
  REQUIRE(tick >= mem::KERNEL_WINDOW);
  REQUIRE(M32(inc) == 10000);  // 1 ms in 100-ns units
  const uint32_t v0 = M32(tick);
  const auto t0 = std::chrono::steady_clock::now();
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const uint32_t v1 = M32(tick);
  const double ms = since(t0) * 1000;
  REQUIRE(double(v1 - v0) >= ms - 20);
  REQUIRE(double(v1 - v0) <= ms + 20);
}

TEST_CASE("stall", "[time]") {
  env();
  const auto t0 = std::chrono::steady_clock::now();
  host_kcall(O_KeStallExecutionProcessor, {20000});  // 20 ms
  REQUIRE(since(t0) >= 0.02);
}

// ---- CPU hooks -------------------------------------------------------------------

TEST_CASE("cpuid_p3", "[cpu]") {
  env();
  GuestContext c = scratch_ctx();
  c.r[EAX] = 0;
  uc2_cpuid(&c);
  char vendor[13] = {};
  std::memcpy(vendor, &c.r[EBX], 4);
  std::memcpy(vendor + 4, &c.r[EDX], 4);
  std::memcpy(vendor + 8, &c.r[ECX], 4);
  REQUIRE(std::string(vendor) == "GenuineIntel");
  REQUIRE(c.r[EAX] == 2);
  c.r[EAX] = 1;
  uc2_cpuid(&c);
  REQUIRE(c.r[EAX] == 0x0000068A);
  REQUIRE((c.r[EDX] & (1u << 23)) != 0);  // MMX
  REQUIRE((c.r[EDX] & (1u << 25)) != 0);  // SSE
  REQUIRE((c.r[EDX] & (1u << 26)) == 0);  // no SSE2
  for (uint32_t leaf : {2u, 3u, 0x80000000u}) {
    c.r[EAX] = leaf;
    c.r[EBX] = c.r[ECX] = c.r[EDX] = 0xFFFFFFFF;
    uc2_cpuid(&c);
    REQUIRE((c.r[EAX] | c.r[EBX] | c.r[ECX] | c.r[EDX]) == 0);
  }
}

TEST_CASE("sgdt_writable", "[cpu]") {
  env();
  GuestContext c = scratch_ctx();
  const uint32_t ea = g_scratch + 0x200;
  uint32_t bases[2];
  for (int which = 0; which < 2; which++) {
    uc2_store_table(&c, 0x00011234u, ea, which);
    REQUIRE(M16(ea) == 0x7FF);
    const uint32_t base = M32(ea + 2);
    bases[which] = base;
    REQUIRE(base >= mem::KERNEL_WINDOW);
    REQUIRE(base + 0x800 <= mem::KERNEL_WINDOW + mem::phys_bytes());
    REQUIRE(mem::va_to_pa(base) != mem::UNMAPPED);
    M64(base + 0x18) = 0x00CF93000000FFFFull;  // writing a descriptor does not fault
    REQUIRE(M64(base + 0x18) == 0x00CF93000000FFFFull);
  }
  REQUIRE(M64(bases[0] + 0x08) == 0x00CF9B000000FFFFull);  // flat ring-0 code
  REQUIRE(bases[1] == bases[0] + 0x800);
}

TEST_CASE("unknown_port", "[cpu]") {
  GuestContext c = scratch_ctx();
  Child r = run_child([&] { uc2_port_in(&c, 0x00011234u, 0x1234, 4); });
  REQUIRE(r.exited_with(77));
  REQUIRE(r.err.find("port 0x1234") != std::string::npos);
  REQUIRE(r.err.find("size 4") != std::string::npos);
  REQUIRE(r.err.find("in f_00011110") != std::string::npos);  // the function containing 0x11234
  Child o = run_child([&] { uc2_port_out(&c, 0x00011234u, 0x80C4, 1); });
  REQUIRE(o.exited_with(77));
  REQUIRE(o.err.find("port 0x80c4") != std::string::npos);
}

TEST_CASE("pm_port_latch", "[cpu]") {  // MCPX PM 0x80C0: D3D writes it and reads it back
  GuestContext c = scratch_ctx();
  c.r[EAX] = 0x5A;
  uc2_port_out(&c, 0x00011234u, 0x80C0, 1);
  c.r[EAX] = 0xFFFFFF00u;
  uc2_port_in(&c, 0x00011234u, 0x80C0, 1);
  REQUIRE(c.r[EAX] == 0xFFFFFF5Au);
}

TEST_CASE("cpu_traps_fatal", "[cpu]") {
  GuestContext c = scratch_ctx();
  Child i3 = run_child([&] { uc2_interrupt(&c, 0x00011004u, 3); });
  REQUIRE(i3.exited_with(77));
  REQUIRE(i3.err.find("int3 at 0x00011004 in f_00011000") != std::string::npos);
  Child iv = run_child([&] { uc2_interrupt(&c, 0x00011004u, 0x80); });
  REQUIRE(iv.exited_with(77));
  REQUIRE(iv.err.find("int 0x80") != std::string::npos);
  Child pv = run_child([&] { uc2_privileged(&c, 0x00011004u, "Mov_cr_r32"); });
  REQUIRE(pv.exited_with(77));
  REQUIRE(pv.err.find("privileged instruction Mov_cr_r32") != std::string::npos);
  Child un = run_child([&] { uc2_unimpl(&c, 0x00011004u, "divide error"); });
  REQUIRE(un.exited_with(77));
  REQUIRE(un.err.find("divide error") != std::string::npos);
  Child rm = run_child([&] { uc2_ret_mismatch(&c, 0x00011008u, 0x12345678u); });
  REQUIRE(rm.exited_with(78));
  REQUIRE(rm.err.find("0x12345678") != std::string::npos);
  // The handled privileged instructions return.
  uc2_privileged(&c, 0x00011004u, "Wbinvd");
  uc2_privileged(&c, 0x00011004u, "Jmp_ptr1632");
  uc2_privileged(&c, 0x00011004u, "Cli");
  REQUIRE((uc2_eflags_get(&c) & 0x200) == 0);
  uc2_set_if(&c, 0x00011004u, 1);  // popfd with IF = 1
  REQUIRE((uc2_eflags_get(&c) & 0x200) == 0x200);
  uc2_set_if(&c, 0x00011004u, 0);
  REQUIRE((c.eflags_rest & 0x200) == 0);
  uc2_privileged(&c, 0x00011004u, "Sti");
  REQUIRE((c.eflags_rest & 0x200) == 0x200);
}

TEST_CASE("int2d_print", "[cpu]") {
  env();
  const fs::path logf = fs::temp_directory_path() / ("uc2rt-int2d-" + std::to_string(getpid()) + ".log");
  std::string err;
  REQUIRE(log_open(logf.string(), err));
  const uint32_t s = g_scratch + 0x400, text = g_scratch + 0x420;
  const char msg[] = "hello from int 2Dh\n";
  std::memcpy(uc2_mem + text, msg, sizeof msg);
  M16(s) = uint16_t(sizeof msg - 1);
  M16(s + 2) = uint16_t(sizeof msg);
  M32(s + 4) = text;
  GuestContext c = scratch_ctx();
  c.r[EAX] = 1;
  c.r[ECX] = s;
  uc2_interrupt(&c, 0x00011004u, 0x2D);
  c.r[EAX] = 1;
  c.r[ECX] = 0x00001000;  // unmapped ANSI_STRING: logged, not a crash
  uc2_interrupt(&c, 0x00011004u, 0x2D);
  log_close();
  std::ifstream in(logf);
  std::stringstream ss;
  ss << in.rdbuf();
  fs::remove(logf);
  REQUIRE(ss.str().find("DbgPrint: hello from int 2Dh\n") != std::string::npos);
  REQUIRE(ss.str().find("is not mapped") != std::string::npos);
}

TEST_CASE("fp_save_restore", "[cpu]") {
  env();
  const uint32_t buf = g_scratch + 0x500;
  GuestContext c = scratch_ctx();
  c.fcw = 0x027F;
  c.fsw = 0x4100;  // C3, C0
  c.ftop = 5;
  c.ftw = 0xE0;
  auto call = [&](uint32_t ord) {
    c.r[ESP] = g_scratch + 0x8000;
    c.r[ESP] -= 4;
    M32(c.r[ESP]) = buf;
    c.r[ESP] -= 4;
    M32(c.r[ESP]) = 0x00011FF0u;
    uc2_kernel_call(&c, ord);
  };
  // Guest state: FCW 0x027F, PE pending in the host x87 and in MXCSR.
  uc2_set_host_fcw(0x027F);
  uc2_set_host_mxcsr(0x1F80);
  volatile long double x = 1.0L, y = 3.0L;
  volatile long double q = x / y;
  volatile float f = 1.0f, g = 3.0f;
  volatile float fq = f / g;
  (void)q;
  (void)fq;
  call(O_KeSaveFloatingPointState);
  // The guest changes its FP state...
  c.fcw = 0x037F;
  c.fsw = 0;
  c.ftop = 0;
  c.ftw = 0;
  uc2_set_host_fcw(0x037F);
  uc2_set_host_mxcsr(0x1F80);
  uc2_fpu_fnclex();
  // ...and restores it.
  call(O_KeRestoreFloatingPointState);
  uint16_t fcw;
  __asm__ volatile("fnstcw %0" : "=m"(fcw));
  const uint32_t mxcsr = _mm_getcsr();
  const uint16_t host_flags = uc2_fpu_fnstsw() & 0x3F;
  uc2_fpu_fnclex();
  uc2_set_host_fcw(0x037F);
  uc2_set_host_mxcsr(0x1F80);
  REQUIRE(M32(buf + 0) == 0x027F);
  REQUIRE(M32(buf + 4) == (0x4100u | (5u << 11) | 0x20u));  // C3 C0, TOP 5, PE
  REQUIRE(M32(buf + 24) == 0xE0);
  REQUIRE(M32(buf + 28) == (0x1F80u | 0x20u));
  REQUIRE(fcw == 0x027F);
  REQUIRE(c.fcw == 0x027F);
  REQUIRE(c.ftop == 5);
  REQUIRE(c.ftw == 0xE0);
  REQUIRE(c.fsw == (0x4100u | (5u << 11) | 0x20u));  // the flags now live in ctx.fsw
  REQUIRE(host_flags == 0);
  REQUIRE(mxcsr == (0x1F80u | 0x20u));
}

TEST_CASE("base_priority", "[threads]") {
  env();
  const uint32_t kt = g_scratch + 0x600;
  std::memset(uc2_mem + kt, 0, kthread::KTHREAD_SIZE);
  M8(kt + kthread::BasePriority) = 8;
  REQUIRE(host_kcall(O_KeSetBasePriorityThread, {kt, 2}) == 0);
  REQUIRE(M8(kt + kthread::BasePriority) == 10);
  REQUIRE(host_kcall(O_KeSetBasePriorityThread, {kt, 16}) == 2);  // THREAD_PRIORITY_TIME_CRITICAL
  REQUIRE(host_kcall(O_KeQueryBasePriorityThread, {kt}) == 16);
  REQUIRE(uint32_t(host_kcall(O_KeSetBasePriorityThread, {kt, uint32_t(-2)})) == 16);
  REQUIRE(int32_t(host_kcall(O_KeQueryBasePriorityThread, {kt})) == -2);
}
