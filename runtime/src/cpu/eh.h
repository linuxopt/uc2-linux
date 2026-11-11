// C++ exception continuations (ABI 5, see <uc2rt/guest.h>): the landings of
// lifted functions that install exception frames, and the non-local jump to
// a continuation that MSVC's exception dispatch ends with.
#pragma once
#include <cstdint>

#include <uc2rt/guest.h>

#include "log.h"

namespace uc2rt::eh {

// The game library's continuation table (sorted).
UC2RT_API void set_continuations(const uint32_t *addrs, uint32_t count);
bool is_continuation(uint32_t addr);

// Jumps to `target` in the frame whose EBP the guest just restored: the
// landing of that frame takes over, abandoning the host frames below it.
[[noreturn]] void resume(GuestContext *c, uint32_t target);

// Forgets the calling thread's landings (its frames were abandoned).
void reset_thread();

}  // namespace uc2rt::eh
