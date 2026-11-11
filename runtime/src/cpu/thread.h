// Guest threads and the execution model.
//
// ---- Execution model (M2 ruling; settles the M1 obligation "memory model first")
//
// Guest threads are host threads, but exactly one of them executes guest code
// at a time: the one holding the CPU token (cpu/token.h). This is the Xbox's
// own model. The Xbox has a single Pentium III core, and the code UC2 runs on
// it (the kernel's callers in XAPI, D3D, DSOUND and the game) uses raising
// IRQL to DISPATCH_LEVEL (KeRaiseIrqlToDpcLevel and KfRaiseIrql: 121 call
// sites, KfLowerIrql: 166) and `cli` as locks, which only exclude other threads on one core.
// So:
// - A timer preempts the token holder every quantum (default 2 ms), as the
//   Xbox clock interrupt does, so a thread spinning on memory with no kernel
//   calls still lets the others run. Preemption is by safepoint (R11b): the
//   timer only sets ctx->preempt, and the poll the lifter emits at every
//   function entry and loop header calls uc2_safepoint, which switches
//   threads. A switch therefore falls between guest instructions, never
//   inside the host code of one: a guest read-modify-write without `lock`
//   (inc [m]) is as atomic against other guest threads as on the P3, where
//   no interrupt can split it. Straight-line code with no call and no loop
//   runs to its end before a switch (bounded by function size).
// - IRQL >= DISPATCH_LEVEL and IF = 0 suppress that preemption, as on the
//   Xbox (the scheduler runs at DISPATCH_LEVEL; cli masks the clock): the
//   safepoint leaves pending_yield, which KfLowerIrql, sti and popfd honour
//   at their hook exits.
// - What is guaranteed for runtime code: no thread ever yields the token
//   while it holds a runtime lock (malloc's, the log's, a registry mutex).
//   The holder of the token runs alone, so a waiter for that lock would
//   never get to run. A tick inside a hook only leaves ctx->preempt set for
//   the next guest safepoint. Runtime code yields only at explicit points
//   that hold no lock: blocking_region, NtYieldExecution, the self-suspend
//   in NtSuspendThread, a hook's exit (pending_yield), and the safepoint in
//   KeStallExecutionProcessor's busy loop. Runtime code that calls back
//   into guest code must hold no lock across the call either, since the
//   guest code has safepoints.
// - Blocking runtime calls (delays, waits, I/O) release the token and take
//   it back afterwards (blocking_region).
// - Memory: passing the token is a full barrier (seq_cst atomics plus a
//   futex syscall on both sides), and guest code only runs while its thread
//   holds the token. Every guest store before a handoff is therefore visible
//   to the next holder, and the threads' guest memory accesses are
//   sequentially consistent: lifted code needs no `volatile` and no atomics
//   beyond the guest's own lock-prefixed instructions. With safepoints this
//   no longer depends on how the compiler treats `may_alias` accesses: a
//   thread switch happens only inside a call to an external function
//   (uc2_safepoint or another hook), before which the compiler must have
//   stored every guest-memory write and after which it must reload guest
//   memory, which is reachable through the global uc2_mem. One exception:
//   KeTickCount is rewritten every 1 ms by a host thread outside the token
//   (cpu/time.cpp), so a guest loop spinning on it with no call in the loop
//   sees the new value only because the poll's volatile read and the
//   may_alias accesses make the compiler reload it each iteration.
//
// ---- Guest thread layout (guest memory)
//
// A kernel-window block (physical RAM) per thread holds the KPCR at +0 and the
// ETHREAD (KTHREAD first) at +0x400, followed by ThreadExtensionSize bytes.
// ctx.fs_base is the KPCR. The guest stack is a VirtAlloc region whose lowest
// page is an uncommitted guard page; the TLS area sits at its top:
//
//   region base       guard page (PROT_NONE)
//   + PAGE            StackLimit (KPCR+0x08, KTHREAD+0x20)
//   ...               stack, growing down from ESP = TlsData & ~15
//   TlsData           KTHREAD+0x28: TlsDataSize bytes
//   StackBase         = region end (KPCR+0x04, KTHREAD+0x1C)
//
// KPCR fields (NT-derived Xbox KPCR: NT_TIB at +0, then SelfPcr, Prcb, Irql
// and the embedded KPRCB at +0x28). The game reads +0x00, +0x04, +0x20,
// +0x24, +0x28 and +0x58 (census of `fs:` operands in a lift of the
// reference disc: 359 accesses to +0, 18 to +0x20, 10 to +0x24, 6 to +0x58,
// 5 to +0x28, 3 to +0x04, nothing else, and no writes except to +0):
//   +0x00 NtTib.ExceptionList = 0xFFFFFFFF (end of the SEH chain)
//   +0x04 NtTib.StackBase, +0x08 NtTib.StackLimit, +0x18 NtTib.Self = KPCR
//   +0x1C SelfPcr = KPCR, +0x20 Prcb = KPCR + 0x28
//   +0x24 Irql (UCHAR; mirrored in the thread's SchedState)
//   +0x28 PrcbData.CurrentThread = this thread's KTHREAD
//   +0x58 PrcbData.DpcRoutineActive (KPRCB+0x30) = 0 outside a DPC. Evidence:
//         all six readers are `mov eax,fs:[58h]; test/cmp eax,0; je` guarding
//         KeSaveFloatingPointState / KeRestoreFloatingPointState: directly
//         at 0x26e071/0x26e214, 0x26f245 and 0x26f604, and through a nesting
//         counter at [312DACh] in the pair 0x2f4d49 (save when the counter
//         was 0, then inc) / 0x2f4d6e (dec, restore when it reaches 0). That
//         is the inline KeIsExecutingDpc() DSOUND uses to save the
//         interrupted thread's FPU state when it runs in a DPC. Task 5's DPC
//         thread sets it to 1 around DPC routines.
//   +0x278 (Prcb+0x250): XAPI reads it (0x265a62, 0x266355, 0x26861b, ...)
//         as a debug-monitor pointer and skips its block when it is 0. The
//         KPCR area is zero-filled, so it stays 0.
// nxdk's xboxkrnl.h has no KPCR definition; the names above follow the NT
// x86 KPCR/KPRCB the Xbox kernel derives from, and the offsets are what the
// game's code dereferences.
//
// KTHREAD/ETHREAD: nxdk xboxkrnl.h definitions (CC0) laid out by the MSVC
// i386 rules the Xbox kernel was built with, where 8-byte members (the
// KTIMER's ULARGE_INTEGER DueTime, ETHREAD's LARGE_INTEGERs) are 8-byte
// aligned. Probe: those structs compiled with `clang -target
// i686-pc-windows-msvc` (offsetof/sizeof); SysV i386 would put Timer at
// 0x84 and give 0x108/0x138, which is wrong for the Xbox.
//   KTHREAD +0x00 Header (Type 6 = ThreadObject, Size in dwords, SignalState
//   at +0x04 becomes 1 on exit), +0x1C StackBase, +0x20 StackLimit,
//   +0x24 KernelStack, +0x28 TlsData, +0x31 Saturation, +0x32 Priority,
//   +0x34 ApcState, +0x70 BasePriority, +0x77 HasTerminated, +0x78 Queue,
//   +0x88 Timer, +0xB0 TimerWaitBlock, +0xC8 SuspendApc,
//   +0xF0 SuspendSemaphore, +0x104 ThreadListEntry; sizeof = 0x110.
//   ETHREAD +0x000 Tcb, +0x110 CreateTime, +0x118 ExitTime, +0x120
//   ExitStatus, +0x124 ReaperListEntry, +0x12C UniqueThread,
//   +0x130 StartAddress, +0x134 IrpList, +0x13C DebugData; sizeof = 0x140.
//   ThreadExtensionSize bytes follow the ETHREAD.
//
// TLS. The KTHREAD TLS pointer is TlsData at +0x28. Evidence from the game:
// - The XBE entry (0x26867f) computes TlsDataSize = ((zero_fill + raw_end -
//   raw_start + 15) & ~15) + 4, stores it for CreateThread and writes
//   *index_addr = -(TlsDataSize / 4).
// - XAPI's CreateThread (0x2673cd) passes that size as PsCreateSystemThreadEx's
//   TlsDataSize, with SystemRoutine = XapiThreadStartup (0x267335).
// - XapiThreadStartup reads fs:[28h] (CurrentThread) and [eax+28h]
//   (TlsData), stores TlsData + 4 at TlsData[0], copies the template to
//   TlsData + 4 and zero-fills zero_fill bytes after it.
// - TLS accesses (0x26366e, 0x263696, 0x268637) are `mov ecx,fs:[4]`
//   (StackBase), `mov eax,[index]`, `mov eax,[ecx+eax*4]`: with the negative
//   index that is [StackBase - TlsDataSize] = TlsData[0], the block pointer.
// So the kernel's part, implemented here, is TlsData = StackBase - TlsDataSize
// (zero-filled) at the top of the stack region. Threads the runtime creates
// with a template (the boot thread, Task 9) get XAPI's layout filled in by the
// runtime: TlsData[0] = TlsData + 4, the template, zero_fill zeros, and
// *index_addr = -(TlsDataSize / 4), the value the entry computes itself.
//
// ---- Thread start and exit
//
// PsCreateSystemThreadEx starts a host pthread running a trampoline that
// binds the thread-locals, creates the preemption timer, takes the token
// (passing the suspend gate for CreateSuspended), sigsetjmps (R9), and calls
// SystemRoutine(StartRoutine, StartContext) when SystemRoutine is non-null,
// else StartRoutine(StartContext), both stdcall, through the function table.
// A return from that routine, or PsTerminateSystemThread, ends the thread:
// thread_exit() siglongjmps back to the trampoline, which resets the runtime
// state of the abandoned frames (in_runtime, FpuGuard, the host FPU), marks
// the thread terminated (KTHREAD/ETHREAD fields; kernel::thread_terminated
// wakes its waiters), frees
// the guest stack, releases the token and returns.
#pragma once
#include <vector>
#include <pthread.h>
#include <setjmp.h>

#include <atomic>
#include <cstdint>
#include <initializer_list>

#include <uc2rt/guest.h>
#include <uc2rt/uc2fs.h>

#include "cpu/token.h"
#include "log.h"
#include "mem/guest_memory.h"

namespace uc2rt {

namespace kpcr {
constexpr uint32_t ExceptionList = 0x00, StackBase = 0x04, StackLimit = 0x08, Self = 0x18,
                   SelfPcr = 0x1C, Prcb = 0x20, Irql = 0x24, PrcbData = 0x28,
                   CurrentThread = 0x28, DpcRoutineActive = 0x58;
constexpr uint32_t SIZE = 0x400;  // zero-filled area reserved for the KPCR
}  // namespace kpcr

namespace kthread {
// MSVC i386 layout of nxdk's structs (see the probe note above).
constexpr uint32_t Type = 0x00, Size = 0x02, SignalState = 0x04, StackBase = 0x1C,
                   StackLimit = 0x20, KernelStack = 0x24, TlsData = 0x28, Saturation = 0x31,
                   Priority = 0x32, ApcState = 0x34, BasePriority = 0x70, HasTerminated = 0x77,
                   Queue = 0x78, Timer = 0x88, TimerWaitBlock = 0xB0, SuspendApc = 0xC8,
                   SuspendSemaphore = 0xF0, ThreadListEntry = 0x104;
// ETHREAD fields (KTHREAD is its first member).
constexpr uint32_t CreateTime = 0x110, ExitTime = 0x118, ExitStatus = 0x120, ReaperListEntry = 0x124,
                   UniqueThread = 0x12C, StartAddress = 0x130, IrpList = 0x134, DebugData = 0x13C;
constexpr uint32_t KTHREAD_SIZE = 0x110, ETHREAD_SIZE = 0x140;
// Pinned to the probe (Task 5 hands ETHREAD pointers to guest code).
static_assert(Timer == 0x88 && KTHREAD_SIZE == 0x110 && Timer + 40 == TimerWaitBlock &&
              ThreadListEntry + 8 + 4 == KTHREAD_SIZE);  // 4 bytes of tail padding (8-aligned)
static_assert(CreateTime == KTHREAD_SIZE && ExitStatus == 0x120 && UniqueThread == 0x12C &&
              StartAddress == 0x130 && DebugData + 4 == ETHREAD_SIZE && ETHREAD_SIZE == 0x140);
constexpr uint8_t ThreadObject = 6;
constexpr uint32_t ETHREAD_OFFSET = kpcr::SIZE;  // inside the per-thread kernel block
}  // namespace kthread

// Return address the trampoline pushes for the start routine: not code, so a
// guest jump to it is an indirect miss.
constexpr uint32_t THREAD_RETURN = 0xFFFDF000u;
constexpr int32_t NORMAL_BASE_PRIORITY = 8;  // the Xbox process base priority

struct ThreadParams {
  uint32_t stack_size = 0;       // KernelStackSize (rounded up to pages, min MIN_STACK)
  uint32_t tls_size = 0;         // TlsDataSize (rounded up to 4), zero-filled
  const Uc2XbeTls *tls_template = nullptr;  // runtime-filled XAPI TLS layout (boot thread)
  uint32_t extension_size = 0;   // ThreadExtensionSize, after the ETHREAD
  uint32_t start_routine = 0;    // guest address
  uint32_t start_context = 0;
  uint32_t system_routine = 0;   // 0: call start_routine(start_context) directly
  bool suspended = false;        // CreateSuspended
  // A runtime thread (the DPC thread): runs this host routine, holding the
  // token, instead of a guest start routine, and gets no handle.
  void (*host_routine)(struct GuestThread &) = nullptr;
};

struct GuestThread {
  token::SchedState sched;
  GuestContext ctx;
  uint32_t kpcr = 0, ethread = 0;      // guest VAs (ethread == the KTHREAD)
  uint32_t kblock_pa = 0;              // physical block holding both
  uint32_t stack_region = 0, stack_base = 0, stack_limit = 0;
  uint32_t tls_data = 0, tls_size = 0;
  uint32_t handle = 0, id = 0;
  ThreadParams params;
  int32_t exit_status = 0;
  std::atomic<uint32_t> terminated{0};  // futex word for host-side waiters
  sigjmp_buf exit_jmp;
  pthread_t host{};
};

namespace thread {

constexpr uint32_t MIN_STACK = 64u << 10;
constexpr uint32_t HOST_STACK = 16u << 20;  // host stack of a guest thread (lifted frames)

// Gives the thread module its allocators (boot, tests). Also sets the
// quantum from config().quantum_us.
UC2RT_API void init(mem::PhysAlloc &phys, mem::VirtAlloc &virt);
// The allocators given to init (nullptr before): the kernel's memory
// manager exports use them too.
mem::VirtAlloc *virt_alloc();
mem::PhysAlloc *phys_alloc();

// Creates and starts a guest thread. Failure to get memory returns nullptr.
UC2RT_API GuestThread *create(const ThreadParams &p);

// The calling guest thread, or nullptr.
UC2RT_API GuestThread *current();

// Blocks until every guest thread (runtime threads excluded) has ended: the
// game is over when its last thread ends.
UC2RT_API void wait_all_guest_threads();
UC2RT_API uint32_t live_guest_threads();

// Host-side wait for a thread to terminate; false on timeout (ns < 0: forever).
UC2RT_API bool wait_terminated(GuestThread *t, int64_t timeout_ns);

// NtSuspendThread / NtResumeThread: previous suspend count. A suspended
// thread stops at its next token acquire (it cannot be running: the caller
// holds the token), or immediately when it suspends itself.
UC2RT_API uint32_t suspend(GuestThread *t);
UC2RT_API uint32_t resume(GuestThread *t);
constexpr uint32_t MAX_SUSPEND_COUNT = 0x7F;

// Thread handles live in the object manager's handle table
// (kernel/handles.cpp); NtCurrentThread() (-2) names the caller.
UC2RT_API GuestThread *from_handle(uint32_t h);
constexpr uint32_t CURRENT_THREAD_HANDLE = 0xFFFFFFFEu;
// The thread whose KTHREAD is at guest address `kthread`, or nullptr.
UC2RT_API GuestThread *from_kthread(uint32_t kthread);

// The host thread ids of every live guest thread, for diagnostics.
UC2RT_API std::vector<std::pair<GuestThread *, pthread_t>> all_threads();

// Guest address of the runtime-owned flat GDT (which = 0) or IDT (which = 1)
// and its limit, for sgdt/sidt.
UC2RT_API void descriptor_table(int which, uint32_t *base, uint16_t *limit);

}  // namespace thread

// Ends the calling guest thread (R9): siglongjmps to its trampoline, which
// marks it terminated with `status` and releases the token. Fatal (exit 77)
// on a thread that is not a guest thread. Handlers calling it must hold no
// lock and no RAII resource beyond FpuGuard/HookScope, whose state the
// trampoline resets.
[[noreturn]] UC2RT_API void thread_exit(int32_t status);

// Calls the guest stdcall function at `fn` with `args` on c's stack, from
// runtime code holding the token and no lock (DPC routines, user APCs,
// KeSynchronizeExecution's routine): pushes the arguments and a return
// marker, runs the function with in_runtime = 0 and the guest FPU state
// (inside a handler: the state FpuGuard saved, written back afterwards; on a
// runtime thread: a fresh one from c.fcw/c.mxcsr), and checks that it
// returned to the marker with the arguments popped (fatal 78 if not).
// Returns EAX. An unknown `fn` is an indirect miss (exit 71).
// either_conv: the callee may be stdcall or cdecl (exception handlers).
UC2RT_API uint32_t call_guest(GuestContext &c, uint32_t fn, std::initializer_list<uint32_t> args,
                              bool either_conv = false);
// Return marker call_guest pushes (not code).
constexpr uint32_t GUEST_CALL_RETURN = 0xFFFDF010u;

// Sets KPCR.Irql of the context's thread (and the scheduler's mirror when it
// is the calling thread's) and returns the old IRQL (cpu/irql.cpp).
UC2RT_API uint8_t set_irql(GuestContext &c, uint8_t irql);

}  // namespace uc2rt
