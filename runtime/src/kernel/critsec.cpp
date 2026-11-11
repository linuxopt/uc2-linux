// RTL_CRITICAL_SECTION (nxdk xboxdef.h layout): an embedded synchronization
// KEVENT, then LockCount (-1 when free), RecursionCount and OwningThread (the
// owner's KTHREAD). The Xbox kernel's algorithm: LockCount counts the owner's
// entries plus the threads waiting, minus one; a contended Enter waits on
// the embedded event, and the final Leave sets it when LockCount says a
// thread is waiting. The caller holds the token, so the read-modify-writes
// of the guest fields are atomic with respect to other guest threads, as the
// kernel's interlocked instructions make them on the Xbox.
#include "kernel/dispatch.h"
#include "kernel/objects.h"

using namespace uc2rt;
using namespace uc2rt::kernel;

namespace {

int32_t get(uint32_t cs, uint32_t off) { return int32_t(M32(cs + off)); }
void put(uint32_t cs, uint32_t off, int32_t v) { M32(cs + off) = uint32_t(v); }

}  // namespace

// RtlInitializeCriticalSection(PRTL_CRITICAL_SECTION CriticalSection)
UC2_KERNEL(RtlInitializeCriticalSection) {
  const uint32_t cs = a[0];
  M8(cs + disp::Type) = EventSynchronizationObject;
  M8(cs + disp::Absolute) = 0;
  M8(cs + disp::Size) = uint8_t(kevent::SIZE / 4);
  M8(cs + disp::Inserted) = 0;
  M32(cs + disp::SignalState) = 0;
  M32(cs + disp::WaitListHead) = M32(cs + disp::WaitListHead + 4) = cs + disp::WaitListHead;
  put(cs, critsec::LockCount, -1);
  put(cs, critsec::RecursionCount, 0);
  M32(cs + critsec::OwningThread) = 0;
  return 0;
}

// RtlEnterCriticalSection(PRTL_CRITICAL_SECTION CriticalSection)
UC2_KERNEL(RtlEnterCriticalSection) {
  const uint32_t cs = a[0];
  const uint32_t me = current_kthread();
  const int32_t lc = get(cs, critsec::LockCount) + 1;
  put(cs, critsec::LockCount, lc);
  if (lc != 0) {
    if (M32(cs + critsec::OwningThread) == me) {
      put(cs, critsec::RecursionCount, get(cs, critsec::RecursionCount) + 1);
      return 0;
    }
    wait(c, &cs, 1, false, false, KernelMode, nullptr);  // the owner's final Leave sets the event
  }
  M32(cs + critsec::OwningThread) = me;
  put(cs, critsec::RecursionCount, 1);
  return 0;
}

// RtlTryEnterCriticalSection(PRTL_CRITICAL_SECTION CriticalSection): BOOLEAN.
UC2_KERNEL(RtlTryEnterCriticalSection) {
  const uint32_t cs = a[0];
  const uint32_t me = current_kthread();
  if (get(cs, critsec::LockCount) == -1) {
    put(cs, critsec::LockCount, 0);
    M32(cs + critsec::OwningThread) = me;
    put(cs, critsec::RecursionCount, 1);
    return 1;
  }
  if (M32(cs + critsec::OwningThread) == me) {
    put(cs, critsec::LockCount, get(cs, critsec::LockCount) + 1);
    put(cs, critsec::RecursionCount, get(cs, critsec::RecursionCount) + 1);
    return 1;
  }
  return 0;
}

// RtlLeaveCriticalSection(PRTL_CRITICAL_SECTION CriticalSection)
UC2_KERNEL(RtlLeaveCriticalSection) {
  const uint32_t cs = a[0];
  const int32_t rec = get(cs, critsec::RecursionCount) - 1;
  put(cs, critsec::RecursionCount, rec);
  const int32_t lc = get(cs, critsec::LockCount) - 1;
  put(cs, critsec::LockCount, lc);
  if (rec != 0) return 0;
  M32(cs + critsec::OwningThread) = 0;
  if (lc >= 0) set_event(cs);  // a thread is waiting: hand it the section
  return 0;
}
