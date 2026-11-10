// Loading the recompiled game library and reading the disc.
#pragma once
#include <cstdint>
#include <string>

#include "log.h"

namespace uc2rt {

struct GameLib {
  void *handle = nullptr;
  const void *func_table = nullptr;  // const UC2FuncEntry[func_count]
  uint32_t func_count = 0;
};

// dlopens `path` (RTLD_NOW) and resolves uc2_func_table / uc2_func_count.
// Returns false with a message in `err`.
UC2RT_API bool game_open(const std::string &path, GameLib &out, std::string &err);

// One-line description of the disc's default.xbe ("xbe: base=0x... entry=..."),
// via the Rust disc reader. Returns false with a message in `err`.
UC2RT_API bool describe_disc(const std::string &iso_path, std::string &line, std::string &err);

}  // namespace uc2rt
