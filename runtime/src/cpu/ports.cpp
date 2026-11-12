// I/O ports the game touches with in/out. The table starts empty: each entry
// is added with its evidence (call site and what the value means), and every
// other access ends the run (exit 77) naming the port, size and function.
//
// Known sites in the reference disc (lift census):
// - 0x388c98 `out dx,al` and 0x38d1cd `in al,dx`, DX = 0x80C0: the MCPX
//   power-management I/O block at 0x8000 (+0xC0); D3D's device creation
//   writes it and reads it back. Modelled as a latch; bit 5 is the field.
#include <cstdio>
#include <array>

#include "cpu/cpu.h"
#include "hw/mmio.h"
#include "log.h"

namespace uc2rt::cpu {
namespace {

// MCPX PM register 0x80C0: a byte the runtime stores and returns, except
// bit 5, the video encoder's current field, which alternates every vertical
// blank as an interlaced display's does. D3D's vblank handler (0x38cef8)
// keeps it for GetDisplayFieldStatus (0x382610), and the movie player
// (0x2c6279) starts a movie only on an even field: with a constant bit,
// full-screen movies never started.
uint8_t g_pm_c0 = 0;
uint32_t pm_c0_in(int) { return uint32_t(g_pm_c0 & ~0x20u) | ((hw::vblanks() & 1) ? 0x20u : 0u); }
void pm_c0_out(int, uint32_t v) { g_pm_c0 = uint8_t(v); }

// {port, sizes, in, out, "evidence"}; grow the array size with each entry.
constexpr std::array<Port, 1> kPorts{{
    {0x80C0, 1, pm_c0_in, pm_c0_out, "D3D device creation: out at 0x388c98, in at 0x38d1cd (MCPX PM +0xC0)"},
}};

const Port *find(uint16_t port, int size) {
  for (const Port &p : kPorts)
    if (p.port == port && (p.sizes & size)) return &p;
  return nullptr;
}

uint32_t mask(int size) { return size == 1 ? 0xFFu : size == 2 ? 0xFFFFu : 0xFFFFFFFFu; }

[[noreturn]] void unknown(const char *dir, uint32_t addr, uint16_t port, int size) {
  char buf[200];
  std::snprintf(buf, sizeof buf, "unknown I/O port: %s port 0x%04x, size %d, at %s", dir, port, size,
                where(addr).c_str());
  fatal(77, buf);
}

}  // namespace

void port_in(GuestContext &c, uint32_t addr, uint16_t port, int size) {
  const Port *p = find(port, size);
  if (!p || !p->in) unknown("in from", addr, port, size);
  const uint32_t m = mask(size);
  c.r[EAX] = (c.r[EAX] & ~m) | (p->in(size) & m);
}

void port_out(GuestContext &c, uint32_t addr, uint16_t port, int size) {
  const Port *p = find(port, size);
  if (!p || !p->out) unknown("out to", addr, port, size);
  p->out(size, c.r[EAX] & mask(size));
}

}  // namespace uc2rt::cpu
