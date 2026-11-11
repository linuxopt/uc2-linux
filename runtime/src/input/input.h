// Controllers, keyboard and mouse as Xbox gamepads (M4).
//
// The window's thread feeds SDL events in (pump); guest threads read each
// port's state as an XINPUT_GAMEPAD (get). Player 1 is the keyboard and mouse
// or the first controller, as the launcher's Controls tab chooses
// ([controls] player1_device); further controllers take the next ports.
#pragma once
#include <cstdint>

#include "log.h"

union SDL_Event;

namespace uc2rt::input {

// XINPUT_GAMEPAD, as the game reads it.
#pragma pack(push, 1)
struct Pad {
  uint16_t buttons = 0;      // XINPUT_GAMEPAD_DPAD_UP ... RIGHT_THUMB
  uint8_t analog[8] = {};    // A, B, X, Y, black, white, left trigger, right trigger
  int16_t lx = 0, ly = 0, rx = 0, ry = 0;
};
#pragma pack(pop)
static_assert(sizeof(Pad) == 18);

enum Button : uint16_t {
  DPAD_UP = 0x01, DPAD_DOWN = 0x02, DPAD_LEFT = 0x04, DPAD_RIGHT = 0x08,
  START = 0x10, BACK = 0x20, LEFT_THUMB = 0x40, RIGHT_THUMB = 0x80,
};
enum Analog { A, B, X, Y, BLACK, WHITE, LEFT_TRIGGER, RIGHT_TRIGGER };

// Settings from the launcher (settings.toml) and the gamepad subsystem.
// Call on the window's thread after display::init.
UC2RT_API void init();

// One SDL event, on the window's thread; also refreshes the snapshot.
UC2RT_API void pump(const SDL_Event &e);
// Refreshes the controller snapshot (call regularly on the window's thread).
UC2RT_API void refresh();

// Ports with a player (bit n = port n).
UC2RT_API uint32_t connected();
// The state of `port` now; false when nothing is connected there. Each call
// consumes the mouse movement since the last call for that port.
UC2RT_API bool get(unsigned port, Pad *out);
// Rumble (0-65535 each motor).
UC2RT_API void rumble(unsigned port, uint16_t left, uint16_t right);

// Keyboard and mouse binding names (launcher format) for tests.
struct Binding {
  enum Kind { None, Key, MouseButton, WheelUp, WheelDown } kind = None;
  int code = 0;  // SDL scancode or mouse button
};
UC2RT_API Binding parse_binding(const char *name);

}  // namespace uc2rt::input
