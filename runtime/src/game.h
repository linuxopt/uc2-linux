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
  const uint32_t *eh_continuations = nullptr;  // sorted, eh_continuation_count of them
  uint32_t eh_continuation_count = 0;
  uint32_t abi = 0;  // uc2_game_abi_version, equal to UC2RT_ABI_VERSION once game_open succeeds
};

// dlopens `path` (RTLD_NOW), resolves uc2_func_table / uc2_func_count and checks
// uc2_game_abi_version against the runtime's UC2RT_ABI_VERSION.
// Returns false with a message in `err`.
UC2RT_API bool game_open(const std::string &path, GameLib &out, std::string &err);

// One-line description of the disc's default.xbe ("xbe: base=0x... entry=..."),
// via the Rust disc reader. Returns false with a message in `err`.
UC2RT_API bool describe_disc(const std::string &iso_path, std::string &line, std::string &err);

}  // namespace uc2rt
