# M5 ambient occlusion (SSAO)

The Graphics tab's "Ambient occlusion" settings:
- `[graphics] ssao` (on by default), or `UC2_SSAO=0/1`.
- `ssao_strength`, 0–200%, or `UC2_SSAO_STRENGTH`.
- The radius is 80 game units; `UC2_SSAO_RADIUS` overrides it.

The code is in gpu/ssao.cpp; the renderer calls it from vk_render.cpp.

## Where it runs

It has to run after the 3D scene and before the HUD. `UC2_GPU_DRAWLOG=n`
logs frame n's draws and clears. A match frame on Aqueduct goes like this:
1. Depth is cleared, then the scene is drawn to the 640×480 surface with a
   less-or-equal depth test (about 70 draws).
2. Offscreen passes run to 256×256 surfaces with no depth buffer
   (reflections).
3. The scene carries on: characters, effects, decals.
4. The game's glow pass shrinks the scene into 160×120 / 80×60 surfaces.
   These still have the scene's depth buffer bound, with an
   always-passing depth test.
5. The HUD is drawn on the full-size surface, also always-passing. The HUD
   does not turn the depth test off, so "no depth test" is not a marker.

So the scene is over at the first draw that meets all of these:
- it goes to another surface but keeps the scene's depth buffer;
- its depth test always passes (or is off);
- it comes after at least 16 draws that tested and wrote depth on a
  full-size surface, counted since that depth buffer was last cleared.

At that point ambient occlusion runs once on the scene. The glow then picks
up the shaded scene, and the HUD is never darkened. Menus have no such
scene and get none. In a match it ran in 600 of every 600 frames, and in
none of the menu frames.

## The passes

- **Depth to position.** The game's projection (0x1379C0, already hooked
  for widescreen in hle/widescreen.cpp) gives the inputs:
  - the half fields of view (1 / M[0][0], 1 / M[1][1]): 80.7° × 55.5°;
  - near and far: 10 and 65536.
  - The depth buffer holds d = (1 − n/z) / (1 − n/f), so
    z = n / (1 − d(1 − n/f)).
  - `UC2_SSAO_SHOW=2` shows this depth in bands every 256 units. The bands
    run smoothly along the floors and walls.
- **Occlusion** (compute, at the scene's resolution).
  - The normal comes from neighbouring depths, each way from the side
    nearer in depth.
  - 12 samples lie on a golden-angle spiral over the disc the radius covers
    on screen, turned per pixel.
  - Each sample adds the cosine of its angle to the normal, minus a 0.1
    bias, at full weight within the radius and fading to none at twice it.
  - Sky and geometry beyond the radius's reach on screen are skipped.
- **Blur and multiply** (full-screen pass).
  - A 5×5 blur takes in only pixels within 2% of the centre's depth.
  - The result is multiplied into the scene's colour; alpha is kept.

## Diagnostics

- `UC2_SSAO_SHOW=1` shows the occlusion alone; `UC2_SSAO_SHOW=2` shows
  the depth.
- `UC2_SSAO_SPLIT=1` applies it to the right half only.

## Lessons

- The scene's size must be taken while the scene is drawn. The glow binds
  the same depth buffer to smaller surfaces, which changes its used size;
  the first try shaded only the top-left quarter.
- A falloff of 1 − v²/R² left real corners only about 20% darker. Full
  weight within the radius, fading by twice it, gives visible contact
  shadows without halos around characters.
