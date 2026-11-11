// Process-wide runtime configuration. Minimal: Task 3 needs only the data dir
// (for build/hints.txt); later tasks add fields.
#pragma once
#include <string>

#include "log.h"

namespace uc2rt {

struct Config {
  // User data root. Defaults to $XDG_DATA_HOME/uc2-native, else
  // ~/.local/share/uc2-native. main.cpp overrides it from --data-dir; tests
  // set it directly.
  std::string data_dir;
};

// The single instance; the default data_dir is computed on first use.
UC2RT_API Config &config();

}  // namespace uc2rt
