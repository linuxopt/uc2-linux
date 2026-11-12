# M3 notes: Direct3D in the reference XBE

Facts about the reference disc's XBE (sha1 `1f6e3417…`) that the Direct3D
replacement builds on. Addresses and call counts only; no game code.

## Decision (2026-11-11, revised)

First choice was to replace Direct3D at the API level. Replacing
`CreateDevice` left Direct3D's internal state uninitialised (crash in
0x383a80), so the user switched to the hybrid: Direct3D's own code runs
unchanged; the runtime models the hardware it talks to (GPU interrupts,
PFIFO/PGRAPH registers, the push buffer) and translates the NV2A commands to
Vulkan. A few hot functions may still be HLE-hooked later for speed.

## Renderer (runtime/src/gpu)

- `pfifo.cpp`: push-buffer front-end (jumps, calls, NOP traps that stall
  until Direct3D's interrupt handler resumes PGRAPH); subchannel 0 is Kelvin.
- `kelvin.cpp`: last value of every method, vertex-program and constant
  memory, draw assembly. `SET_VIEWPORT_SCALE`/`OFFSET` (0x0af0/0x0a20) are
  transform constants 58/59, read by Direct3D's screen-space epilogue.
- `vsh.cpp`: vertex microcode to GLSL; the epilogue's screen-space position
  is turned back into clip space.
- `psh.cpp`: texture stages, register combiners, final combiner, alpha test.
- `texture.cpp`: unswizzle and format conversion; DXT stays BC1-3.
- `vk_render.cpp`: render targets per surface address, pipelines, textures,
  presents the surface bound at FLIP_STALL.
- A menu frame: ~44 draws, mostly 16-bit indexed, vertex programs only (no
  fixed-function), 4 texture stages, 2 clears.
- Diagnostics: `UC2_DUMP_FRAMES=n,...` (+ `UC2_DUMP_DIR`) writes frames as
  PPM; `UC2_GPU_HIST=1` method histograms; `UC2_GPU_DUMP_VSH=1`,
  `UC2_GPU_DUMP_DRAW=1`, `UC2_GPU_FLAT/RAW/FULLSCREEN=1` isolate stages.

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

## Texture stage modes (pixel shaders)

Survey of a CTF-Aqueduct match with `UC2_GPU_PSH_LOG=1`: of about 50 pixel
shaders, most use 2D projective lookups (mode 1). The game also uses these
modes:
- clip plane (5);
- dot product (17), followed by dot product into (s, t) (9);
- dependent green/blue read (16).

All of these are implemented, with `SET_DOT_RGBMAPPING` for the dot-product
inputs, the stage inputs from `SET_SHADER_OTHER_STAGE_INPUT` (stage 2: bit 16;
stage 3: bits 20–21), and the per-coordinate compares of
`SET_SHADER_CLIP_PLANE_MODE`. Dependent read alpha/red (15) is implemented
too.

The modes the match doesn't use (the menus don't use them either) are
implemented too, and checked by the GPU tests only:
- **Bump env (6, 7).** An earlier texel's (du, dv), in blue and green, goes
  through the stage's 2×2 matrix (`SET_TEXTURE_SET_BUMP_ENV_MAT`, texture
  block +0x28) and offsets the lookup. Mode 7 also scales the result by the
  texel's luminance (red) × scale + offset (+0x38, +0x3c).
- **Dot ZW (10).** The previous stage's dot over this stage's dot replaces the
  fragment depth, in depth-buffer units divided by the buffer's largest value.
- **Reflection and dot STR (11–14, 18).** The three dots of stages 1–3 make a
  normal:
  - diffuse (11) looks it up in a cube map, and computes stage 3's dot early;
  - specular (12) reflects the eye vector (the w of stages 1–3) about it;
  - mode 18 reflects the constant `SET_EYE_VECTOR` (0x181c) instead;
  - 13 and 14 use the dots as a 3D coordinate or a cube-map direction.

Two cases are still approximate:
- BRDF (8) is a plain 2D lookup.
- HILO dot mappings are treated as 2x−1.

**Signed channels.** `SET_TEXTURE_FILTER` bits 28–31 (A, R, G, B) mark
channels as signed. Those are uploaded with 0x80 added, so filtering between
negative and positive texels stays right, and the shader takes the bias off
after each lookup. A rendered surface used as a texture isn't biased, so its
flags are ignored. Bump maps that aren't marked signed are read as two's
complement bytes. The bump formats V8U8 (0x28, linear 0x17) and L6V5U5 (0x27)
decode with U in blue, V in green and luminance in red. No texture in the menus
or the match is marked signed.

`UC2_GPU_MARK_MODES=9,16,...` tints the draws that use those modes magenta,
to find what a mode is used for.

## Visibility tests

`GET_REPORT` pixel counts come from Vulkan occlusion queries. Each draw made
while `SET_ZPASS_PIXEL_COUNT_ENABLE` is on gets a query, and
`CLEAR_REPORT_VALUE` (type 1) starts a new count.
- A report is written at once as 0x4000 ("visible") with status done.
- The frame's real counts are written at its flip, once its fence signals,
  before the game starts the next frame (that's when it reads them). Counts
  are divided by the square of the internal scale.
- The game uses the results to cull objects, and it gives its test slots to
  different objects from frame to frame. Answering a test with an earlier
  count at the same address handed it another object's result, so
  characters, statues and banners blinked in and out every other frame (about
  50,000 changed pixels per frame in a 60-frame capture, against about 1,000
  with the tests answered correctly).
- A test never waits on the host GPU. The game polls reports in loops, and
  waiting there would deadlock, since nothing is submitted while it polls.
  A read in the same frame as its test sees "visible".
- Without precise occlusion queries, any passing draw counts as 0x4000.

In a CTF-Aqueduct match about 70% of the tests come back hidden: glows and
lights behind walls. The frame log reports totals every 600 frames.

## Frame pacing

`FLIP_STALL` makes the console's GPU wait for the display to take the frame,
which holds the game to the refresh rate. Run straight through, the game
flipped about 80 times a second, and the 60 Hz window showed an uneven
subset (judder). The kick-off that runs into `FLIP_STALL` now waits, after
the command lock is released and without the CPU token, for the frame's slot
under the Display tab's frame-rate limit (`[display] fps_limit`, default 60;
0 is unlimited). Measured: flips 16.67 ms apart on average. The VSync option
picks the present mode (on = FIFO, mailbox, off = immediate).

`UC2_DUMP_RUN=s,n` captures n consecutive frames from s seconds without
stalling (GPU copies, written out at the end): the tool for finding what
blinks between frames. `UC2_DUMP_TIMES` waits for each frame and so lets the
game's clock run on between dumps.
