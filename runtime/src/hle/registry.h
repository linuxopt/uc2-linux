// Runtime replacements for game functions (profile `hle = "Name"`).
//
// A replaced function's body is `uc2_hle(ctx, addr, "Name")`. The handler
// registered under that name does the function's work in the runtime and
// returns as the guest function would: hle_return() pops the return address
// (and stack arguments for callee-pops conventions) and sets eip.
//
// The name "@trace" is built in: a traced function (xrecomp lift --trace)
// logs its entry with its register and stack arguments, then runs as usual.
#pragma once
#include <cstdint>

#include <uc2rt/guest.h>

#include "log.h"

namespace uc2rt::hle {

using Handler = void (*)(GuestContext &c, uint32_t addr);

UC2RT_API void register_handler(const char *name, Handler fn);
Handler find(const char *name);

// Returns from the replaced guest function: EAX = eax, pops the return
// address plus `stack_arg_bytes` (0 for cdecl), eip = return address.
UC2RT_API void hle_return(GuestContext &c, uint32_t eax, uint32_t stack_arg_bytes);

// Stack argument i (0-based) of the replaced function, at ESP + 4 + 4i.
inline uint32_t arg(const GuestContext &c, unsigned i) { return M32(c.r[ESP] + 4u + 4u * i); }

void dispatch(GuestContext &c, uint32_t addr, const char *name);

struct Registrar {
  Registrar(const char *name, Handler fn) { register_handler(name, fn); }
};

}  // namespace uc2rt::hle

#define UC2_HLE(Name)                                                          \
  static void hle_##Name(GuestContext &c, uint32_t addr);                      \
  static const uc2rt::hle::Registrar hlereg_##Name(#Name, hle_##Name);         \
  static void hle_##Name([[maybe_unused]] GuestContext &c, [[maybe_unused]] uint32_t addr)
