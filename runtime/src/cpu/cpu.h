// CPU hooks other than calls: cpuid, I/O ports, and naming guest addresses in
// reports.
#pragma once
#include <cstdint>
#include <string>

#include <uc2rt/guest.h>

namespace uc2rt::cpu {

void cpuid(GuestContext &c);

// I/O port table (ports.cpp). An unknown port, or a size the entry does not
// accept, is fatal (exit 77).
struct Port {
  uint16_t port;
  uint8_t sizes;  // bit mask of accepted sizes (1, 2, 4)
  uint32_t (*in)(int size);              // nullptr: not readable
  void (*out)(int size, uint32_t value);  // nullptr: not writable
  const char *evidence;                  // where the game uses it and why the value is right
};
void port_in(GuestContext &c, uint32_t addr, uint16_t port, int size);
void port_out(GuestContext &c, uint32_t addr, uint16_t port, int size);

// "0x%08x (in f_xxxxxxxx)" naming the lifted function containing addr, for
// fatal reports.
std::string where(uint32_t addr);

}  // namespace uc2rt::cpu
