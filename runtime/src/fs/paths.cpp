#include "fs/paths.h"

#include <cctype>

namespace uc2rt::fs {

std::vector<std::string> split(std::string_view path) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i <= path.size()) {
    size_t j = i;
    while (j < path.size() && path[j] != '\\' && path[j] != '/') j++;
    std::string comp(path.substr(i, j - i));
    while (!comp.empty() && (comp.back() == ' ' || comp.back() == '.') && comp != "." && comp != "..")
      comp.pop_back();
    if (comp == "..") {
      if (out.size() > 1) out.pop_back();
    } else if (!comp.empty() && comp != ".") {
      out.push_back(std::move(comp));
    }
    i = j + 1;
  }
  return out;
}

std::string join(const std::vector<std::string> &parts) {
  if (parts.empty()) return "\\";
  std::string s;
  for (const auto &p : parts) {
    s += '\\';
    s += p;
  }
  return s;
}

std::string normalize(std::string_view path) { return join(split(path)); }

std::string fold(std::string_view s) {
  std::string r(s);
  for (char &c : r) c = char(std::tolower(static_cast<unsigned char>(c)));
  return r;
}

bool iequals(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); i++)
    if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
      return false;
  return true;
}

namespace {
bool match(std::string_view p, std::string_view n) {
  size_t pi = 0, ni = 0, star = std::string_view::npos, mark = 0;
  while (ni < n.size()) {
    if (pi < p.size() && (p[pi] == '?' ||
                          std::tolower(static_cast<unsigned char>(p[pi])) ==
                              std::tolower(static_cast<unsigned char>(n[ni])))) {
      pi++;
      ni++;
    } else if (pi < p.size() && p[pi] == '*') {
      star = pi++;
      mark = ni;
    } else if (star != std::string_view::npos) {
      pi = star + 1;
      ni = ++mark;
    } else {
      return false;
    }
  }
  while (pi < p.size() && p[pi] == '*') pi++;
  return pi == p.size();
}
}  // namespace

bool wildcard_match(std::string_view pattern, std::string_view name) {
  if (pattern.empty() || pattern == "*" || pattern == "*.*") return true;
  return match(pattern, name);
}

}  // namespace uc2rt::fs
