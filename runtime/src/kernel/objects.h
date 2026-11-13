// Dispatcher objects, waits, DPCs, timers, handles and critical sections
// (Task 5).
//
// ---- Objects live in guest memory, as on the Xbox
//
// KEVENT, KSEMAPHORE, KMUTANT, KTIMER, KTHREAD, KDPC and RTL_CRITICAL_SECTION
// are the guest's own structures (often initialized inline by XAPI and D3D:
// KeInitializeEvent is not even imported). The DISPATCHER_HEADER's Type and
// SignalState are the truth: every wait re-reads them, and every kernel
// operation writes them, so guest code that reads SignalState, or clears it
// directly, sees and makes the same state the kernel does. A direct guest
// write that *sets* an object signalled wakes nobody (NT does not support
// that either); the next wait sees it.
//
// The runtime keeps a side table, guest VA -> the FIFO of host waiters
// blocked on that object, created lazily and erased when empty. The guest
// WaitListHead is left as the guest initialized it (empty): no KWAIT_BLOCKs
// are linked into guest memory.
//
// ---- Locking (cpu/thread.h has the execution model)
//
// - One runtime mutex, the dispatcher lock (wait.cpp), guards the side table,
//   the per-thread APC queues, the DPC queue and the timer queue. The object
//   table (handles.cpp) has its own mutex; the two are never nested.
// - Lock order: CPU token, then the dispatcher lock. Nobody acquires the
//   token while holding the dispatcher lock, nobody blocks or yields while
//   holding it, and it is never held across a call into guest code.
// - Guest memory is written only by the token holder: waits are evaluated and
//   satisfied (a synchronization event cleared, a semaphore decremented, a
//   mutant acquired) either by the waiter at wait entry or by the signalling
//   thread on the waiter's behalf (NT's KiWaitTest), both holding the token.
//   A blocked waiter only sleeps on its host condition variable inside a
//   blocking_region (token released); when it wakes it takes the token back
//   and returns the status the signaller recorded. A timeout is decided
//   under the dispatcher lock without the token and touches host state only.
// - The host timer thread never touches guest memory: it moves expired
//   timers to a list and wakes the DPC thread, a guest thread (holding the
//   token) that signals the timers, wakes their waiters and runs DPCs.
//
// ---- DPCs
//
// One runtime guest thread (dpc.cpp), created lazily by the first
// KeInsertQueueDpc or KeSetTimer(Ex), runs DPC routines in FIFO order at
// DISPATCH_LEVEL (so they are never preempted) with KPCR.DpcRoutineActive = 1,
// stdcall (Dpc, DeferredContext, SystemArgument1, SystemArgument2). It
// releases the token only when the queue is empty.
//
// Layouts: nxdk xboxkrnl.h / xboxdef.h (CC0) at the MSVC i386 layout; the
// offsets below were checked with a `clang -target i686-pc-windows-msvc`
// probe (offsetof/sizeof) and are pinned by static_asserts.
#pragma once
#include <cstdint>
#include <initializer_list>
#include <mutex>
#include <string>

#include <uc2rt/guest.h>

#include "cpu/thread.h"
#include "log.h"

namespace uc2rt::kernel {

// ---- NTSTATUS ---------------------------------------------------------------
constexpr uint32_t STATUS_SUCCESS = 0, STATUS_ABANDONED = 0x80, STATUS_USER_APC = 0xC0,
                   STATUS_ALERTED = 0x101, STATUS_TIMEOUT = 0x102,
                   STATUS_OBJECT_NAME_EXISTS = 0x40000000u, STATUS_INVALID_HANDLE = 0xC0000008u,
                   STATUS_INVALID_PARAMETER = 0xC000000Du, STATUS_OBJECT_TYPE_MISMATCH = 0xC0000024u,
                   STATUS_OBJECT_NAME_COLLISION = 0xC0000035u, STATUS_MUTANT_NOT_OWNED = 0xC0000046u,
                   STATUS_SEMAPHORE_LIMIT_EXCEEDED = 0xC0000047u,
                   STATUS_INSUFFICIENT_RESOURCES = 0xC000009Au;
// File-system statuses (Task 6).
constexpr uint32_t STATUS_BUFFER_OVERFLOW = 0x80000005u, STATUS_NO_MORE_FILES = 0x80000006u,
                   STATUS_INVALID_INFO_CLASS = 0xC0000003u, STATUS_INFO_LENGTH_MISMATCH = 0xC0000004u,
                   STATUS_NO_SUCH_FILE = 0xC000000Fu, STATUS_INVALID_DEVICE_REQUEST = 0xC0000010u,
                   STATUS_END_OF_FILE = 0xC0000011u, STATUS_ACCESS_DENIED = 0xC0000022u,
                   STATUS_BUFFER_TOO_SMALL = 0xC0000023u, STATUS_OBJECT_NAME_INVALID = 0xC0000033u,
                   STATUS_OBJECT_NAME_NOT_FOUND = 0xC0000034u, STATUS_OBJECT_PATH_NOT_FOUND = 0xC000003Au,
                   STATUS_DISK_FULL = 0xC000007Fu, STATUS_FILE_IS_A_DIRECTORY = 0xC00000BAu,
                   STATUS_DIRECTORY_NOT_EMPTY = 0xC0000101u, STATUS_NOT_A_DIRECTORY = 0xC0000103u,
                   STATUS_CANNOT_DELETE = 0xC0000121u;

// ---- KOBJECTS (DISPATCHER_HEADER.Type) --------------------------------------
constexpr uint8_t EventNotificationObject = 0, EventSynchronizationObject = 1, MutantObject = 2,
                  QueueObject = 4, SemaphoreObject = 5, ThreadObject = 6, TimerNotificationObject = 8,
                  TimerSynchronizationObject = 9;
constexpr uint8_t KernelMode = 0, UserMode = 1;
constexpr uint32_t WaitAll = 0, WaitAny = 1;
constexpr uint32_t MAXIMUM_WAIT_OBJECTS = 64;
constexpr uint32_t CURRENT_THREAD_HANDLE = 0xFFFFFFFEu;  // NtCurrentThread()

// ---- Layouts (MSVC i386; probe values in the comments) -----------------------
namespace disp {  // DISPATCHER_HEADER
constexpr uint32_t Type = 0x00, Absolute = 0x01, Size = 0x02, Inserted = 0x03, SignalState = 0x04,
                   WaitListHead = 0x08, SIZE = 0x10;
}
namespace kevent { constexpr uint32_t SIZE = 0x10; }
namespace ksem { constexpr uint32_t Limit = 0x10, SIZE = 0x14; }
namespace kmutant {
constexpr uint32_t MutantListEntry = 0x10, OwnerThread = 0x18, Abandoned = 0x1C, SIZE = 0x20;
}
namespace ktimer {
constexpr uint32_t DueTime = 0x10, TimerListEntry = 0x18, Dpc = 0x20, Period = 0x24, SIZE = 0x28;
}
namespace kdpc {
constexpr uint32_t Type = 0x00, Inserted = 0x02, DpcListEntry = 0x04, DeferredRoutine = 0x0C,
                   DeferredContext = 0x10, SystemArgument1 = 0x14, SystemArgument2 = 0x18, SIZE = 0x1C;
constexpr uint16_t DpcObject = 19;
}
namespace kwait {  // KWAIT_BLOCK (not used in guest memory; for reference)
constexpr uint32_t Thread = 0x08, Object = 0x0C, NextWaitBlock = 0x10, WaitKey = 0x14, WaitType = 0x16,
                   SIZE = 0x18;
}
namespace kintr {  // KINTERRUPT
constexpr uint32_t ServiceRoutine = 0x00, ServiceContext = 0x04, BusInterruptLevel = 0x08, Irql = 0x0C,
                   Connected = 0x10, ShareVector = 0x11, Mode = 0x12, ServiceCount = 0x14,
                   DispatchCode = 0x18, SIZE = 0x70;
constexpr uint32_t PRIMARY_VECTOR_BASE = 0x30;  // Vector = BusInterruptLevel + 0x30
}
namespace critsec {  // RTL_CRITICAL_SECTION: an embedded synchronization KEVENT, then
constexpr uint32_t LockCount = 0x10, RecursionCount = 0x14, OwningThread = 0x18, SIZE = 0x1C;
}
namespace objhdr {  // OBJECT_HEADER, before the body of objects the runtime creates
constexpr uint32_t PointerCount = 0x00, HandleCount = 0x04, Type = 0x08, Flags = 0x0C, BODY = 0x10;
}
namespace objtype {  // OBJECT_TYPE (the type-object data exports)
constexpr uint32_t DefaultObject = 0x14, PoolTag = 0x18, SIZE = 0x1C;
}
namespace objattr {  // OBJECT_ATTRIBUTES; ObjectName is an OBJECT_STRING {Length, MaximumLength, Buffer}
constexpr uint32_t RootDirectory = 0x00, ObjectName = 0x04, Attributes = 0x08;
}

// Pinned to the probe (nxdk structs, clang -target i686-pc-windows-msvc).
static_assert(disp::SignalState == 4 && disp::WaitListHead == 8 && disp::SIZE == 0x10);
static_assert(ksem::Limit == disp::SIZE && ksem::SIZE == 0x14);
static_assert(kmutant::MutantListEntry == 0x10 && kmutant::OwnerThread == 0x18 && kmutant::Abandoned == 0x1C &&
              kmutant::SIZE == 0x20);
static_assert(ktimer::DueTime == 0x10 && ktimer::TimerListEntry == 0x18 && ktimer::Dpc == 0x20 &&
              ktimer::Period == 0x24 && ktimer::SIZE == 0x28);
static_assert(kdpc::Inserted == 2 && kdpc::DpcListEntry == 4 && kdpc::DeferredRoutine == 0x0C &&
              kdpc::DeferredContext == 0x10 && kdpc::SystemArgument1 == 0x14 && kdpc::SystemArgument2 == 0x18 &&
              kdpc::SIZE == 0x1C);
static_assert(kwait::Object == 0x0C && kwait::WaitType == 0x16 && kwait::SIZE == 0x18);
static_assert(kintr::Irql == 0x0C && kintr::Connected == 0x10 && kintr::ServiceCount == 0x14 &&
              kintr::DispatchCode == 0x18 && kintr::SIZE == 0x70);
static_assert(critsec::LockCount == 0x10 && critsec::RecursionCount == 0x14 && critsec::OwningThread == 0x18 &&
              critsec::SIZE == 0x1C);
static_assert(objhdr::BODY == 0x10 && objtype::PoolTag == 0x18 && objtype::SIZE == 0x1C);
// The thread object is the ETHREAD/KTHREAD: its header is the same DISPATCHER_HEADER.
static_assert(kthread::SignalState == disp::SignalState);

// ---- Waits (wait.cpp) ---------------------------------------------------------

// The identity a mutant or critical section records as its owner: the
// calling guest thread's KTHREAD, or a per-thread stand-in for host threads.
uint32_t current_kthread();

// Waits for `n` dispatcher objects (guest VAs; n = 0 is an alertable delay).
// `timeout`: nullptr = forever, else NT 100-ns units (negative relative,
// positive absolute system time, 0 = poll). Returns STATUS_SUCCESS + index
// (WaitAny), STATUS_SUCCESS (WaitAll), STATUS_ABANDONED (+ index),
// STATUS_TIMEOUT, or STATUS_USER_APC after running the thread's queued user
// APCs (alertable UserMode waits only). Releases the token while blocked.
// The caller holds no runtime lock; `c` is the calling thread's context
// (APC routines run on it).
uint32_t wait(GuestContext &c, const uint32_t *objs, uint32_t n, bool wait_all, bool alertable, uint8_t mode,
              const int64_t *timeout);

// The dispatcher lock (see above).
std::mutex &dispatcher_lock();
// With the dispatcher lock and the token held: satisfies, in FIFO order, the
// waiters of `obj` whose waits it now completes.
void wake_locked(uint32_t obj);

// Signal operations (token held, dispatcher lock not held). They return the
// previous SignalState, or an NTSTATUS where stated.
int32_t set_event(uint32_t ev);
int32_t pulse_event(uint32_t ev);
uint32_t release_semaphore(uint32_t sem, int32_t count, int32_t *prev);  // NTSTATUS
uint32_t release_mutant(uint32_t mut, int32_t *prev);                    // NTSTATUS
// Initializes a KMUTANT (NtCreateMutant), owned by the caller when `owned`.
void init_mutant(uint32_t mut, bool owned);

// Queues a user APC, NormalRoutine(NormalContext, SystemArgument1,
// SystemArgument2), for `t`; it runs at t's next alertable UserMode wait,
// which then returns STATUS_USER_APC (an alertable wait in progress ends
// now). False if t has terminated. For Task 6 (I/O completion routines).
UC2RT_API bool queue_user_apc(GuestThread *t, uint32_t routine, uint32_t context, uint32_t arg1, uint32_t arg2);

// Number of host waiters blocked on `obj` (tests).
UC2RT_API size_t waiter_count(uint32_t obj);
// Diagnostics (SIGUSR1): logs every blocked wait and every guest thread with
// the code addresses on its stack.
UC2RT_API void log_wait_state();

// cpu/thread.cpp: the thread has terminated (its SignalState is already 1):
// wakes its waiters and abandons the mutants it owns. Token held.
void thread_terminated(GuestThread &t);

// ---- Objects and handles (handles.cpp) ------------------------------------------

enum class ObKind : uint8_t { Event, Semaphore, Mutant, Timer, Thread, File, SymLink };

// Called (handle-table lock held) when a runtime-created object of kind `k` is
// freed, before its slot is cleared; it must not call back into the object
// manager. File objects use it to close their host state.
void set_delete_hook(ObKind k, void (*fn)(uint32_t va));

// Guest VA of the type-object data export of `k` (ExEventObjectType, ...),
// 0 when the XBE does not import it.
uint32_t type_object(ObKind k);

// Creates a runtime-owned object (OBJECT_HEADER + zeroed body of `body_size`
// bytes in the kernel window) with no references yet, named `name` when not
// empty. When the name exists already: *existing is set and that object is
// returned (or 0 when its kind differs). 0 on no memory.
uint32_t ob_create(ObKind k, uint32_t body_size, const std::string &name, bool *existing);
// A new handle to object `va` (+1 handle and pointer reference); 0 on failure.
uint32_t ob_open(uint32_t va);
// ObReferenceObjectByHandle: resolves `h` (or NtCurrentThread) to its object,
// checks `type_va` (0: any type) and takes a pointer reference.
uint32_t ob_reference_by_handle(uint32_t h, uint32_t type_va, uint32_t *va, ObKind *kind);
// Pointer references (Task 7's ObfDereferenceObject uses ob_dereference). An
// object the runtime created is freed when its last reference goes.
UC2RT_API void ob_reference(uint32_t va);
UC2RT_API void ob_dereference(uint32_t va);
// NtClose.
uint32_t ob_close(uint32_t h);
// ObReferenceObjectByName for the runtime's named objects: STATUS_SUCCESS
// with a pointer reference in *va, STATUS_OBJECT_NAME_NOT_FOUND, or
// STATUS_OBJECT_TYPE_MISMATCH (type_va 0: any type).
uint32_t ob_reference_by_name(const std::string &name, uint32_t type_va, uint32_t *va);

// cpu/thread.cpp: thread handles live in the same table.
uint32_t thread_handle_create(GuestThread &t);
GuestThread *thread_from_handle(uint32_t h);

// ---- DPCs and timers (dpc.cpp) -------------------------------------------------

// True when DPCs or expired timers are waiting for the DPC thread.
bool dpc_pending();

// A device raised its interrupt: the DPC thread runs the KINTERRUPT
// connected to `vector` (if any) at its IRQL. Callable from any host thread.
UC2RT_API void raise_interrupt(uint32_t vector);
// A device's work right before its service routine runs for `vector`, on the
// DPC thread holding the CPU token (no guest code runs meanwhile): the device
// model latches state the routine reads, as hardware does when it asserts
// the line.
UC2RT_API void set_interrupt_prologue(uint32_t vector, void (*fn)());
// Runs `vector`'s prologue and service routine right here, on the calling
// guest thread (which holds the CPU token) at the interrupt's IRQL, as an
// interrupt taken in the middle of that thread's code would. For a guest
// that spins at DISPATCH_LEVEL waiting for something only an interrupt
// delivers (the DPC thread can't run until it stops). False if nothing is
// connected to the vector.
UC2RT_API bool service_interrupt_here(GuestContext &c, uint32_t vector);

// ---- Interrupt objects (objects.cpp) ----------------------------------------------

// The KINTERRUPT connected to `vector`, or 0 (for the device models that
// raise interrupts later; nothing raises one in M2).
UC2RT_API uint32_t interrupt_for_vector(uint32_t vector);

}  // namespace uc2rt::kernel
