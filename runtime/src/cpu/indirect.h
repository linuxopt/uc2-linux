// Indirect call/jump dispatch for the lifted code: guest address -> function.
#pragma once
#include <cstdint>
#include <string>

#include <uc2rt/guest.h>

#include "log.h"

namespace uc2rt {

// The generated game's function table (sorted by address, strictly ascending).
// Boot calls this once after game_open; tests pass their own table.
UC2RT_API void set_func_table(const UC2FuncEntry *table, uint32_t count);

// Entry for exactly `addr`, or nullptr.
const UC2FuncEntry *find_func(uint32_t addr);
// The entry with the highest address <= `addr` (the function that probably
// contains it), or nullptr.
const UC2FuncEntry *find_func_containing(uint32_t addr);

// "f_xxxxxxxx" when `host_addr` lies inside such a function of a loaded
// library (the game .so exports its f_ symbols), otherwise "unknown".
std::string caller_name(const void *host_addr);

// Appends `0x%08x` to <data-dir>/build/hints.txt (creating build/), once per
// target. False if the file cannot be written.
bool record_hint(uint32_t target);

// Records the hint, reports "indirect miss at 0x%08x from <function>" and
// exits with code UC2RT_EXIT_INDIRECT_MISS (71, <uc2rt/exit_codes.h>).
[[noreturn]] void indirect_miss(uint32_t target, const void *host_return_address);

}  // namespace uc2rt
