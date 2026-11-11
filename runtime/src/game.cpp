#include "game.h"

#include <dlfcn.h>

#include <cstdio>
#include <string>

#include <uc2rt/guest.h>
#include <uc2rt/uc2fs.h>

namespace uc2rt {

bool game_open(const std::string &path, GameLib &out, std::string &err) {
  void *h = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!h) {
    err = std::string("cannot load game library: ") + dlerror();
    return false;
  }
  void *table = dlsym(h, "uc2_func_table");
  void *count = dlsym(h, "uc2_func_count");
  if (!table || !count) {
    err = path + " does not define uc2_func_table/uc2_func_count (not a uc2 game library)";
    dlclose(h);
    return false;
  }
  void *abi = dlsym(h, "uc2_game_abi_version");
  if (!abi) {
    err = path + " has no ABI version symbol (uc2_game_abi_version); rebuild with scripts/build-game.sh";
    dlclose(h);
    return false;
  }
  uint32_t game_abi = *static_cast<const uint32_t *>(abi);
  if (game_abi != UC2RT_ABI_VERSION) {
    err = "game library ABI " + std::to_string(game_abi) + " does not match runtime ABI " +
          std::to_string(UC2RT_ABI_VERSION) + "; rebuild with scripts/build-game.sh";
    dlclose(h);
    return false;
  }
  out.abi = game_abi;
  out.handle = h;
  out.func_table = table;
  out.func_count = *static_cast<const uint32_t *>(count);
  void *conts = dlsym(h, "uc2_eh_continuations");
  void *nconts = dlsym(h, "uc2_eh_continuation_count");
  if (!conts || !nconts) {
    err = path + " has no uc2_eh_continuations table; rebuild with scripts/build-game.sh";
    dlclose(h);
    return false;
  }
  out.eh_continuations = static_cast<const uint32_t *>(conts);
  out.eh_continuation_count = *static_cast<const uint32_t *>(nconts);
  return true;
}

bool describe_disc(const std::string &iso_path, std::string &line, std::string &err) {
  char msg[512] = {};
  Uc2Disc *d = uc2fs_open(iso_path.c_str(), msg, sizeof msg);
  if (!d) {
    err = msg;
    return false;
  }
  Uc2Xbe *x = uc2xbe_load(d, msg, sizeof msg);
  if (!x) {
    err = msg;
    uc2fs_close(d);
    return false;
  }
  Uc2XbeInfo i;
  uc2xbe_info(x, &i);
  char buf[256];
  std::snprintf(buf, sizeof buf,
                "xbe: base=0x%x entry=0x%x thunk=0x%x tls=0x%x stack_commit=0x%x "
                "image=0x%x title_id=0x%08x sections=%u imports=%u",
                i.base, i.entry, i.kernel_thunk, i.tls, i.stack_commit, i.image_size, i.title_id,
                i.n_sections, i.n_imports);
  line = buf;
  uc2xbe_free(x);
  uc2fs_close(d);
  return true;
}

}  // namespace uc2rt
