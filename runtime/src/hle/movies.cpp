// Intro movies (interim, until DirectSound is replaced in M5).
//
// The XMV player paces video by the DirectSound stream it plays the
// soundtrack through; with the sound hardware only stubbed, that stream never
// advances and the player never produces a frame, so the boot sequence would
// wait in its movie loop forever. The loop is replaced by "the movie ended":
// its caller then closes the movie and carries on to the menus.
#include "hle/registry.h"

namespace {
bool g_logged = false;
}

// Reference XBE 0x0002EE50: thiscall (ECX = movie screen), no stack
// arguments, returns 0 after the movie ends or is skipped.
UC2_HLE(SkipMovie) {
  if (!g_logged) {
    g_logged = true;
    uc2rt::log("hle: intro movie skipped (needs the DirectSound replacement to play)");
  }
  uc2rt::hle::hle_return(c, 0, 0);
}
