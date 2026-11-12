// [gore] blood (settings.toml): the game's own config values for blood, set
// in its .ini files as it opens them (they live on the writable Z: and U:
// drives, so the game keeps what it reads):
// - [Engine.GameInfo] full gore (bLowGore, bVeryLowGore off, GoreLevel 0);
// - [UCGameplay.UCPlayerController] the on-screen blood: how long a splatter
//   stays (ScreenBloodTime, stock 0.2 s) and how soon the next can come
//   (NextScreenBloodTime, stock 1.0 s);
// - [Engine.LevelInfo] DecalStayScale: how long decals (blood on walls and
//   floors) stay, as a multiple of the stock time.
// "normal" writes the stock values back. A key is only set in a file that
// already has its section, so unrelated .ini files are left alone.
#include "fs/ini_tweaks.h"

#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "gpu/gfx_settings.h"
#include "log.h"

namespace uc2rt::fs {
namespace {

struct Tweak {
  const char *section, *key;
  std::string value;
};

std::vector<Tweak> tweaks_for(const std::string &level) {
  const bool more = level == "more", max = level == "max";
  std::vector<Tweak> t = {
      {"[Engine.GameInfo]", "bLowGore", "False"},
      {"[Engine.GameInfo]", "bVeryLowGore", "False"},
      {"[Engine.GameInfo]", "GoreLevel", "0"},
      {"[UCGameplay.UCPlayerController]", "bScreenBlood_1p", "True"},
      {"[UCGameplay.UCPlayerController]", "bScreenBlood_3p", "True"},
      {"[UCGameplay.UCPlayerController]", "ScreenBloodTime", max ? "0.9" : more ? "0.5" : "0.2"},
      {"[UCGameplay.UCPlayerController]", "NextScreenBloodTime", max ? "0.25" : more ? "0.5" : "1.0"},
      {"[Engine.LevelInfo]", "DecalStayScale", max ? "10.0" : more ? "4.0" : "1.0"},
  };
  // [graphics] model_detail: the textures' full resolution for characters,
  // weapons and the world, and no detail dropped when the frame rate dips.
  const bool full = gpu::gfx_settings().model_detail == "max";
  for (const char *k : {"TextureDetailTerrain", "TextureDetailWeaponSkin", "TextureDetailPlayerSkin",
                        "TextureDetailWorld", "TextureDetailRenderMap"})
    t.push_back({"[XboxDrv.XboxClient]", k, full ? "UltraHigh" : "Normal"});
  t.push_back({"[XboxDrv.XboxClient]", "TextureDetailInterface", full ? "UltraHigh" : "High"});
  t.push_back({"[XboxDrv.XboxClient]", "MinDesiredFrameRate", full ? "0.000000" : "30.000000"});
  return t;
}

bool iequals_prefix(const std::string &line, const std::string &key) {
  if (line.size() <= key.size() || line[key.size()] != '=') return false;
  for (size_t i = 0; i < key.size(); i++)
    if (std::tolower(static_cast<unsigned char>(line[i])) != std::tolower(static_cast<unsigned char>(key[i])))
      return false;
  return true;
}

std::string trim_cr(std::string s) {
  if (!s.empty() && s.back() == '\r') s.pop_back();
  return s;
}

}  // namespace

// The text with the tweaks for `level` applied; *changed says if any applied.
static std::string tweak_text(const std::string &text, const std::string &level, bool *changed_out) {
  const bool crlf = text.find("\r\n") != std::string::npos;
  std::vector<std::string> lines;
  {
    std::istringstream is(text);
    for (std::string l; std::getline(is, l);) lines.push_back(trim_cr(l));
  }

  bool changed = false;
  for (const Tweak &t : tweaks_for(level)) {
    // Find the section; skip files without it.
    size_t sec = lines.size();
    for (size_t i = 0; i < lines.size(); i++)
      if (lines[i] == t.section) {
        sec = i;
        break;
      }
    if (sec == lines.size()) continue;
    size_t end = sec + 1;
    while (end < lines.size() && !(lines[end].size() && lines[end][0] == '[')) end++;
    const std::string want = std::string(t.key) + "=" + t.value;
    bool found = false;
    for (size_t i = sec + 1; i < end; i++)
      if (iequals_prefix(lines[i], t.key)) {
        found = true;
        if (lines[i] != want) {
          lines[i] = want;
          changed = true;
        }
      }
    if (!found) {
      // After the section's last key (before its trailing blank lines).
      size_t at = end;
      while (at > sec + 1 && lines[at - 1].empty()) at--;
      lines.insert(lines.begin() + long(at), want);
      changed = true;
    }
  }
  *changed_out = changed;
  if (!changed) return text;
  const std::string nl = crlf ? "\r\n" : "\n";
  std::string out;
  for (const std::string &l : lines) out += l + nl;
  return out;
}

static bool valid_level(const std::string &level) { return level == "normal" || level == "more" || level == "max"; }

static bool write_atomic(const std::string &path, const std::string &out) {
  const std::string tmp = path + ".uc2tmp";
  {
    std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
    if (!o.write(out.data(), std::streamsize(out.size()))) return false;
  }
  if (std::rename(tmp.c_str(), path.c_str()) != 0) {
    std::remove(tmp.c_str());
    return false;
  }
  return true;
}

bool apply_ini_tweaks(const std::string &host_path) {
  if (host_path.size() < 4) return false;
  std::string ext = host_path.substr(host_path.size() - 4);
  for (char &c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
  if (ext != ".ini") return false;
  const std::string &level = gpu::gfx_settings().blood;
  if (!valid_level(level)) return false;
  std::ifstream in(host_path, std::ios::binary);
  if (!in) return false;
  std::stringstream ss;
  ss << in.rdbuf();
  in.close();
  bool changed = false;
  const std::string out = tweak_text(ss.str(), level, &changed);
  if (!changed || !write_atomic(host_path, out)) return false;
  log("fs: settings (blood %s, model detail %s) set in %s", level.c_str(), gpu::gfx_settings().model_detail.c_str(), host_path.c_str());
  return true;
}

void prepare_disc_overrides(Uc2Disc *disc, const std::string &data_dir) {
  if (!disc) return;
  const std::string &level = gpu::gfx_settings().blood;
  static const char *const kMark = "; uc2-native: the disc's file with the [gore] blood setting applied\r\n";
  for (const char *rel : {"System/Default.ini", "System/DefUser.ini"}) {
    const std::string host = data_dir + "/override/" + rel;
    // Only ever replace or remove a copy this code made.
    std::string existing;
    {
      std::ifstream in(host, std::ios::binary);
      if (in) {
        std::stringstream ss;
        ss << in.rdbuf();
        existing = ss.str();
        if (existing.rfind(kMark, 0) != 0) continue;  // the user's own override
      }
    }
    Uc2FsStat st{};
    if (uc2fs_stat(disc, rel, &st) != 0 || st.is_dir) continue;
    std::string text(st.size, '\0');
    if (uc2fs_read(disc, rel, 0, text.data(), st.size) != int64_t(st.size)) continue;
    bool changed = false;
    const std::string out = valid_level(level) ? tweak_text(text, level, &changed) : text;
    if (!changed) {  // nothing to change: the disc's file as it is
      if (!existing.empty()) std::remove(host.c_str());
      continue;
    }
    const std::string want = kMark + out;
    if (want == existing) continue;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(host).parent_path(), ec);
    if (write_atomic(host, want)) log("fs: settings (blood %s, model detail %s): override of D:/%s written", level.c_str(), gpu::gfx_settings().model_detail.c_str(), rel);
  }
}

}  // namespace uc2rt::fs
