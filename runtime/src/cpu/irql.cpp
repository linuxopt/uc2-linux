// IRQL: KPCR.Irql (+0x24, which guest code reads directly) mirrored in the
// thread's SchedState for the preemption handler. Raising to DISPATCH_LEVEL
// suppresses preemption; lowering below it lets the hook exit of the
// KfLowerIrql call honour a pending yield (HookScope in uc2_kernel_call).
// DPCs run on their own guest thread (kernel/dpc.cpp); lowering below
// DISPATCH_LEVEL while DPCs are queued requests that yield, so the DPC
// thread gets the CPU as soon as the IRQL allows, as on the Xbox.
#include <cstdio>

#include "cpu/thread.h"
#include "kernel/dispatch.h"
#include "kernel/objects.h"

namespace uc2rt {

uint8_t set_irql(GuestContext &c, uint8_t irql) {
  if (!c.fs_base) fatal(77, "IRQL change on a guest context without a KPCR (fs_base = 0)");
  const uint8_t old = M8(c.fs_base + kpcr::Irql);
  M8(c.fs_base + kpcr::Irql) = irql;
  if (token::SchedState *s = token::self()) s->irql.store(irql, std::memory_order_relaxed);
  return old;
}

}  // namespace uc2rt

using namespace uc2rt;

UC2_KERNEL(KeRaiseIrqlToDpcLevel) { return set_irql(c, token::DISPATCH_LEVEL); }
// KfRaiseIrql / KfLowerIrql: FASTCALL, NewIrql in CL.
UC2_KERNEL(KfRaiseIrql) { return set_irql(c, uint8_t(a[0])); }
// VOID: EAX and EDX are left as they were (the conservative choice for code
// that might read them after the call).
UC2_KERNEL(KfLowerIrql) {
  const uint8_t irql = uint8_t(a[0]);
  set_irql(c, irql);
  if (irql < token::DISPATCH_LEVEL && kernel::dpc_pending())
    if (token::SchedState *s = token::self()) s->pending_yield.store(1, std::memory_order_relaxed);
  return c.r[EAX] | (uint64_t(c.r[EDX]) << 32);
}
