// The MCPX AC'97 controller's bus-master DMA (M5).
//
// DirectSound plays its final mix through AC'97 output channels (analog PCM
// out at +0x10, S/PDIF at +0x70): a list of up to 32 buffer descriptors per
// channel, walked at the codec's 48 kHz, with an interrupt (IRQ 6, vector
// 0x36) when a buffer completes. Those interrupts are DirectSound's clock.
// The runtime runs the DMA in real time.
#pragma once
#include <cstdint>

#include "log.h"

namespace uc2rt::hw::ac97 {

constexpr uint32_t BASE = 0xFEC00000u;      // mixer (codec) registers
constexpr uint32_t NABM = 0xFEC00100u;      // bus-master registers
constexpr uint32_t GLOB_STA = 0xFEC00130u;
constexpr uint32_t VECTOR = 0x30 + 6;

// Register reset values and the DMA thread. Once, at boot.
void init();

// A guest store into the AC'97 range.
void on_write(uint32_t addr, uint32_t value, int size);

// Where completed output buffers go: 16-bit stereo frames at 48 kHz from
// channel `offset` (0x10 PCM out, 0x70 S/PDIF). Called on the DMA thread.
using Sink = void (*)(uint32_t offset, const int16_t *frames, uint32_t count);
UC2RT_API void set_sink(Sink s);

}  // namespace uc2rt::hw::ac97
