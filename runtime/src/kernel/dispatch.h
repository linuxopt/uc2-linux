// Xbox kernel exports: the export table (exports.inc), handler registration,
// the kernel-call contract, KDATA objects and the thunk table.
//
// Kernel-call contract (docs/notes/m1-results.md): lifted code calls
// uc2_kernel_call(ctx, ordinal) with the return address on top of the guest
// stack. The runtime runs the handler, pops the return address plus the
// STD/FAST stack arguments (CDECL: only the return address), stores the
// result in EAX (EDX = its high half) and sets ctx->eip to the return address.
#pragma once
#include <cstddef>
#include <cstdint>

#include <uc2rt/guest.h>
#include <uc2rt/uc2fs.h>

#include "log.h"
#include "mem/phys_alloc.h"

namespace uc2rt {

enum class Conv : uint8_t { STD, FAST, CDECL };

// Arguments of one kernel call, read per the calling convention. FAST: the
// first two come from ECX and EDX (captured at entry), the rest from the stack.
struct KArgs {
  uint32_t ecx, edx;
  uint32_t sp;  // guest address of the first stack argument (ESP at entry + 4)
  Conv conv;
  uint32_t operator[](unsigned i) const {
    if (conv == Conv::FAST) {
      if (i == 0) return ecx;
      if (i == 1) return edx;
      i -= 2;
    }
    return M32(sp + 4u * i);
  }
  // Two consecutive slots as a little-endian 64-bit value (LARGE_INTEGER).
  uint64_t u64(unsigned i) const { return (*this)[i] | (uint64_t((*this)[i + 1]) << 32); }
};

using KHandler = uint64_t (*)(GuestContext &, const KArgs &);

// Initial contents of a KDATA object: `host` points at its zero-filled bytes
// (host == uc2_mem + va), `bytes` is its size.
using KDataInit = void (*)(uint8_t *host, uint32_t va, uint32_t bytes);

namespace kernel {

struct ExportInfo {
  uint32_t ord;
  const char *name;
  bool is_data;
  Conv conv;        // functions only
  uint8_t nargs;    // functions only: 32-bit argument slots
  uint32_t bytes;   // data only: documented size
};

constexpr uint32_t KSENTINEL_BASE = 0xFFFE0000u;
constexpr uint32_t MAX_ORDINAL = 366;

// The whole table, ordinals 1..MAX_ORDINAL in order.
const ExportInfo *exports(size_t *count);
const ExportInfo *find_export(uint32_t ord);        // nullptr when not an export
const ExportInfo *find_export(const char *name);

constexpr uint32_t sentinel_for(uint32_t ord) { return KSENTINEL_BASE + ord * 4u; }
constexpr bool is_sentinel(uint32_t va) {
  return va >= KSENTINEL_BASE && va <= sentinel_for(MAX_ORDINAL) && (va & 3u) == 0;
}
constexpr uint32_t sentinel_ordinal(uint32_t va) { return (va - KSENTINEL_BASE) / 4u; }

// ---- Handlers -------------------------------------------------------------
// Registers the handler of the export called `name` (at static-init time via
// UC2_KERNEL). A name that is not a function export, or a second handler for
// the same export, is fatal (exit 72) unless `replace` is set (tests).
UC2RT_API void register_handler(const char *name, KHandler fn, bool replace = false);
UC2RT_API void clear_handler(const char *name);
KHandler handler_for(uint32_t ord);

// The kernel call itself (also reached from uc2_call_indirect/uc2_jump_indirect
// for sentinel targets). Runs inside FpuGuard.
void call(GuestContext &c, uint32_t ord);

// ---- KDATA ----------------------------------------------------------------
// Registers the initial contents of the data export `name`. `bytes_override`
// replaces the documented size when non-zero. A name that is not a data export
// or registered twice is fatal (exit 72).
UC2RT_API void register_kdata(const char *name, uint32_t bytes_override, KDataInit init);
// True when a UC2_KDATA initializer is registered for data export `ord`.
UC2RT_API bool kdata_has_initializer(uint32_t ord);
// Guest address of the allocated object of data export `ord`, 0 if none yet
// (objects exist only for the exports the loaded XBE imports).
UC2RT_API uint32_t kdata_va(uint32_t ord);

// ---- Boot -----------------------------------------------------------------
// Gives the kernel the physical allocator KDATA objects come from.
UC2RT_API void init(mem::PhysAlloc &phys);
// That allocator (nullptr before init): kernel objects the runtime creates
// (NtCreateEvent, ...) also come from it.
mem::PhysAlloc *phys_alloc();
// Fills the kernel thunk table of `x` (already loaded into guest memory):
// function slots get sentinel addresses, data slots the guest address of a
// zero-filled kernel-window object whose initializer, if any, has run.
// An imported ordinal that is not in the export table is fatal (exit 73).
UC2RT_API void init_thunks(const Uc2Xbe *x);
// Same from raw ordinals: slot i of the table at `thunk_va` imports ords[i].
UC2RT_API void init_thunks(uint32_t thunk_va, const uint32_t *ords, size_t n);

}  // namespace kernel

// Writes the report for a kernel call that has no handler (or hits a data
// export) and exits with code 70.
[[noreturn]] UC2RT_API void fatal_unimplemented_export(uint32_t ord, const char *name);

// Registers a handler at static-init time.
struct KRegistrar {
  KRegistrar(const char *name, KHandler fn) { kernel::register_handler(name, fn); }
};
struct KDataRegistrar {
  KDataRegistrar(const char *name, uint32_t bytes_override, KDataInit init) {
    kernel::register_kdata(name, bytes_override, init);
  }
};

}  // namespace uc2rt

// UC2_KERNEL(Name) { ... }  defines uint64_t k_Name(GuestContext &c, const KArgs &a)
// and registers it as the handler of export Name.
#define UC2_KERNEL(Name)                                                              \
  static uint64_t k_##Name(GuestContext &c, const uc2rt::KArgs &a);                   \
  static const uc2rt::KRegistrar kreg_##Name(#Name, k_##Name);                        \
  static uint64_t k_##Name([[maybe_unused]] GuestContext &c,                          \
                           [[maybe_unused]] const uc2rt::KArgs &a)

// UC2_KDATA(Name, bytes_override_or_0, init_fn): registers the initial contents
// of data export Name; init_fn is a uc2rt::KDataInit.
#define UC2_KDATA(Name, BytesOverride, InitFn) \
  static const uc2rt::KDataRegistrar kdreg_##Name(#Name, (BytesOverride), (InitFn))
