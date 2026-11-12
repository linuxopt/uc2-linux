// The NV2A command front-end (M3): Direct3D's own code builds NV2A push-buffer
// commands in guest memory and tells the GPU through the user channel
// registers at 0xFD800000 (+0x40 PUT, +0x44 GET, +0x48 REF). When the game
// writes PUT, every command from GET to PUT is decoded and handed to the
// renderer, then GET catches up, as the hardware would.
#pragma once
#include <cstdint>

#include "log.h"

namespace uc2rt::gpu {

constexpr uint32_t NV_USER = 0xFD800000u;       // channel 0's user registers
constexpr uint32_t NV_USER_PUT = NV_USER + 0x40;
constexpr uint32_t NV_USER_GET = NV_USER + 0x44;
constexpr uint32_t NV_USER_REF = NV_USER + 0x48;

// A store to PUT (from hw::on_write): runs the commands up to it.
void put_written(uint32_t put);
// Catches PUT stores that bypassed the hook (from hw::tick).
void poll();
// The driver resumed PGRAPH (NV_PGRAPH_FIFO = 1) after handling a trap.
void pgraph_resumed();
// FLIP_STALL was run: the kick-off waits for the frame's slot (pfifo.cpp).
void note_flip();
// FLIP_STALLs so far, and the longest gap between two since the last call (ms).
UC2RT_API uint64_t flips();
UC2RT_API double longest_flip_gap_ms();

// One decoded method: subchannel, method offset, the data word.
using MethodHandler = void (*)(uint32_t subch, uint32_t method, uint32_t data);
UC2RT_API void set_method_handler(MethodHandler fn);

// Counters for diagnostics.
UC2RT_API uint64_t methods_seen();
UC2RT_API uint64_t kickoffs();
UC2RT_API void log_histogram();  // every method's count so far

}  // namespace uc2rt::gpu
