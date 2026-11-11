// NT object-path handling for the file system (Task 6).
#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace uc2rt::fs {

// Splits an NT path on '\' and '/', resolves "." and ".." (never above the
// first component), and strips trailing spaces and dots from each component,
// as the Xbox kernel's name parser does. Empty components are dropped.
std::vector<std::string> split(std::string_view path);

// "\" + components joined with "\" ("\" for an empty path). Case preserved.
std::string join(const std::vector<std::string> &parts);

// split() + join(): the canonical spelling of an NT path.
std::string normalize(std::string_view path);

// ASCII case folding, for lookups only (names keep their case).
std::string fold(std::string_view s);
bool iequals(std::string_view a, std::string_view b);

// Win32-style wildcard match ('*', '?'), case-insensitive. "*.*" matches
// every name, as on the Xbox.
bool wildcard_match(std::string_view pattern, std::string_view name);

}  // namespace uc2rt::fs
