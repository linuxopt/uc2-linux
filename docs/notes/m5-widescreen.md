# M5 widescreen and boot waits

Ported from the uc2-recomp project (github.com/ClydeyEXE/uc2-recomp, MIT),
whose addresses are this build's: each function and call site was checked in
the lift before hooking it. Runtime: runtime/src/hle/widescreen.cpp; profile
entries `scene_projection`, `canvas_update`, `canvas_flush`,
`xapi_create_file`, `movie_decode_frame`, `xapi_sleep`.

## Widescreen (Hor+)

`[graphics] aspect` (launcher: Aspect ratio): auto (the window's shape), 4:3,
16:9, 16:10, 21:9, 32:9, or stretch. `UC2_ASPECT` overrides it. For a shape A
wider than 4:3 (`display::view_aspect`, clamped to 32:9):
- the game still draws 640x480, and the picture is shown at A;
- the scene's projection (0x1379c0) has M[0][0] scaled by (4/3)/A, so the
  horizontal field of view widens and the vertical one stays; the scene set-up
  inverts the matrix, so culling follows;
- the canvas (0x99350) maps 480 * A canvas pixels onto the picture, so 2D keeps
  its shape; the script is still told 640;
- the canvas flush (0x142960) moves full-width bars' right edge to the new
  edge, centres menus, and spreads the match HUD by thirds (quads that touch
  are one widget);
- full-screen movies (opened from \Movies, decoded within the last 250 ms) are
  shown 4:3.

The profile's new `hook_exit` (xrecomp) runs a handler after the function
returns; entry hooks keep the arguments for it in thread-locals.

## Boot waits

`[game] skip_boot_waits` (default on; `UC2_SKIP_BOOT_WAITS=0` keeps them): the
two Sleeps of the boot code (returning to 0x19ced and 0x19d1c, about 9 s) become
Sleep(0). The menu loads at 1.7 s instead of 11.4 s.

## Hang diagnostics

`kill -USR1 <pid>` logs every blocked guest wait (object, type, state) and every
guest thread with the code addresses on its stack (`waits:` lines). The same
dump runs once by itself when the GPU gets almost no work for 10 s, as in a
hang behind a black screen (seen once: after winning a ladder match, the next
map's load stopped after `Core.int`, before `Avaris.ini`).

## The sniper scope's surround

Zoomed with the sniper rifle, the area around the lens is a full-screen
overlay of panels (left, right, top, bottom, the lens), drawn with the match
HUD. Widened, the right panel was stretched to the new right edge, while the
rest, being one widget wider than 400 pixels, was moved to the middle whole:
the screen's left 1/8 stayed bare and the top and bottom panels lay over the
right one. Panels at least 240 pixels tall that touch a screen edge are now
an overlay: their edge stays on the screen's edge and everything else moves
to the middle, so the side panels stretch and the lens stays centred.
`UC2_CANVAS_LOG=1` logs the big quads of each flush, as the game laid them
out.
