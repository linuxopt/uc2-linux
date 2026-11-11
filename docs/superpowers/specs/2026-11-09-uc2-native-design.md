# UC2 Native — Design Spec

Date: 2026-11-09
Status: Approved in conversation; awaiting written-spec review

## 1. Goal

A native Linux port of *Unreal Championship 2: The Liandri Conflict* (Xbox) built by
**static recompilation** of the game's executable, distributed as an **AppImage with a
GUI launcher** that other people can use with their own copy of the game.

No Xbox emulator is involved: the game's x86 code is translated to C, compiled to a native
64-bit Linux shared object, and run on a runtime that replaces the Xbox kernel and the
hardware-facing Xbox libraries.

### Success criteria (v1)

- A user downloads the AppImage, selects their own UC2 ISO, and after a one-time local build
  plays the game natively: single-player, ladder, and local split-screen.
- Graphics tab with emulator-grade options (internal resolution, upscalers, AA, AF,
  aspect ratio, texture packs, shader chains) on any Vulkan 1.1 GPU (AMD, NVIDIA, Intel).
- FOV sliders, full keyboard + mouse support with raw 1:1 mouse aim.
- Built-in cheat toggles plus Xbox-format memory codes and a memory search.
- Frame rate selectable up to uncapped, with gameplay timing correct at high refresh rates.

### Non-goals (v1)

- Xbox Live. Live-only features (Live matchmaking, friends, downloadable content) are not
  emulated; Insignia (insignia.live) would need a real console identity and its own acceptance.
  Online play is provided by system link over the internet instead (§7a).
- Temporal upscalers (FSR 2/3, XeSS, DLSS): the original renderer produces no motion vectors.
- Game versions other than the reference disc (rejected cleanly; addable via profiles).
- Non-x86-64 hosts.

## 2. Legal / distribution constraint

The AppImage **ships no game code or game assets** — no recompiled output, no UC2 art, logo,
icon, or audio. Everything game-derived is produced on the user's machine from their own disc:

- recompiled code → `~/.local/share/uc2-native/build/uc2_game.so`
- launcher background and icon → extracted from the user's disc during setup
- before setup, the launcher uses an original design (no UC2 art)

The AppImage's own `.desktop` icon is an original generic icon. Setup installs a local
`.desktop` entry using the disc-extracted icon.

## 3. Reference target

| Item | Value |
|---|---|
| Disc | Redump: *Unreal Championship 2 - The Liandri Conflict (USA, Europe) (En,Fr,De,Es,It)* |
| ISO SHA-1 | `3CA8B220D516AD8023BFB45A456F7CF7309D3474` |
| ISO MD5 | `1C8F12DE037582CC43B10A0AA2056B4B` |
| Executable | `default.xbe`, base `0x10000` |
| Game code | `.text` at `0x11000`, size `0x2b422c` (~2.8 MB) |

XBE sections and how each is handled:

| Section | Contents | Treatment |
|---|---|---|
| `.text` | game + engine + statically linked XAPI/CRT | recompile; XAPI/CRT functions identified and HLE'd where hardware-facing |
| `XMV` | Xbox video decoder | recompile (pure CPU) |
| `D3DX` | D3DX helpers | recompile (pure CPU) |
| `DSOUND` | DirectSound / APU driver | **replace** (HLE audio) |
| `XNET`, `XONLINE`, `XON_RD` | networking / Xbox Live | **stub** |
| `WMADEC` | WMA decoder | recompile (pure CPU) |
| `XACTENG` | XACT audio engine | recompile; its DSOUND calls hit our HLE |
| `XGRPH` | graphics helpers (swizzle etc.) | recompile |
| `D3D` | Direct3D 8 (Xbox) / NV2A driver | **replace** (Vulkan renderer) |
| `XPP` | peripheral / input driver | **replace** (SDL3 input) |
| `DOLBY` | Dolby encoder microcode for the APU's DSP (not x86) | not executed; output is a plain stereo / 5.1 SDL mix |
| `.rdata`, `.data`, `.data1` | data | mapped into guest memory as-is |
| `$$XTIMAGE` | title image | extracted by setup as the game icon |

Findings from the disc that shape the design:

- `System/Engine.u` contains UE2's `CheatManager` and its exec commands
  (`God`, `Ghost`, `Walk`, `SloMo`, `AllAmmo`, `Loaded`, `Summon`, `KillAll`, `SetJumpZ`,
  `ViewClass`) and `ConsoleCommand`.
- Game settings are read from `System/*.ini` (e.g. `Default.ini: FovAngleDegrees=90`,
  `DefUser.ini: LockedFOVShift=10`, `KeyBinds.ini`, `Mutators.ini`).

## 4. Architecture

One repository, `uc2-native/`, four components.

```
            user's ISO
                │
   ┌────────────▼────────────┐        ┌───────────────────────┐
   │ launcher (Qt 6 QML)     │──runs─▶│ xrecomp (Rust)        │
   │ setup / settings / play │        │ XBE → C sources       │
   └────────────┬────────────┘        └──────────┬────────────┘
                │                                │ C
                │                     ┌──────────▼────────────┐
                │                     │ bundled clang + lld   │
                │                     └──────────┬────────────┘
                │ launches                       │ uc2_game.so
   ┌────────────▼────────────────────────────────▼────────────┐
   │ uc2rt runtime (C++20)                                     │
   │ guest memory · kernel HLE · XDVDFS · Vulkan renderer ·    │
   │ SDL3 audio/input · cheats/codes · ImGui overlay           │
   └───────────────────────────────────────────────────────────┘
```

### 4.1 `xrecomp` — static recompiler (Rust)

- **Input:** reads `default.xbe` directly out of a Redump ISO, an XISO, or a folder
  (shared XDVDFS reader crate).
- **XBE parsing:** headers, sections, kernel thunk table (import ordinals), TLS,
  library version table, certificate.
- **Disassembly:** `iced-x86` crate.
- **Function discovery:** entry point, call targets, kernel thunk users, relocation-free
  heuristics (prologue patterns), C++ vtables in `.rdata`, function-pointer tables in `.data`,
  switch jump tables (MSVC patterns), plus a **hints file** of entry points reported by the
  runtime at run time.
- **Library identification:** signature matching of known XDK library functions linked into
  `.text` (XAPI, CRT, D3D inline helpers). Matches are named and, where hardware-facing,
  routed to runtime HLE instead of being recompiled. Signatures are authored in this repo
  (no third-party database is bundled unless its license is compatible).
- **Lifting model:**
  - Guest memory is one reserved 4 GB host region; a guest pointer `p` maps to `base + p`.
  - Each guest thread has a `GuestContext` holding the general registers, EFLAGS (lazily
    computed), x87 stack as host 80-bit `long double` with the guest control word mirrored
    into the host FPU (exact precision and rounding), SSE1 `xmm` registers and MXCSR
    (executed with host SSE), MMX registers, and segment `fs` base (TLS / KPCR).
  - Each guest function becomes a C function `void f_00123456(GuestContext*)`.
  - Direct calls → direct C calls. Indirect calls/jumps → lookup in a sorted
    guest-address → host-function table; misses go to a runtime handler that records the
    address to the hints file and aborts with a clear report.
  - Intra-function control flow → `goto` labels.
- **Output:** C sources sharded (~500 functions per file) for parallel compilation, a
  function table, and a symbol map (guest address → name) used by crash reports and cheats.
- **Game profile** (`profiles/<xbe-sha1>.toml`): names, hook points, HLE overrides,
  cheat addresses, known data structures for the reference version. Unknown XBE → no profile
  → setup refuses with "unsupported version".

### 4.2 `uc2rt` — runtime (C++20)

- **Guest memory:** reserve 4 GB, map XBE sections at their virtual addresses, provide the
  64 MB Xbox RAM layout and a contiguous allocator for `MmAllocateContiguousMemory`.
- **Kernel HLE:** implement the kernel exports UC2 imports — threads (pthreads, one
  `GuestContext` each), events/semaphores/mutants/timers, waits, DPC/APC as needed,
  `KeQueryPerformanceCounter`, file I/O (`NtCreateFile`, `NtReadFile`…), memory management,
  crypto stubs, `XboxHardwareInfo`, and so on. Every unimplemented export is logged by name.
- **Filesystem:** `D:\` served read-only from the ISO through the XDVDFS reader with an
  **override layer** on top (`~/.local/share/uc2-native/override/`), used for `.ini` changes
  and mods. Save/utility drives (`E:\`, `T:\`, `U:\`, `Z:\`) map to directories under
  `~/.local/share/uc2-native/`.
- **Graphics (D3D replacement, Vulkan 1.1):**
  - HLE of the Xbox D3D8 API: device, render states, texture stage states, surfaces,
    textures (swizzled/compressed formats, decoded on upload), vertex/index buffers,
    draw calls, Present.
  - Xbox vertex shader microcode → GLSL → SPIR-V (cached on disk).
  - Register-combiner pixel shading → generated GLSL → SPIR-V (cached).
  - A small NV2A push-buffer interpreter for places that write GPU commands directly.
  - Renders at a scaled internal resolution, then the post-chain (AA, upscaler, sharpen,
    shader chain) onto the swapchain.
- **Audio (DSOUND replacement):** HLE DirectSound buffers and voices (PCM / Xbox ADPCM,
  volume, pitch, 3D positioning as the game uses it), mixed and output with SDL3 audio.
- **Input (XPP/XInput replacement):** SDL3 gamepads, and keyboard + mouse (see §6).
- **Network:** `XNET` / `XONLINE` stubbed so the game sees "no network", behind a single
  interface that a future network layer could implement.
- **Cheats / codes / overlay:** see §7. Overlay is Dear ImGui drawn by the renderer.
- **Crash handling:** signal handler maps the faulting host PC to a guest function via the
  symbol map, writes a report (guest EIP, function name, registers, backtrace, recent log).

### 4.3 `launcher` — GUI (Qt 6 QML, C++)

- Fancy style: dark metallic theme, blurred and animated panels, background art and icon
  extracted from the user's disc (§5). Original fallback art before setup.
- Screens: **First-run setup**, then the main view with tabs **Play**, **Graphics**,
  **Gameplay**, **Controls**, **Cheats**, **Saves**, **About/Logs**.
- Reads GPU capabilities (Vulkan device list, MSAA limits, features) and disables
  unsupported options.
- Writes settings TOML that the runtime reads at start; launches the runtime.

### 4.4 `packaging`

- AppImage containing: launcher, `uc2rt`, `xrecomp`, a trimmed clang + lld + runtime headers
  needed to compile generated C, Qt runtime, SDL3, librashader, original icon.
- Built with `linuxdeploy` (+ Qt plugin) and `appimagetool`; targets an older glibc baseline
  so it runs on common distros.

## 5. First-run setup flow

1. User picks an ISO (Redump or XISO) or an extracted folder.
2. Identify by SHA-1 of `default.xbe` (~1 s). Optional "verify full disc" button hashes the
   whole ISO against the Redump hash.
3. Unsupported version → clear message; stop.
4. Pre-checks: Vulkan 1.1 available, ~2 GB free disk.
5. Extract art: `$$XTIMAGE` title image → icon; menu backdrop textures / a movie frame →
   background. Install a local `.desktop` entry.
6. Run `xrecomp` → bundled clang in parallel on all cores → link `uc2_game.so`.
   Progress bar, log kept.
7. Cache key = hash(XBE) + xrecomp version + runtime ABI version. Any change → automatic
   rebuild on next launch.
8. Self-healing: if the runtime recorded missed entry points in the hints file, the launcher
   rebuilds with them before the next launch.

Error handling: no silent failures. Build failures, unimplemented kernel calls, and crashes
all produce a readable log or report shown in the launcher with "copy report".

## 6. Graphics, FOV, keyboard and mouse

### Graphics tab (vendor-neutral, Vulkan 1.1)

- GPU selection (multi-GPU systems).
- Internal resolution: Native (640×480), 2×–8×, Match display, Custom.
- Aspect ratio: Auto, 4:3, 16:9, 16:10, 21:9, 32:9, Stretch. Widescreen is Hor+ (wider view,
  no stretch/crop); HUD and menus kept in correct proportion.
- Upscaling filter: Nearest, Bilinear, Bicubic, Lanczos, AMD FSR 1, NVIDIA Image Scaling,
  Integer scaling.
- Sharpening: AMD CAS with strength.
- Anti-aliasing: Off, FXAA, SMAA, MSAA 2×/4×/8× (as supported), SSAA via internal resolution.
- Texture filtering: Default, force bilinear/trilinear, anisotropic 2×–16×, mipmap LOD bias.
- Texture dump and hash-matched HD texture replacement packs.
- Post-processing shader chain: RetroArch slang presets via librashader.
- Display: Fullscreen / Borderless / Windowed, output resolution, VSync Off / On / Mailbox.
- Frame rate: 30 / 60 / 120 / 144 / 165 / 240 / Unlimited; FPS + frame-time overlay.
  Default 60 until high rates are proven stable (milestone M8).

### FOV

- Horizontal FOV slider 60°–130° (default = original game for the chosen aspect).
- Separate weapon (viewmodel) FOV slider.
- Third-person melee camera distance slider.
- Per-player FOV in split-screen.
- Implemented via the `.ini` override (`FovAngleDegrees`) plus runtime hooks for the cases
  `.ini` doesn't cover.

### Keyboard and mouse

- Raw mouse via SDL3 relative mode, applied 1:1 to view rotation (not emulated as a stick).
- Sensitivity X/Y, invert Y, separate third-person melee sensitivity, optional smoothing.
- Aim assist and stick acceleration disabled for the mouse player.
- Full rebinding of every action to any key, mouse button, or wheel; PC-style WASD defaults.
- Split-screen: one keyboard + mouse player plus controller players; device per player chosen
  in the launcher.

## 7. Cheats and gameplay options

### Cheat mechanisms

1. **Engine commands first:** call UE2 `CheatManager` exec commands through the engine's
   console-command path; the runtime enables the cheat manager that console builds gate off.
2. **Hooks / memory** for anything without a command, using addresses from the game profile.

Cheats only affect local single-player / split-screen.

### Built-in toggles (launcher Cheats tab + overlay)

God mode, infinite ammo, all weapons, infinite adrenaline, infinite shield, one-hit kills,
high jump (slider), game speed (slider), ghost / no-clip, kill all bots, spawn pickups,
unlock all characters / arenas / ladder / cinematics / extras (profile backed up first).

### Codes

- Paste Xbox-format memory codes (write, conditional, repeat); enable/disable per code;
  saved per profile. Addresses are Xbox addresses, so console / emulator codes work as-is.
- Overlay memory search: exact, changed, unchanged, greater, less; export found codes.

### Gameplay options

- Match defaults: bot count and skill, time / score limits, mutators from `Mutators.ini`,
  game speed.
- Interface: skip intro movies, language (En / Fr / De / Es / It), subtitles, HUD scale,
  crosshair style / colour / size.
- Controller: deadzones, response curve, vibration.
- Saves: `~/.local/share/uc2-native/saves/`, one-click backup / restore.
- All `.ini`-backed options go through the filesystem override layer; the ISO is never modified.

## 7a. Online play (system link over the internet)

Added 2026-11-11 at the user's request.

- The game's own **system link** mode is used. Machines running the port find and join each
  other through a small **self-hostable Python server** (asyncio, Linux) with a lobby list and a
  UDP relay, so players behind NAT can connect without port forwarding.
- The runtime implements the `XNET` system-link path: broadcast and unicast UDP from the
  game's sockets are tunnelled to the server over UDP. The server assigns each player a
  virtual Xbox address and forwards packets between the players of one lobby. Xbox Live
  calls keep reporting "no service".
- Launcher **Online** tab: server address (one is configurable, none is hard-coded), player
  name, a lobby browser, and host / join.
- Cheats and codes are disabled whenever an online session is active, and are never sent
  to the server. Every player in a lobby must have the same game build (the server checks
  the XBE hash and the runtime version).
- **Voice chat:** the runtime emulates an Xbox Communicator headset on the host
  microphone and speakers (SDL3 audio, push-to-talk or open mic); the game's own voice
  data travels inside its system-link packets, so the server needs nothing extra.
- The server ships separately from the AppImage (`server/`, plain Python 3, no game data).
- Milestone: after the game is playable (M4); developed and tested with two local runtimes.

## 8. Frame rate (uncapped)

UE2 ticks on delta-time, so the approach is: run the engine unlocked, then find and fix
code that assumes ~30 fps (melee timing, animation, Karma physics stepping, input sampling,
UI animation). Fixes are runtime hooks recorded in the game profile. Verified with
recorded-input playback at 30 / 60 / 144 / unlimited fps.

## 9. Configuration and file layout

```
~/.config/uc2-native/settings.toml        launcher + runtime settings
~/.config/uc2-native/cheats/<profile>.toml cheat toggles and codes
~/.local/share/uc2-native/build/           generated C, uc2_game.so, build log, hints file
~/.local/share/uc2-native/art/             extracted icon and background
~/.local/share/uc2-native/override/        .ini overrides, mods, texture packs
~/.local/share/uc2-native/saves/           E:\ and other save drives
~/.local/share/uc2-native/cache/           compiled shader cache
~/.local/share/uc2-native/crash/           crash reports
```

The ISO path is stored in settings; the ISO itself is opened read-only.

## 10. Testing

- **Recompiler differential tests:** the host is x86, so original instruction sequences are
  executed natively in a 32-bit test process and compared (registers, flags, memory) with the
  lifted C. Every supported instruction, plus random sequence fuzzing.
- **Unit tests:** XDVDFS reader, XBE parser, texture formats and swizzle (golden images),
  vertex/pixel shader translators, kernel HLE calls, code engine, settings I/O.
- **Game-level tests (local only, gated by `UC2_ISO=/path`):** headless boot to main menu with
  screenshot comparison; recorded-input playback for timing at multiple frame rates.
  No game data is committed or shipped in tests.

## 11. Milestones

| # | Deliverable |
|---|---|
| M0 | Repo, XDVDFS + XBE reader, launcher skeleton, AppImage pipeline |
| M1 | Recompiler lifts every function; output compiles; differential tests pass |
| M2 | Runtime boots: kernel init, threads, file I/O; first frame |
| M3 | Graphics: menus render correctly |
| M4 | Match playable on controller; saves work |
| M5 | Audio and movies |
| M6 | Keyboard + mouse, FOV, Graphics tab and upscalers |
| M7 | Cheats, codes, overlay; online play via the Python server (§7a) |
| M8 | Uncapped frame rate fixes |
| M9 | Release: other-GPU testing, AppImage polish, art-extraction setup |

The first implementation plan covers M0 and M1 in detail. Later milestones get their own
plans, since they depend on what the recompiler reveals about the game's code.

## 12. Risks

- **Scale:** this is a months-long project; M2–M4 are the riskiest (kernel and D3D surface area).
- **Inline GPU command writes** in game code could widen the push-buffer interpreter's scope.
- **Indirect control flow** discovery gaps — mitigated by the hints-file rebuild loop.
- **Host FPU/MXCSR state** is shared between lifted code and runtime C++ code; the runtime
  must save/restore it around HLE calls.
- **High-frame-rate timing** bugs may be numerous; M8 is scheduled after playability.
- **Bundled toolchain size** (~60–80 MB compressed) and first-build time (minutes).
