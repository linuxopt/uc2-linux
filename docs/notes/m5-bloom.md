# M5 bloom

The Graphics tab's "Bloom" settings:
- `[graphics] bloom` (on by default), or `UC2_BLOOM=0/1`.
- `bloom_strength`, 0–200%, or `UC2_BLOOM_STRENGTH`.
- The threshold is 0.6 linear brightness; `UC2_BLOOM_THRESHOLD` (0–100)
  overrides it.

The code is in gpu/bloom.cpp. It runs at the same point in the frame as
ambient occlusion (see m5-ambient-occlusion.md): after the 3D scene,
where the game's own glow pass starts, and after the occlusion. So:
- shaded corners don't glow;
- the game's glow and the HUD come after it, and the HUD never glows;
- menus get none.
In a match it ran on every frame.

## The passes

All of these are in linear light (2.2 gamma).
1. **Scene copy.** The scene is copied, because the composite reads it
   while writing the scene.
2. **Bright parts at half size.** Five bilinear taps cover a 4×4 texel
   footprint. Each tap is:
   - thresholded on its brightest channel, with a soft knee of half the
     threshold;
   - weighted by 1 / (1 + luma), Karis' average, so a single bright texel
     doesn't flicker as it moves.
3. **Down five more levels.** Each level uses its centre and four diagonal
   taps one texel out. At 1280×960 the chain runs from 640×480 to 20×15,
   in rgba16f.
4. **Back up.** Each level adds the level below it, spread with an
   eight-tap tent.
5. **Composite.** The sum of all six levels is scaled by
   1.6 × strength / 6 and screen-blended onto the scene: a + b − ab.
   - Highlights roll off towards white instead of clipping.
   - The game's colours are 8-bit with no light above white, so this blend
     is all the tone mapping there is to do. A full HDR tone mapper would
     need HDR lighting the game doesn't have.

## Diagnostics

- `UC2_BLOOM_SHOW=1` shows the glow alone. On Aqueduct it comes only from
  the torches and the characters' emissive markings; the walls and floors
  stay dark.
- `UC2_BLOOM_SPLIT=1` applies it to the right half only.

## Tuning

At 1 / 6 of the level sum the glow averaged under 2% brightness and was
hard to see. At 1.6 / 6 the torches and red markings get a clear soft halo,
and the scene isn't hazed.
