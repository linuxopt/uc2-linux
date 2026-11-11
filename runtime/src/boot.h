// Booting the game (Task 9).
#pragma once
#include <string>

#include "log.h"

namespace uc2rt::boot {

struct Options {
  std::string iso;   // disc image or folder
  std::string game;  // uc2_game.so
};

// Sets up guest memory, the kernel, the disc and the save drives, loads the
// XBE, and runs its entry point on the main guest thread until the game ends.
// Returns the process exit code (the kernel's fatal paths exit directly).
UC2RT_API int run(const Options &o);

// Installs the fault handler: SIGSEGV/SIGBUS/SIGILL/SIGFPE print the faulting
// address and the lifted function, then exit with 74.
UC2RT_API void install_crash_handler();

}  // namespace uc2rt::boot
