// XAPI's controller functions (the XPP library linked into the game), on the
// runtime's input (input/input.h) instead of the Xbox's USB stack.
//
// The game finds controllers through XGetDevices / XGetDeviceChanges, which
// only read the gamepad device type's record: connected ports, changed ports,
// ports at the last query. Those stay original; tick() keeps the record in
// step with the plugged-in controllers. Opening and reading a controller are
// replaced.
#include "hle/xinput.h"

#include <chrono>
#include <cstdlib>
#include <cstring>

#include "hle/registry.h"
#include "input/input.h"
#include "kernel/objects.h"

using namespace uc2rt;

namespace {

// The gamepad device type (XDEVICE_TYPE_GAMEPAD), reference XBE.
constexpr uint32_t GAMEPAD_TYPE = 0x003947DCu;
constexpr uint32_t HANDLE_BASE = 0x7E5A0000u;  // XInputOpen handles: base + port
constexpr uint32_t ERROR_SUCCESS = 0, ERROR_IO_PENDING = 997, ERROR_DEVICE_NOT_CONNECTED = 1167;

uint32_t g_packet[4] = {};
input::Pad g_last[4];

bool port_of(uint32_t handle, unsigned *port) {
  if ((handle & ~3u) != HANDLE_BASE) return false;
  *port = handle & 3u;
  return true;
}

}  // namespace

namespace uc2rt::hle {

void xinput_tick() {
  static auto next = std::chrono::steady_clock::time_point{};
  const auto now = std::chrono::steady_clock::now();
  if (now < next) return;
  next = now + std::chrono::milliseconds(16);
  const uint32_t cur = input::connected();
  const uint32_t old = M32(GAMEPAD_TYPE);
  if (cur == old) return;
  M32(GAMEPAD_TYPE + 4) |= cur ^ old;  // changed since the game last asked
  M32(GAMEPAD_TYPE) = cur;
  log("input: gamepad ports now 0x%x", cur);
}

}  // namespace uc2rt::hle

// XInputOpen(PXPP_DEVICE_TYPE, DWORD port, DWORD slot, PXINPUT_POLLING_PARAMETERS):
// HANDLE. Reference XBE 0x003959D6, stdcall.
UC2_HLE(XInputOpen) {
  const uint32_t type = hle::arg(c, 0), port = hle::arg(c, 1);
  uint32_t h = 0;
  if (type == GAMEPAD_TYPE && port < 4 && (input::connected() >> port) & 1) h = HANDLE_BASE + port;
  log("input: XInputOpen(type 0x%08x, port %u) -> 0x%08x", type, port, h);
  hle::hle_return(c, h, 16);
}

// XInputClose(HANDLE). Reference XBE 0x00395A2C.
UC2_HLE(XInputClose) { hle::hle_return(c, 0, 4); }

// XInputGetState(HANDLE, PXINPUT_STATE): DWORD. Reference XBE 0x00395A38.
// XINPUT_STATE: dwPacketNumber, then XINPUT_GAMEPAD (18 bytes).
UC2_HLE(XInputGetState) {
  const uint32_t handle = hle::arg(c, 0), state = hle::arg(c, 1);
  unsigned port;
  input::Pad p;
  if (!port_of(handle, &port) || !input::get(port, &p)) {
    hle::hle_return(c, ERROR_DEVICE_NOT_CONNECTED, 8);
    return;
  }
  // UC2_INPUT_LOG: each new state as the game reads it, and the poll rate.
  static const bool trace = std::getenv("UC2_INPUT_LOG") != nullptr;
  static uint32_t polls = 0;
  polls++;
  if (std::memcmp(&p, &g_last[port], sizeof p) != 0) {
    g_packet[port]++;
    g_last[port] = p;
    if (trace)
      log("input: port %u packet %u (poll %u): buttons %04x A %u X %u LT %u RT %u lx %d ly %d rx %d ry %d", port,
          g_packet[port], polls, p.buttons, p.analog[input::A], p.analog[input::X], p.analog[input::LEFT_TRIGGER],
          p.analog[input::RIGHT_TRIGGER], p.lx, p.ly, p.rx, p.ry);
  }
  M32(state) = g_packet[port];
  std::memcpy(uc2_mem + state + 4, &p, sizeof p);
  hle::hle_return(c, ERROR_SUCCESS, 8);
}

// XInputSetState(HANDLE, PXINPUT_FEEDBACK): DWORD. Reference XBE 0x00395AAB.
// XINPUT_FEEDBACK: header (dwStatus, hEvent, 58 reserved bytes), then the
// left and right motor speeds. Completes at once.
UC2_HLE(XInputSetState) {
  const uint32_t handle = hle::arg(c, 0), fb = hle::arg(c, 1);
  unsigned port;
  if (!port_of(handle, &port)) {
    hle::hle_return(c, ERROR_DEVICE_NOT_CONNECTED, 8);
    return;
  }
  input::rumble(port, M16(fb + 0x42), M16(fb + 0x44));
  M32(fb) = ERROR_SUCCESS;
  if (const uint32_t ev_handle = M32(fb + 4)) {
    uint32_t ev = 0;
    kernel::ObKind kind;
    if (kernel::ob_reference_by_handle(ev_handle, 0, &ev, &kind) == 0) {
      if (kind == kernel::ObKind::Event) kernel::set_event(ev);
      kernel::ob_dereference(ev);
    }
  }
  hle::hle_return(c, ERROR_IO_PENDING, 8);
}
