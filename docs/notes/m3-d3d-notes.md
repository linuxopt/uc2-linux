# M3 notes: Direct3D in the reference XBE

Facts about the reference disc's XBE (sha1 `1f6e3417…`) that the Direct3D
replacement builds on. Addresses and call counts only; no game code.

## Decision (2026-11-11)

Replace Direct3D at the API level ("HLE"), with a small decoder for the GPU
commands the game writes itself. Chosen by the user for performance and
smoothness: replaced functions map straight to Vulkan, and the runtime knows
when textures and render targets change instead of re-hashing guest memory.

## The library

- Section `D3D` at 0x37fac0–0x394794, library `D3D8LTCG` 1.0.5849: built with
  link-time code generation, so internal calling conventions are custom
  (register arguments) and some functions are inlined into game code.
- The device: global pointer at 0x393888, set to the static device object
  0x3913e0 by `Direct3D_CreateDevice` (0x381210).
- Push-buffer make-space routine: 0x386ca0 (called when `device[0]`, the
  write pointer, reaches `device[4]`, the limit).

## API surface

- 114 D3D functions are called from outside the section (458 call sites); 126
  more are only called inside it. The list is `xrecomp`-reproducible (direct
  calls from outside 0x37fac0–0x394794 into it).
- First call at boot: `CreateDevice` 0x381210 from the engine's render device
  start-up (0x194a0): EAX = behaviour flags (0x40), ECX = &device out pointer
  (0x42f5d8), stack = present parameters (640×480). Device creation then
  programs the NV2A (waits on +0x100410 at 0x386fa0).

## GPU commands written by game code

26 game functions take `device[0]` and write NV2A push-buffer commands
themselves (LTCG inlining), but only 4 method headers appear as constants:
0x030c, 0x1518, 0x17c8, 0x17fc. The decoder must handle these (and any
computed headers found later); everything else goes through the API.

## Other hardware the boot needed (hw/mmio.cpp, interim)

- APU state register 0xFE820010 (DSOUND waits for states ≥ 0x20, ≥ 0x48).
- AC'97 primary-codec-ready bit (0xFEC00130) and channel resets that complete
  on write (control byte bit 1 at 0xFEC00100 + 0x10n + 0x0B).
- MCPX PM I/O port 0x80C0 (written and read back by device creation).
