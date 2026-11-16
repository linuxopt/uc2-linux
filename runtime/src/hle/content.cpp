// Downloadable content: the Bonus Pack unlocked.
//
// On the console the Bonus Pack (August 2005) was a small Xbox Live download
// that unlocked content already on the disc: four maps and ten alternate
// characters. The game scans T:\$C\<offer>\ for downloads into a list of
// content names, and its native UBaseGUIController::HasContent asks that
// list about every alternate character skin and about the four bonus maps.
// Xbox Live is gone, so the runtime answers HasContent itself.
#include "hle/content.h"

#include <set>
#include <mutex>
#include <strings.h>
#include <utility>

#include "hle/registry.h"

namespace uc2rt::hle {

bool has_content(uint32_t type, const std::string &name) {
  if (name.empty()) return false;
  switch (type) {
    case CONTENT_Skin:
    case CONTENT_Map:
      return true;
    case CONTENT_Mutator: {
      const size_t dot = name.find('.');
      if (dot == std::string::npos) return true;
      const std::string package = name.substr(0, dot);
      return strcasecmp(package.c_str(), "Engine") == 0 || strcasecmp(package.c_str(), "UCMutators") == 0;
    }
    default:
      return false;
  }
}

namespace {

// An FString at guest address `fs`: { char *data; int num (with the NUL); int max }.
std::string guest_fstring(uint32_t fs) {
  const uint32_t data = M32(fs);
  const int32_t num = int32_t(M32(fs + 4));
  std::string s;
  if (!data || num <= 1) return s;
  for (int32_t i = 0; i < num - 1 && i < 256; i++) {
    const char ch = char(uc2_mem[data + uint32_t(i)]);
    if (!ch) break;
    s += ch;
  }
  return s;
}

}  // namespace

}  // namespace uc2rt::hle

using namespace uc2rt;

// The body of UBaseGUIController::HasContent. Reference XBE 0x000CF810:
// the content name is an FString* in ESI, the content type the one stack
// argument (the caller pops it), the answer in EAX; ESI is preserved.
UC2_HLE(HasContent) {
  const uint32_t type = hle::arg(c, 0);
  const std::string name = hle::guest_fstring(c.r[ESI]);
  const bool yes = hle::has_content(type, name);
  // Each distinct question once in the log.
  static std::mutex mu;
  static std::set<std::pair<uint32_t, std::string>> asked;
  {
    std::lock_guard<std::mutex> lk(mu);
    if (asked.size() < 256 && asked.insert({type, name}).second)
      log("hle: HasContent(%s, \"%s\") -> %s", type == 0 ? "skin" : type == 1 ? "map" : type == 2 ? "mutator" : "?",
          name.c_str(), yes ? "yes" : "no");
  }
  hle::hle_return(c, yes ? 1 : 0, 0);
}
