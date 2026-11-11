#include "config.h"

#include <cstdlib>

namespace uc2rt {
namespace {
std::string default_data_dir() {
  const char *xdg = std::getenv("XDG_DATA_HOME");
  if (xdg && *xdg) return std::string(xdg) + "/uc2-native";
  const char *home = std::getenv("HOME");
  return std::string(home && *home ? home : ".") + "/.local/share/uc2-native";
}
}  // namespace

Config &config() {
  static Config c = [] {
    Config x;
    x.data_dir = default_data_dir();
    return x;
  }();
  return c;
}

}  // namespace uc2rt
