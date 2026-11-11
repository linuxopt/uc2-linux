// Keyboard and mouse binding names (the launcher's format) and the gamepad
// report layout.
#include <SDL3/SDL.h>

#include <catch2/catch_test_macros.hpp>
#include <cstddef>

#include "input/input.h"

using namespace uc2rt::input;

TEST_CASE("binding names from the launcher map to SDL inputs") {
  CHECK(parse_binding("W").kind == Binding::Key);
  CHECK(parse_binding("W").code == SDL_SCANCODE_W);
  CHECK(parse_binding("Space").code == SDL_SCANCODE_SPACE);
  CHECK(parse_binding("Left Shift").code == SDL_SCANCODE_LSHIFT);
  CHECK(parse_binding("Escape").code == SDL_SCANCODE_ESCAPE);
  CHECK(parse_binding("1").code == SDL_SCANCODE_1);
  const Binding m = parse_binding("Mouse Left");
  CHECK(m.kind == Binding::MouseButton);
  CHECK(m.code == SDL_BUTTON_LEFT);
  CHECK(parse_binding("Mouse X2").code == SDL_BUTTON_X2);
  CHECK(parse_binding("Wheel Up").kind == Binding::WheelUp);
  CHECK(parse_binding("Wheel Down").kind == Binding::WheelDown);
  CHECK(parse_binding("").kind == Binding::None);
  CHECK(parse_binding("No Such Key").kind == Binding::None);
}

TEST_CASE("Pad is XINPUT_GAMEPAD") {
  CHECK(sizeof(Pad) == 18);
  CHECK(offsetof(Pad, analog) == 2);
  CHECK(offsetof(Pad, lx) == 10);
  CHECK(offsetof(Pad, ry) == 16);
}
