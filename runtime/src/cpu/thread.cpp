// Guest threads (see thread.h) and the thread kernel exports.
#include "cpu/thread.h"

#include "cpu/eh.h"

#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>

#include "config.h"
#include "cpu/fpu_guard.h"
#include "cpu/indirect.h"
#include "kernel/dispatch.h"
#include "kernel/objects.h"

namespace uc2rt {
namespace {

constexpr uint32_t STATUS_SUCCESS = 0;
constexpr uint32_t STATUS_INVALID_HANDLE = 0xC0000008u;
constexpr uint32_t STATUS_SUSPEND_COUNT_EXCEEDED = 0xC000004Au;
constexpr uint32_t STATUS_THREAD_IS_TERMINATING = 0xC000004Bu;
constexpr uint32_t STATUS_INSUFFICIENT_RESOURCES = 0xC000009Au;
constexpr uint32_t STATUS_INVALID_PARAMETER = 0xC000000Du;
constexpr uint32_t STATUS_NO_YIELD_PERFORMED = 0x40000024u;

constexpr uint32_t PAGE = mem::PAGE_SIZE;
constexpr uint32_t ALLOC_GRAIN = 64u << 10;  // VirtAlloc reservation alignment
constexpr uint32_t MAX_EXTENSION = 1u << 20;

uint32_t round_up(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }

mem::PhysAlloc *g_phys = nullptr;
mem::VirtAlloc *g_virt = nullptr;

std::mutex g_mu;  // the registry below and the thread ids
// Guest threads (not runtime threads such as the DPC thread) still running:
// the game runs until this reaches 0 (boot waits on it as a futex word).
std::atomic<uint32_t> g_live{0};
std::map<uint32_t, GuestThread *> g_by_kthread;
uint32_t g_next_id = 4;

thread_local GuestThread *tl_thread = nullptr;

long futex(std::atomic<uint32_t> *w, int op, uint32_t v, const timespec *ts = nullptr) {
  return syscall(SYS_futex, reinterpret_cast<uint32_t *>(w), op, v, ts, nullptr, 0);
}

void push(GuestContext &c, uint32_t v) {
  c.r[ESP] -= 4;
  M32(c.r[ESP]) = v;
}

// Host FPU for runtime code: what FpuGuard installs.
void host_fpu_defaults() {
  const uint16_t fcw = FpuGuard::kRuntimeFcw;
  __asm__ volatile("fninit\n\tfldcw %0" : : "m"(fcw) : "memory");
  _mm_setcsr(FpuGuard::kRuntimeMxcsr);
}

// XAPI's TLS layout (XapiThreadStartup, 0x267335) for a thread the runtime
// creates with a template.
void fill_tls(const GuestThread &t, const Uc2XbeTls &tls) {
  const uint32_t raw = tls.raw_end - tls.raw_start;
  M32(t.tls_data) = t.tls_data + 4;
  if (raw) std::memmove(uc2_mem + t.tls_data + 4, uc2_mem + tls.raw_start, raw);
  std::memset(uc2_mem + t.tls_data + 4 + raw, 0, tls.zero_fill);
  if (tls.index_addr) M32(tls.index_addr) = uint32_t(-int32_t(t.tls_size / 4));
}

void finish(GuestThread *t) {
  if (t->params.host_routine) log("runtime thread (host routine) ended, status 0x%08x", uint32_t(t->exit_status));
  token::SchedState &s = t->sched;
  s.in_runtime.store(1, std::memory_order_relaxed);
  s.pending_yield.store(0, std::memory_order_relaxed);
  FpuGuard::reset_thread();
  eh::reset_thread();
  host_fpu_defaults();
  // The thread holds the token here (it ran guest code or a handler).
  M8(t->ethread + kthread::HasTerminated) = 1;
  M32(t->ethread + kthread::SignalState) = 1;
  M32(t->ethread + kthread::ExitStatus) = uint32_t(t->exit_status);
  kernel::thread_terminated(*t);
  g_virt->release(t->stack_region);
  token::release();
  token::bind(nullptr, nullptr);
  tl_thread = nullptr;
  t->terminated.store(1, std::memory_order_seq_cst);
  futex(&t->terminated, FUTEX_WAKE_PRIVATE, INT_MAX);
  if (!t->params.host_routine && g_live.fetch_sub(1, std::memory_order_seq_cst) == 1)
    futex(&g_live, FUTEX_WAKE_PRIVATE, INT_MAX);
}

void run_guest(GuestThread *t) {
  GuestContext &c = t->ctx;
  const ThreadParams &p = t->params;
  push(c, p.start_context);
  if (p.system_routine) push(c, p.start_routine);
  push(c, THREAD_RETURN);
  const uint32_t target = p.system_routine ? p.system_routine : p.start_routine;
  const UC2FuncEntry *e = find_func(target);
  if (!e) indirect_miss(target, nullptr);
  // The host FPU becomes the guest's (guest.h: host FCW/MXCSR = guest).
  __asm__ volatile("fninit" : : : "memory");
  uc2_set_host_fcw(c.fcw);
  uc2_set_host_mxcsr(c.mxcsr);
  {
    GuestScope g;
    e->fn(&c);
  }
  if (c.eip != THREAD_RETURN) {
    char buf[160];
    std::snprintf(buf, sizeof buf,
                  "return-address mismatch: thread start routine 0x%08x returned to 0x%08x, expected 0x%08x",
                  target, c.eip, THREAD_RETURN);
    fatal(78, buf);
  }
}

void *trampoline(void *arg) {
  GuestThread *t = static_cast<GuestThread *>(arg);
  tl_thread = t;
  t->sched.label = t->params.host_routine ? 0xD0C0D0C0u : t->params.start_routine;
  token::bind(&t->sched, &t->ctx);
  token::acquire();
  if (sigsetjmp(t->exit_jmp, 1) == 0) {
    if (t->params.host_routine) t->params.host_routine(*t);
    else run_guest(t);
    t->exit_status = 0;  // the start routine returned: PsTerminateSystemThread(STATUS_SUCCESS)
  }
  finish(t);
  return nullptr;
}

void free_thread_memory(GuestThread *t) {
  if (t->stack_region) g_virt->release(t->stack_region);
  if (t->kblock_pa != mem::UNMAPPED) g_phys->free(t->kblock_pa);
}

// NT's KeSetBasePriorityThread arithmetic (saturation at +-16).
int32_t base_increment(uint32_t kt) {
  const int8_t sat = int8_t(M8(kt + kthread::Saturation));
  if (sat) return 16 * sat;
  return int32_t(int8_t(M8(kt + kthread::BasePriority))) - NORMAL_BASE_PRIORITY;
}

}  // namespace

namespace thread {

void init(mem::PhysAlloc &phys, mem::VirtAlloc &virt) {
  g_phys = &phys;
  g_virt = &virt;
  token::set_quantum_us(config().quantum_us);
  token::install_handler();
}

mem::VirtAlloc *virt_alloc() { return g_virt; }
mem::PhysAlloc *phys_alloc() { return g_phys; }

GuestThread *create(const ThreadParams &p) {
  if (!g_phys || !g_virt) fatal(74, "thread::create before thread::init");
  if (p.extension_size > MAX_EXTENSION) return nullptr;
  uint32_t tls = (p.tls_size + 3u) & ~3u;
  if (p.tls_template) {
    const Uc2XbeTls &x = *p.tls_template;
    if (x.raw_end < x.raw_start) return nullptr;
    tls = ((x.zero_fill + (x.raw_end - x.raw_start) + 15u) & ~15u) + 4u;
  }
  if (tls > (16u << 20) || p.stack_size > (256u << 20)) return nullptr;
  const uint32_t stack = std::max(round_up(p.stack_size, PAGE), MIN_STACK);
  const uint32_t span = round_up(PAGE + stack + tls, ALLOC_GRAIN);

  auto *t = new GuestThread;
  t->params = p;
  t->kblock_pa = mem::UNMAPPED;
  t->stack_region = g_virt->reserve(0, span, ALLOC_GRAIN);
  if (t->stack_region == mem::UNMAPPED) {
    t->stack_region = 0;
    delete t;
    return nullptr;
  }
  const uint32_t kbytes = round_up(kthread::ETHREAD_OFFSET + kthread::ETHREAD_SIZE + p.extension_size, PAGE);
  if (!g_virt->commit(t->stack_region + PAGE, span - PAGE, PROT_READ | PROT_WRITE) ||
      (t->kblock_pa = g_phys->alloc(kbytes, 0, mem::phys_bytes(), PAGE)) == mem::UNMAPPED) {
    free_thread_memory(t);
    delete t;
    return nullptr;
  }
  std::memset(uc2_mem + mem::KERNEL_WINDOW + t->kblock_pa, 0, kbytes);
  t->kpcr = mem::KERNEL_WINDOW + t->kblock_pa;
  t->ethread = t->kpcr + kthread::ETHREAD_OFFSET;
  t->stack_base = t->stack_region + span;
  t->stack_limit = t->stack_region + PAGE;
  t->tls_size = tls;
  t->tls_data = t->stack_base - tls;
  if (p.tls_template) fill_tls(*t, *p.tls_template);
  {
    std::lock_guard<std::mutex> lk(g_mu);
    t->id = g_next_id;
    g_next_id += 4;
  }

  // KPCR.
  const uint32_t k = t->kpcr;
  M32(k + kpcr::ExceptionList) = 0xFFFFFFFFu;
  M32(k + kpcr::StackBase) = t->stack_base;
  M32(k + kpcr::StackLimit) = t->stack_limit;
  M32(k + kpcr::Self) = k;
  M32(k + kpcr::SelfPcr) = k;
  M32(k + kpcr::Prcb) = k + kpcr::PrcbData;
  M8(k + kpcr::Irql) = 0;
  M32(k + kpcr::CurrentThread) = t->ethread;
  M32(k + kpcr::DpcRoutineActive) = 0;
  // KTHREAD / ETHREAD.
  const uint32_t e = t->ethread;
  M8(e + kthread::Type) = kthread::ThreadObject;
  M8(e + kthread::Size) = uint8_t(kthread::KTHREAD_SIZE / 4);
  M32(e + kthread::StackBase) = t->stack_base;
  M32(e + kthread::StackLimit) = t->stack_limit;
  M32(e + kthread::KernelStack) = t->tls_data & ~15u;
  M32(e + kthread::TlsData) = tls ? t->tls_data : 0;
  M8(e + kthread::Priority) = NORMAL_BASE_PRIORITY;
  M8(e + kthread::BasePriority) = NORMAL_BASE_PRIORITY;
  M32(e + kthread::UniqueThread) = t->id;
  M32(e + kthread::StartAddress) = p.start_routine;

  // Guest CPU state: the m1-results obligations (eflags_rest = 0x202) and
  // NT's initial FPU state for a new thread (FCW 0x027F, MXCSR 0x1F80).
  GuestContext &c = t->ctx;
  std::memset(&c, 0, sizeof c);
  c.eflags_rest = 0x202;
  c.r[ESP] = t->tls_data & ~15u;
  c.fs_base = k;
  c.fcw = 0x027F;
  c.mxcsr = 0x1F80;
  t->sched.suspend_count.store(p.suspended ? 1 : 0, std::memory_order_relaxed);

  t->handle = p.host_routine ? 0 : kernel::thread_handle_create(*t);
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_by_kthread[t->ethread] = t;
  }
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, HOST_STACK);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  // The new thread starts with every signal unblocked except what the
  // creator blocks; SIGRTMIN+1 is handled per thread through its own timer.
  if (!p.host_routine) g_live.fetch_add(1, std::memory_order_seq_cst);
  const int rc = pthread_create(&t->host, &attr, trampoline, t);
  pthread_attr_destroy(&attr);
  if (rc != 0) {
    if (!p.host_routine) g_live.fetch_sub(1, std::memory_order_seq_cst);
    log("pthread_create for a guest thread failed: %s", std::strerror(rc));
    {
      std::lock_guard<std::mutex> lk(g_mu);
      g_by_kthread.erase(t->ethread);
    }
    if (t->handle) kernel::ob_close(t->handle);
    free_thread_memory(t);
    delete t;
    return nullptr;
  }
  return t;
}

GuestThread *current() { return tl_thread; }

std::vector<std::pair<GuestThread *, pthread_t>> all_threads() {
  std::lock_guard<std::mutex> lk(g_mu);
  std::vector<std::pair<GuestThread *, pthread_t>> out;
  for (auto &[kt, t] : g_by_kthread)
    if (!t->terminated.load()) out.emplace_back(t, t->host);
  return out;
}

void wait_all_guest_threads() {
  for (uint32_t n; (n = g_live.load(std::memory_order_seq_cst)) != 0;)
    futex(&g_live, FUTEX_WAIT_PRIVATE, n);
}

uint32_t live_guest_threads() { return g_live.load(std::memory_order_seq_cst); }

bool wait_terminated(GuestThread *t, int64_t timeout_ns) {
  timespec deadline{};
  if (timeout_ns >= 0) {
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += timeout_ns / 1000000000;
    deadline.tv_nsec += timeout_ns % 1000000000;
    if (deadline.tv_nsec >= 1000000000) {
      deadline.tv_sec++;
      deadline.tv_nsec -= 1000000000;
    }
  }
  while (!t->terminated.load(std::memory_order_seq_cst)) {
    if (timeout_ns < 0) {
      futex(&t->terminated, FUTEX_WAIT_PRIVATE, 0);
      continue;
    }
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t left = (deadline.tv_sec - now.tv_sec) * 1000000000 + (deadline.tv_nsec - now.tv_nsec);
    if (left <= 0) return false;
    timespec rel{time_t(left / 1000000000), long(left % 1000000000)};
    futex(&t->terminated, FUTEX_WAIT_PRIVATE, 0, &rel);
  }
  return true;
}

uint32_t suspend(GuestThread *t) {
  const uint32_t prev = t->sched.suspend_count.fetch_add(1, std::memory_order_seq_cst);
  if (t == tl_thread && t->sched.holds.load(std::memory_order_relaxed)) {
    // Suspending oneself: stop now; the suspend gate in acquire parks the
    // thread until its count is back to 0.
    token::release();
    token::acquire();
  }
  return prev;
}

uint32_t resume(GuestThread *t) {
  uint32_t c = t->sched.suspend_count.load(std::memory_order_seq_cst);
  while (c > 0 && !t->sched.suspend_count.compare_exchange_weak(c, c - 1, std::memory_order_seq_cst)) {
  }
  if (c == 1) futex(&t->sched.suspend_count, FUTEX_WAKE_PRIVATE, INT_MAX);
  return c;
}

GuestThread *from_handle(uint32_t h) {
  if (h == CURRENT_THREAD_HANDLE) return tl_thread;
  return kernel::thread_from_handle(h);
}

GuestThread *from_kthread(uint32_t kt) {
  std::lock_guard<std::mutex> lk(g_mu);
  auto it = g_by_kthread.find(kt);
  return it == g_by_kthread.end() ? nullptr : it->second;
}

void descriptor_table(int which, uint32_t *base, uint16_t *limit) {
  static std::mutex mu;
  static uint32_t page = 0;
  std::lock_guard<std::mutex> lk(mu);
  if (!page) {
    if (!g_phys) fatal(74, "sgdt/sidt before thread::init");
    const uint32_t pa = g_phys->alloc(PAGE, 0, mem::phys_bytes(), PAGE);
    if (pa == mem::UNMAPPED) fatal(74, "no physical memory for the descriptor tables");
    page = mem::KERNEL_WINDOW + pa;
    std::memset(uc2_mem + page, 0, PAGE);
    // Flat ring-0 code (selector 0x08) and data (0x10), base 0, limit 4 GiB.
    M64(page + 0x08) = 0x00CF9B000000FFFFull;
    M64(page + 0x10) = 0x00CF93000000FFFFull;
  }
  // GDT at +0 (256 descriptors), IDT at +0x800 (256 gates, all not present).
  *base = which ? page + 0x800 : page;
  *limit = 0x7FF;
}

}  // namespace thread

uint32_t call_guest(GuestContext &c, uint32_t fn, std::initializer_list<uint32_t> args, bool either_conv) {
  const uint32_t esp = c.r[ESP];
  const uint32_t cdecl_esp = esp - 4u * uint32_t(args.size());
  for (auto it = std::rbegin(args); it != std::rend(args); ++it) push(c, *it);
  push(c, GUEST_CALL_RETURN);
  const UC2FuncEntry *e = find_func(fn);
  if (!e) indirect_miss(fn, __builtin_return_address(0));
  FpuGuard *g = FpuGuard::current();
  if (g) {
    // Inside a handler: the guest's FP state is the one the guard saved.
    _mm_setcsr(g->saved_mxcsr());
    __asm__ volatile("fnclex\n\tfldenv %0" : : "m"(*reinterpret_cast<uint8_t(*)[28]>(g->x87_env())) : "memory");
  } else {
    __asm__ volatile("fninit" : : : "memory");
    uc2_set_host_fcw(c.fcw);
    uc2_set_host_mxcsr(c.mxcsr);
  }
  {
    GuestScope gs;
    e->fn(&c);
  }
  if (g) {
    // The guest's FP state after the call becomes the guard's saved state
    // (restored when the handler returns); runtime code gets its defaults back.
    __asm__ volatile("fnstenv %0" : "=m"(*reinterpret_cast<uint8_t(*)[28]>(g->x87_env())) : : "memory");
    g->set_saved_mxcsr(_mm_getcsr());
  }
  host_fpu_defaults();
  // either_conv: a callee that leaves its arguments (cdecl) is fine too.
  if (either_conv && c.eip == GUEST_CALL_RETURN && c.r[ESP] == cdecl_esp) c.r[ESP] = esp;
  if (c.eip != GUEST_CALL_RETURN || c.r[ESP] != esp) {
    char buf[200];
    std::snprintf(buf, sizeof buf,
                  "return-address mismatch: runtime call of guest function 0x%08x returned to 0x%08x with ESP "
                  "0x%08x, expected 0x%08x with ESP 0x%08x",
                  fn, c.eip, c.r[ESP], GUEST_CALL_RETURN, esp);
    fatal(78, buf);
  }
  return c.r[EAX];
}

void thread_exit(int32_t status) {
  GuestThread *t = tl_thread;
  if (!t) fatal(77, "PsTerminateSystemThread (thread exit) on a thread that is not a guest thread");
  t->exit_status = status;
  siglongjmp(t->exit_jmp, 1);
}

}  // namespace uc2rt

// ---- Kernel exports ------------------------------------------------------------

using namespace uc2rt;

// PsCreateSystemThreadEx(OUT PHANDLE ThreadHandle, SIZE_T ThreadExtensionSize,
//   SIZE_T KernelStackSize, SIZE_T TlsDataSize, OUT PHANDLE ThreadId OPTIONAL,
//   PKSTART_ROUTINE StartRoutine, PVOID StartContext, BOOLEAN CreateSuspended,
//   BOOLEAN DebuggerThread, PKSYSTEM_ROUTINE SystemRoutine OPTIONAL)
UC2_KERNEL(PsCreateSystemThreadEx) {
  ThreadParams p;
  p.extension_size = a[1];
  p.stack_size = a[2];
  p.tls_size = a[3];
  p.start_routine = a[5];
  p.start_context = a[6];
  p.suspended = (a[7] & 0xFF) != 0;
  p.system_routine = a[9];
  if (!a[0] || p.extension_size > MAX_EXTENSION) return STATUS_INVALID_PARAMETER;
  GuestThread *t = thread::create(p);
  if (!t) {
    log("PsCreateSystemThreadEx: no memory for a thread (stack %u, TLS %u, extension %u)", p.stack_size,
        p.tls_size, p.extension_size);
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  M32(a[0]) = t->handle;
  if (a[4]) M32(a[4]) = t->id;
  return STATUS_SUCCESS;
}

UC2_KERNEL(PsTerminateSystemThread) { thread_exit(int32_t(a[0])); }

UC2_KERNEL(NtYieldExecution) { return token::yield() ? STATUS_SUCCESS : STATUS_NO_YIELD_PERFORMED; }

UC2_KERNEL(KeGetCurrentThread) {
  GuestThread *t = thread::current();
  return t ? t->ethread : 0;
}

// KeSetBasePriorityThread(PKTHREAD Thread, LONG Increment): the previous
// increment. Priorities are recorded in the KTHREAD only: the token is FIFO
// among ready threads and does not schedule by priority.
UC2_KERNEL(KeSetBasePriorityThread) {
  const uint32_t kt = a[0];
  const int32_t inc = int32_t(a[1]);
  const int32_t old = base_increment(kt);
  int8_t sat = 0;
  if (inc >= 16) sat = 1;
  else if (inc <= -16) sat = -1;
  const int32_t base = std::clamp(NORMAL_BASE_PRIORITY + inc, 1, 15);  // a non-realtime process
  M8(kt + kthread::Saturation) = uint8_t(sat);
  M8(kt + kthread::BasePriority) = uint8_t(base);
  M8(kt + kthread::Priority) = uint8_t(sat > 0 ? 15 : sat < 0 ? 1 : base);
  return uint32_t(old);
}

UC2_KERNEL(KeQueryBasePriorityThread) { return uint32_t(base_increment(a[0])); }

// NtSuspendThread / NtResumeThread(HANDLE ThreadHandle, PULONG PreviousSuspendCount OPTIONAL)
UC2_KERNEL(NtSuspendThread) {
  GuestThread *t = thread::from_handle(a[0]);
  if (!t) return STATUS_INVALID_HANDLE;
  if (t->terminated.load()) return STATUS_THREAD_IS_TERMINATING;
  if (t->sched.suspend_count.load() >= thread::MAX_SUSPEND_COUNT) return STATUS_SUSPEND_COUNT_EXCEEDED;
  const uint32_t prev = thread::suspend(t);
  if (a[1]) M32(a[1]) = prev;
  return STATUS_SUCCESS;
}

UC2_KERNEL(NtResumeThread) {
  GuestThread *t = thread::from_handle(a[0]);
  if (!t) return STATUS_INVALID_HANDLE;
  const uint32_t prev = thread::resume(t);
  if (a[1]) M32(a[1]) = prev;
  return STATUS_SUCCESS;
}
