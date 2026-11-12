// The game's own .ini settings the launcher controls (fs/ini_tweaks.cpp).
#pragma once
#include <string>

#include <uc2rt/uc2fs.h>

namespace uc2rt::fs {

// Called before the game opens an existing file on a writable drive: for an
// .ini file, sets the [gore] blood values its sections hold. True if the file
// was changed.
bool apply_ini_tweaks(const std::string &host_path);

// The game copies its stock settings from the disc (D:\System\Default.ini,
// DefUser.ini) at every boot: patched copies go in the disc's override layer
// (<data>/override/System/), and are removed when nothing needs changing.
// A file there that this code did not write is left alone.
void prepare_disc_overrides(Uc2Disc *disc, const std::string &data_dir);

}  // namespace uc2rt::fs
