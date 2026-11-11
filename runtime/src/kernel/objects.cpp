// Event, semaphore and mutant exports (Ke on guest objects, Nt through
// handles), and interrupt objects. See objects.h.
#include "kernel/objects.h"

#include <map>
#include <string>

#include "kernel/dispatch.h"

namespace uc2rt::kernel {
namespace {

std::mutex g_intr_mu;
std::map<uint32_t, uint32_t> g_interrupts;  // vector -> KINTERRUPT

void init_header(uint32_t va, uint8_t type, uint32_t size, int32_t state) {
  M8(va + disp::Type) = type;
  M8(va + disp::Absolute) = 0;
  M8(va + disp::Size) = uint8_t(size / 4);
  M8(va + disp::Inserted) = 0;
  M32(va + disp::SignalState) = uint32_t(state);
  M32(va + disp::WaitListHead) = M32(va + disp::WaitListHead + 4) = va + disp::WaitListHead;
}

// OBJECT_ATTRIBUTES.ObjectName (an OBJECT_STRING of 8-bit characters), or "".
std::string object_name(uint32_t attr) {
  if (!attr) return {};
  const uint32_t str = M32(attr + objattr::ObjectName);
  if (!str) return {};
  const uint16_t len = M16(str);
  const uint32_t buf = M32(str + 4);
  if (!len || !buf) return {};
  return std::string(reinterpret_cast<const char *>(uc2_mem + buf), len);
}

// Creates (or, by name, opens) an object and stores a handle to it in *out.
template <class Init>
uint32_t create(ObKind k, uint32_t size, uint32_t out, uint32_t attr, Init init) {
  bool existing = false;
  const uint32_t va = ob_create(k, size, object_name(attr), &existing);
  if (!va) return existing ? STATUS_OBJECT_TYPE_MISMATCH : STATUS_INSUFFICIENT_RESOURCES;
  if (!existing) init(va);
  const uint32_t h = ob_open(va);
  if (!h) {
    ob_reference(va);
    ob_dereference(va);  // frees a new object
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  M32(out) = h;
  return existing ? STATUS_OBJECT_NAME_EXISTS : STATUS_SUCCESS;
}

// Runs `f(va)` on the object of handle `h` when it is of kind `k`.
template <class F>
uint32_t with_object(uint32_t h, ObKind k, F f) {
  uint32_t va = 0;
  ObKind kind;
  const uint32_t st = ob_reference_by_handle(h, 0, &va, &kind);
  if (st != STATUS_SUCCESS) return st;
  const uint32_t r = kind == k ? f(va) : STATUS_OBJECT_TYPE_MISMATCH;
  ob_dereference(va);
  return r;
}

}  // namespace

uint32_t interrupt_for_vector(uint32_t vector) {
  std::lock_guard<std::mutex> lk(g_intr_mu);
  auto it = g_interrupts.find(vector);
  return it == g_interrupts.end() ? 0 : it->second;
}

}  // namespace uc2rt::kernel

using namespace uc2rt;
using namespace uc2rt::kernel;

// ---- Events ----------------------------------------------------------------------

// KeSetEvent(PRKEVENT Event, KPRIORITY Increment, BOOLEAN Wait): previous state.
UC2_KERNEL(KeSetEvent) { return uint32_t(set_event(a[0])); }

// NtCreateEvent(OUT PHANDLE EventHandle, POBJECT_ATTRIBUTES ObjectAttributes OPTIONAL,
//   EVENT_TYPE EventType, BOOLEAN InitialState)
UC2_KERNEL(NtCreateEvent) {
  const uint32_t type = a[2];
  if (type > EventSynchronizationObject) return STATUS_INVALID_PARAMETER;
  const int32_t initial = (a[3] & 0xFF) ? 1 : 0;
  return create(ObKind::Event, kevent::SIZE, a[0], a[1],
                [&](uint32_t va) { init_header(va, uint8_t(type), kevent::SIZE, initial); });
}

// NtSetEvent / NtPulseEvent(HANDLE EventHandle, OUT PLONG PreviousState OPTIONAL)
UC2_KERNEL(NtSetEvent) {
  return with_object(a[0], ObKind::Event, [&](uint32_t ev) {
    const int32_t prev = set_event(ev);
    if (a[1]) M32(a[1]) = uint32_t(prev);
    return STATUS_SUCCESS;
  });
}

UC2_KERNEL(NtPulseEvent) {
  return with_object(a[0], ObKind::Event, [&](uint32_t ev) {
    const int32_t prev = pulse_event(ev);
    if (a[1]) M32(a[1]) = uint32_t(prev);
    return STATUS_SUCCESS;
  });
}

// NtClearEvent(HANDLE EventHandle)
UC2_KERNEL(NtClearEvent) {
  return with_object(a[0], ObKind::Event, [&](uint32_t ev) {
    M32(ev + disp::SignalState) = 0;
    return STATUS_SUCCESS;
  });
}

// ---- Semaphores and mutants ---------------------------------------------------------

// NtCreateSemaphore(OUT PHANDLE SemaphoreHandle, POBJECT_ATTRIBUTES ObjectAttributes OPTIONAL,
//   LONG InitialCount, LONG MaximumCount)
UC2_KERNEL(NtCreateSemaphore) {
  const int32_t initial = int32_t(a[2]), limit = int32_t(a[3]);
  if (limit <= 0 || initial < 0 || initial > limit) return STATUS_INVALID_PARAMETER;
  return create(ObKind::Semaphore, ksem::SIZE, a[0], a[1], [&](uint32_t va) {
    init_header(va, SemaphoreObject, ksem::SIZE, initial);
    M32(va + ksem::Limit) = uint32_t(limit);
  });
}

// NtReleaseSemaphore(HANDLE SemaphoreHandle, LONG ReleaseCount, OUT PLONG PreviousCount OPTIONAL)
UC2_KERNEL(NtReleaseSemaphore) {
  return with_object(a[0], ObKind::Semaphore, [&](uint32_t sem) {
    int32_t prev = 0;
    const uint32_t st = release_semaphore(sem, int32_t(a[1]), &prev);
    if (st == STATUS_SUCCESS && a[2]) M32(a[2]) = uint32_t(prev);
    return st;
  });
}

// NtCreateMutant(OUT PHANDLE MutantHandle, POBJECT_ATTRIBUTES ObjectAttributes OPTIONAL,
//   BOOLEAN InitialOwner)
UC2_KERNEL(NtCreateMutant) {
  const bool owned = (a[2] & 0xFF) != 0;
  return create(ObKind::Mutant, kmutant::SIZE, a[0], a[1], [&](uint32_t va) { init_mutant(va, owned); });
}

// NtReleaseMutant(HANDLE MutantHandle, OUT PLONG PreviousCount OPTIONAL)
UC2_KERNEL(NtReleaseMutant) {
  return with_object(a[0], ObKind::Mutant, [&](uint32_t mut) {
    int32_t prev = 0;
    const uint32_t st = release_mutant(mut, &prev);
    if (st == STATUS_SUCCESS && a[1]) M32(a[1]) = uint32_t(prev);
    return st;
  });
}

// ---- Interrupt objects --------------------------------------------------------------
// Connecting registers the KINTERRUPT for its vector (interrupt_for_vector);
// no device model raises interrupts in M2.

// KeInitializeInterrupt(PKINTERRUPT Interrupt, PKSERVICE_ROUTINE ServiceRoutine,
//   PVOID ServiceContext, ULONG Vector, KIRQL Irql, KINTERRUPT_MODE InterruptMode,
//   BOOLEAN ShareVector)
UC2_KERNEL(KeInitializeInterrupt) {
  const uint32_t i = a[0];
  M32(i + kintr::ServiceRoutine) = a[1];
  M32(i + kintr::ServiceContext) = a[2];
  M32(i + kintr::BusInterruptLevel) = a[3] - kintr::PRIMARY_VECTOR_BASE;
  M32(i + kintr::Irql) = a[4] & 0xFF;
  M8(i + kintr::Connected) = 0;
  M8(i + kintr::ShareVector) = uint8_t(a[6]);
  M8(i + kintr::Mode) = uint8_t(a[5]);
  M32(i + kintr::ServiceCount) = 0;
  return 0;
}

// KeConnectInterrupt(PKINTERRUPT Interrupt): FALSE when it is connected
// already or its vector is taken.
UC2_KERNEL(KeConnectInterrupt) {
  const uint32_t i = a[0];
  const uint32_t vector = M32(i + kintr::BusInterruptLevel) + kintr::PRIMARY_VECTOR_BASE;
  std::lock_guard<std::mutex> lk(g_intr_mu);
  if (M8(i + kintr::Connected) || g_interrupts.count(vector)) return 0;
  g_interrupts[vector] = i;
  M8(i + kintr::Connected) = 1;
  return 1;
}

// KeDisconnectInterrupt(PKINTERRUPT Interrupt): FALSE when it was not connected.
UC2_KERNEL(KeDisconnectInterrupt) {
  const uint32_t i = a[0];
  const uint32_t vector = M32(i + kintr::BusInterruptLevel) + kintr::PRIMARY_VECTOR_BASE;
  std::lock_guard<std::mutex> lk(g_intr_mu);
  if (!M8(i + kintr::Connected)) return 0;
  auto it = g_interrupts.find(vector);
  if (it != g_interrupts.end() && it->second == i) g_interrupts.erase(it);
  M8(i + kintr::Connected) = 0;
  return 1;
}

// KeSynchronizeExecution(PKINTERRUPT Interrupt, PKSYNCHRONIZE_ROUTINE
//   SynchronizeRoutine, PVOID SynchronizeContext): runs the routine at the
// interrupt's IRQL (excluding its ISR, which runs at that IRQL too) and
// returns its BOOLEAN.
UC2_KERNEL(KeSynchronizeExecution) {
  const uint8_t old = set_irql(c, uint8_t(M32(a[0] + kintr::Irql)));
  const uint32_t r = call_guest(c, a[1], {a[2]});
  set_irql(c, old);
  return r & 0xFF;
}
