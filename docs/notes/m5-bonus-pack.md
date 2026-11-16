# The Bonus Pack, unlocked

The Bonus Pack (Xbox Live, August 2005) added four maps (DM-EvilHands,
DM-Sever, CTF-Monoxide, OD-Ascension) and ten alternate characters. The
download was only a key: every map file, texture, sound bank, arena video,
portrait and localization string is already on the retail disc. Xbox Live
no longer exists, so the runtime unlocks it.

## How the game gates it

- At boot the game scans `T:\$C\<offer id>\` (the title-data drive's
  content folders) for downloads, reads each `contentmeta.xbx`, merges the
  pack's map lists, game types and localization into `Z:`, and keeps a list
  of content names (a singleton at `0x461890`, array at `+0x18`, lookup at
  `0x6fc50`).
- Script asks the native `UBaseGUIController::HasContent(type, name)`
  (`execHasContent` at `0xcf790`, body at `0xcf810`; types `CONTENT_Skin` 0,
  `CONTENT_Map` 1, `CONTENT_Mutator` 2 from Engine.u):
  - skins: always the download list (every alternate character);
  - maps: true, except DM-EvilHands, CTF-Monoxide, DM-Sever and
    OD-Ascension, which need the download list;
  - mutators: true for no package or Engine/UCMutators, else the list.
- The same body is called natively when joining an online match (its map
  at `0x25c556`, its mutators at `0x25c5d2`).
- A separate check (`0x25bb10`, from `0x25df8d`) asks the list directly to
  set a matchmaking attribute ("uses downloaded content"); it is left alone.

## What the runtime does

The profile replaces the body at `0xcf810` (`hle = "HasContent"`,
runtime/src/hle/content.cpp): skins and maps are available, mutators keep
the original package rule (a mutator from any other package would have come
with a download that does not exist), empty names and unknown types are not.
The name is the FString in ESI, the type the one stack argument (cdecl);
ESI is preserved. Each distinct question is logged once
(`hle: HasContent(map, "CTF-Monoxide") -> yes`).

Everyone runs the same rule, so online matches on the bonus maps work
between players of this port.
