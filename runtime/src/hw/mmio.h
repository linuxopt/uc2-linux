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

// Vertical blanks so far (counted whether or not the interrupt is enabled),
// and a wait until the count passes `seq`. The period follows the monitor's
// refresh rate when that is close to 60 Hz, else 60 Hz.
UC2RT_API uint64_t vblanks();
// Asks the vblank thread to log every guest thread's wait state (SIGUSR1).
UC2RT_API void request_wait_dump();
void wait_vblank_after(uint64_t seq);

// The audio DSP's command mailbox: a dword in RAM where DirectSound posts a
// command and waits for the DSP firmware to clear it. Without the DSP, the
// tick acknowledges every command (clears the dword). Idempotent.
UC2RT_API void add_dsp_mailbox(uint32_t addr);

// Recomputes the GPU's interrupt summary and, when a unit has an enabled
// interrupt pending, raises the GPU interrupt (vector 0x33).
void gpu_interrupt();

// A guest store to the hardware range (uc2_mmio_write).
void on_write(uint32_t addr, uint32_t value, int size);

}  // namespace uc2rt::hw
