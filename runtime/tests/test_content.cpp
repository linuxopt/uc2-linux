// The Bonus Pack's content answers (runtime/src/hle/content.cpp).
#include <catch2/catch_test_macros.hpp>

#include "hle/content.h"

using namespace uc2rt::hle;

TEST_CASE("the bonus maps and alternate skins are available") {
  for (const char *m : {"DM-EvilHands", "DM-Sever", "CTF-Monoxide", "OD-Ascension", "DM-Deadbolt"})
    CHECK(has_content(CONTENT_Map, m));
  for (const char *s : {"Apophis", "Calypso", "Garek", "MercAnubis", "NecrisSelket"}) CHECK(has_content(CONTENT_Skin, s));
}

TEST_CASE("mutators from the game's own packages are available, others are not") {
  CHECK(has_content(CONTENT_Mutator, "UCMutators.MutInstaGib"));
  CHECK(has_content(CONTENT_Mutator, "ucmutators.MutInstaGib"));
  CHECK(has_content(CONTENT_Mutator, "Engine.Mutator"));
  CHECK(has_content(CONTENT_Mutator, "NoPackage"));
  CHECK_FALSE(has_content(CONTENT_Mutator, "SomeDownload.MutThing"));
  CHECK_FALSE(has_content(CONTENT_Mutator, "UCMutatorsX.MutThing"));
}

TEST_CASE("empty names and unknown types are never available") {
  CHECK_FALSE(has_content(CONTENT_Map, ""));
  CHECK_FALSE(has_content(CONTENT_Skin, ""));
  CHECK_FALSE(has_content(CONTENT_Mutator, ""));
  CHECK_FALSE(has_content(3, "DM-Sever"));
}
