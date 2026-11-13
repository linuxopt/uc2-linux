// Process-wide runtime configuration. Minimal: Task 3 needs only the data dir
// (for build/hints.txt); later tasks add fields.
#pragma once
#include <cstdint>
#include <string>

#include "log.h"

namespace uc2rt {

struct Config {
  // User data root. Defaults to $XDG_DATA_HOME/uc2-native, else
  // ~/.local/share/uc2-native. main.cpp overrides it from --data-dir; tests
  // set it directly.
  std::string data_dir;
  // Preemption quantum of the CPU token (cpu/token.h), in microseconds.
  uint32_t quantum_us = 2000;
  // --stop-at display-mode: end the run (exit 0) at the guest's first
  // AvSetDisplayMode, the M2 milestone.
  bool stop_at_display_mode = false;
  // --dump-textures: write every texture on the disc to <data>/dump/textures
  // (gpu/texpack.h) and exit.
  bool dump_textures = false;
};

// The single instance; the default data_dir is computed on first use.
UC2RT_API Config &config();

}  // namespace uc2rt
