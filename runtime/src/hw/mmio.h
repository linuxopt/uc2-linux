// Interim register behaviour for the hardware the game's own drivers program
// directly (the MMIO ranges are plain memory). Only what start-up needs:
// fixed status values, and bits the hardware clears by itself. M3/M5 replace
// the graphics and audio drivers with the runtime's own; this shrinks then.
#pragma once
#include <cstdint>

#include "log.h"

namespace uc2rt::hw {

// Sets the registers' power-on values. Boot calls it once.
UC2RT_API void init();

// Applies the registers' self-acting behaviour (a reset bit the hardware
// clears, ...). Called from safepoints (about every quantum while a guest
// thread spins) and from kernel calls, holding the CPU token.
UC2RT_API void tick();

// A guest store to the hardware range (uc2_mmio_write).
void on_write(uint32_t addr, uint32_t value, int size);

}  // namespace uc2rt::hw
