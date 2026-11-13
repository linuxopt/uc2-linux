# M5 anti-aliasing: SMAA 1x

The Graphics tab's "Anti-aliasing" (`[graphics] aa`, `UC2_AA`): off, fxaa,
smaa (the default). MSAA is not available yet, so msaa2/4/8 use SMAA.
It runs in gpu/scaler.cpp as compute passes at the game's resolution, before
the upscaler and sharpening.

## The passes

SMAA 1x follows Jimenez et al., "SMAA: Enhanced Subpixel Morphological
Antialiasing" (2012), without diagonal patterns or temporal/multisample
modes. It uses three passes and two rgba8 images of the frame's size:

1. `smaa_edges`: r and g mark an edge on the pixel's left and top. An edge
   is a luma step of at least 0.08 that is at least half of the strongest
   step around it (local contrast adaptation). The weaker side of a strong
   edge is left alone.
2. `smaa_weights`: each edge's line is followed both ways, texel by texel,
   up to 32 pixels, until it stops or meets a crossing edge.
   - A crossing edge on one side of an end makes a step there.
   - MLAA's reconstruction joins the steps' midpoints to the line's middle
     (L, Z and U shapes).
   - The area it cuts off each pixel is that pixel's blend weight: x/y for
     the top edge (this pixel / the one above), z/w for the left edge.
   - The reference implementation looks these areas up in its precomputed
     AreaTex and searches with SearchTex. Here the areas are computed
     directly from the same geometry, so no data files are needed.
3. `smaa_blend`: each pixel mixes with its neighbours across its edges by
   the weights, in linear light. It uses the stronger direction only, as
   SMAA does. This pass reads the frame and the weights; binding 2 of the
   passes' descriptor set is its second input.

## Checks

- A CPU copy of the three passes was run on synthetic half-planes (16×16
  supersampled reference). Mean error against the true coverage dropped by:
  - 95% at 5°;
  - 82% at 15°;
  - 62% at 30° and 60°;
  - 86% at 80°;
  - 24–44% at 40–50° (no diagonal patterns).
- `test_gpu` compiles the three shaders.
- `UC2_SMAA_SPLIT=1` leaves the left half of the screen unprocessed, so the
  same frame shows the image without SMAA (left) and with it (right).
