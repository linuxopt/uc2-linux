// Controller functions of the game's XAPI (see xinput.cpp).
#pragma once

namespace uc2rt::hle {

// Keeps the gamepad device type's connection record current (hw::tick).
void xinput_tick();

}  // namespace uc2rt::hle
