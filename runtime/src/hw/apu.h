// The MCPX audio processing unit (APU), modelled (M5).
//
// DirectSound and XACT run as linked into the game and program the APU
// through its registers (0xFE800000) and the voice-processor method port;
// the runtime plays the hardware's part.
#pragma once
#include <cstdint>

#include "log.h"

namespace uc2rt::hw::apu {

constexpr uint32_t BASE = 0xFE800000u, SIZE = 0x80000u;

// A guest store into the APU range (from hw::on_write).
void on_write(uint32_t addr, uint32_t value, int size);

// Opens the SDL3 audio output (on the window's thread, after SDL is up).
UC2RT_API void open_output();

// The hardware's self-acting behaviour (from hw::tick).
void tick();

// Diagnostics (UC2_APU_LOG): per-register write counts and first values.
void log_writes();

}  // namespace uc2rt::hw::apu
