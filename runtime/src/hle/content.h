// The 2005 Bonus Pack: content the game ships on its disc but shows only
// once Xbox Live has "downloaded" it.
#pragma once
#include <cstdint>
#include <string>

namespace uc2rt::hle {

// UBaseGUIController::HasContent's content types (Engine.u CONTENT_*).
enum ContentType : uint32_t { CONTENT_Skin = 0, CONTENT_Map = 1, CONTENT_Mutator = 2 };

// Whether content `name` of `type` is available. Every skin and map is: the
// Bonus Pack's alternate characters and its four maps (DM-EvilHands, DM-Sever,
// CTF-Monoxide, OD-Ascension) are on the disc. A mutator is available when
// its class is in a package the game ships (Engine or UCMutators) or names no
// package; a mutator from any other package would have come with a download
// and is not here. An empty name never is, nor an unknown type.
bool has_content(uint32_t type, const std::string &name);

}  // namespace uc2rt::hle
