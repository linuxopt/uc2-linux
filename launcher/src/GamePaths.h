#pragma once
#include <QString>

// Where the launcher's pieces are, each overridable by an environment variable
// (the defaults are the AppImage layout: usr/bin, usr/lib, usr/include).
//   runtime        UC2_RUN          else uc2-run next to the launcher
//   recompiler     UC2_XRECOMP      else xrecomp next to the launcher
//   headers        UC2_INCLUDE      else ../include from the launcher
//   runtime lib    UC2_RUNTIME_LIB  else ../lib/libuc2rt.so from the launcher
//   C toolchain    UC2_TOOLCHAIN    else ../lib/uc2-toolchain from the launcher
//                  (clang + lld and a minimal sysroot; the AppImage only)
//   data folder    UC2_DATA_DIR     else $XDG_DATA_HOME/uc2-native
//   game library   UC2_GAME_LIB     else <data folder>/game/uc2_game.so
//   log            UC2_RUN_LOG      else <data folder>/logs/last-run.log
// The runtime records entry points it had to discover while playing in
// <data folder>/build/hints.txt; the next build of the game uses them.
struct GamePaths {
    QString runtime, xrecomp, includeDir, runtimeLib, toolchainDir;
    QString dataDir, gameDir, gameLib, logPath, hints;
    bool gameLibOverridden = false;  // UC2_GAME_LIB: built elsewhere, not by the launcher

    static GamePaths resolve();
};
