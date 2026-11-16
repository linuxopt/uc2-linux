// The Xbox's network card (an nForce MCP Ethernet controller at 0xFEF00000,
// interrupt line 4), as the game's own XNET driver programs it:
//
//   0x000 interrupt status (write 1 to clear)   0x004 interrupt mask
//   0x100 transmit ring (physical)              0x104 receive ring (physical)
//   0x108 ring sizes: (receive count - 1) << 16 | (transmit count - 1)
//   0x144 control: 0x10 reset, 0x04 -> reports idle (0x08), 0x01 transmit
//         kick, 0x02 receive restart
//   0x0A8/0x0AC the card's MAC address
//
// Descriptors are 8 bytes: the buffer's physical address, then flags and
// length. Bit 31 means the card owns the descriptor. Transmit: bit 16 marks
// the last piece of a frame and the low 16 bits are the piece's length - 1;
// the card clears bit 31 when sent. Receive: the driver hands buffers over as
// 0x800007FD (2,046 bytes); the card writes the frame and sets the flags to
// bit 16 (valid) | length, clearing bit 31.
//
// Frames the game sends go to net::send_frame; frames from the relay are put
// in the receive ring on the hardware tick (with the CPU token held).
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

#include "log.h"

namespace uc2rt::hw::nic {

constexpr uint32_t BASE = 0xFEF00000u;
constexpr uint32_t SIZE = 0x1000;
constexpr uint32_t VECTOR = 0x34;  // HalGetInterruptVector(4)

// Interrupt status bits.
constexpr uint32_t IRQ_RX = 0x0002, IRQ_RX_NOBUF = 0x0004, IRQ_TX_OK = 0x0010;

void init();
void on_write(uint32_t addr, uint32_t value, int size);
// Delivers frames waiting in the relay.
void tick();

// Puts one frame in the receive ring (CPU token held); false when the ring
// has no free buffer or the receiver is not set up.
bool receive(const uint8_t *frame, size_t len);
// Where transmitted frames go (default net::send_frame); tests replace it.
using TransmitFn = void (*)(const uint8_t *frame, size_t len);
void set_transmit(TransmitFn fn);

}  // namespace uc2rt::hw::nic
