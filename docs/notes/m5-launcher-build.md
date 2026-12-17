# Building the game from the launcher

The AppImage ships no game code: each player's launcher builds it from their
own disc image (launcher/src/GameBuilder.cpp), the same three steps as
scripts/build-game.sh:

1. `xrecomp lift ISO -o <data>/game/gen --check-ret [--hints <data>/build/hints.txt]`
2. compile `gen/shard_*.c` and `gen/functions.c` in parallel (one job per
   CPU) with the flags from `gen/cflags.txt`, `-O2`, and `-I<include>`;
3. link `-shared -Wl,--no-undefined ... -luc2rt -Wl,-rpath,$ORIGIN` into
   `<data>/game/uc2_game.so` (written to a temporary name, then renamed).

The lifted C and the objects are deleted afterwards; `<data>/game/build.log`
keeps the commands and compiler output.

## The compiler

The AppImage does not bundle one. `UC2_CC`, else `clang`, else `gcc` from
PATH; with neither, the Play tab says to install clang or gcc. The lifted
C's flags are clang's; for gcc, `-ffp-model=strict` becomes
`-ffp-contract=off -frounding-math` (the same intent: no contraction, no
value-changing FP optimisation). A gcc 16 build of the whole game, made by
GameBuilder with the AppImage's tools, compiled with no warnings in about
80 s and played a CTF match (Tomb of the Emperors, as Merc Anubis) with no
runtime errors (2026-11-16).

## When the game is built again

`<data>/game/build-stamp` holds a SHA-256 of what the library was built
with: xrecomp, the profiles, the runtime's `uc2rt/guest.h` and the hints
file. The Play tab offers "Build the game" whenever it differs:

- after an update of the AppImage that changes the recompiler, a profile
  (new HLE replacements such as HasContent) or the guest ABI;
- after the runtime recorded a new entry point in hints.txt while playing
  (the launcher re-checks when the game exits).

`UC2_GAME_LIB` (a library built outside the launcher, for development)
turns this off: the launcher then only checks that the file exists.

### After an indirect miss

When the lifted game jumps to code discovery missed, the runtime appends the
address to hints.txt and exits with code 71 (`UC2RT_EXIT_INDIRECT_MISS` in
`runtime/include/uc2rt/exit_codes.h`, which the launcher includes). Instead of
the error box, the launcher (`AutoRebuild`) builds the game again and starts
it again, the build panel saying "The game reached code it hadn't built yet
(0x...). Rebuilding with it and restarting (automatic rebuild N of up to 5)."
It does this only when the exit code is 71, hints.txt gained a line since the
game started, and the build is out of date. It stops, and the usual error
shows, when:

- the hints file didn't change (the address was already in it, or the
  runtime couldn't write it) or the missed address was already rebuilt for in
  this play session;
- 5 automatic rebuilds were already made in this play session (the count
  starts again at the next click on Play). A rebuild is minutes of the
  player's CPU for one address; five covers a handful of stragglers
  and bounds a run that would otherwise keep going unattended;
- a build fails, or the player cancels it (the build's own error shows);
- the game is online (a lobby session): a build takes minutes and the match
  would have gone on without the player.

Any other exit code behaves as before. There is no setting to turn it off: the
alternative is an error box and a manual build, and Cancel stops a rebuild.

## Layout the launcher expects (AppImage)

| what | path | override |
|---|---|---|
| recompiler | usr/bin/xrecomp | UC2_XRECOMP |
| runtime | usr/bin/uc2-run | UC2_RUN |
| runtime library | usr/lib/libuc2rt.so | UC2_RUNTIME_LIB |
| guest header | usr/include/uc2rt/guest.h | UC2_INCLUDE (the directory above uc2rt) |
| profiles | usr/share/uc2-native/profiles | UC2_PROFILES |
