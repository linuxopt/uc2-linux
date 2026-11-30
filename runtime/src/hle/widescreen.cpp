// Widescreen (Hor+) and the boot screens' waits.
//
// The game always draws a 640x480 picture for a 4:3 TV. For a wider shape A
// ([graphics] aspect, display::view_aspect()), the picture is shown at A and
// the game draws into it squeezed by (4/3)/A, so the stretch undoes it:
// - the scene's projection gets a wider horizontal field of view (the
//   vertical one stays), and the game's own frustum and culling follow it;
// - the 2D canvas (HUD, menus) is laid out 480 * A wide, so it keeps its
//   shape; menus are centred, the match HUD's widgets move to their third of
//   the screen, and full-width bars reach the new edges;
// - full-screen movies (from \Movies) are shown 4:3.
//
// The approach, the functions and the HUD rules come from the uc2-recomp
// project (github.com/ClydeyEXE/uc2-recomp, src/recomp_manual.c, MIT); the
// functions were checked against this build's lift (same instructions and
// call sites).
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <string>

#include "gpu/display.h"
#include "gpu/gfx_settings.h"
#include "gpu/ssao.h"
#include "hle/registry.h"
#include "log.h"

using namespace uc2rt;

namespace {

constexpr double kNarrow = 4.0 / 3.0;

bool widened() { return display::view_aspect() > kNarrow + 0.01; }
float canvas_width() { return float(480.0 * display::view_aspect()); }

float &F32(uint32_t va) { return *reinterpret_cast<float *>(&uc2_mem[va]); }

// What an entry hook saw, for the exit hook of the same call (these
// functions do not nest).
thread_local uint32_t tl_proj_out = 0, tl_proj_args = 0, tl_canvas = 0;

}  // namespace

// ---- Field of view ([fov] horizontal) -----------------------------------------
// The game's player view is 90 degrees across at 4:3. Views near that (80-100
// degrees: the player view, and any small widening the game applies to it)
// are scaled to the player's field of view; zoomed views (the sniper scope),
// the menus' 3D scenes (65 degrees) and special wide passes (up to 167
// degrees in a match) are left as the game made them.
namespace {
constexpr float kGameView = 90.0f;  // degrees across at 4:3

void apply_fov(uint32_t m) {
  const float want = gpu::gfx_settings().fov;
  if (want <= 0.0f) return;
  float &m00 = F32(m), &m11 = F32(m + 20);
  if (m00 == 0.0f || m11 == 0.0f) return;
  const float across = 2.0f * std::atan(1.0f / std::fabs(m00)) * 180.0f / float(M_PI);
  if (across < kGameView - 10.0f || across > kGameView + 10.0f) return;
  // 1 / tan(half): scaling the matrix by tan(game half) / tan(wanted half)
  // keeps the view's proportions and any change the game makes to it.
  const float scale = std::tan(kGameView * float(M_PI) / 360.0f) / std::tan(want * float(M_PI) / 360.0f);
  m00 *= scale;
  m11 *= scale;
  static bool said = false;
  if (!said) {
    said = true;
    log("fov: the player view (%.1f degrees across at 4:3) widened to %.1f", double(across), double(want));
  }
}
}  // namespace

// ---- The scene's projection (0x001379C0) ------------------------------------
// (out matrix in eax; stack: half FOV across, half FOV up, 1, aspect, near,
// far). Its only caller, the scene set-up (0x133600), inverts the result, so
// culling follows. M[0][0] = 1 / tan(half FOV across).
UC2_HLE(ProjectionEntry) {
  tl_proj_out = c.r[EAX];
  tl_proj_args = c.r[ESP] + 4;
}

UC2_HLE(ProjectionExit) {
  if (!tl_proj_out) return;
  // Only the 4:3 view: the aspect passed is width over height times the
  // game's pixel shape at 0x467DE4 (0.909). Square render targets keep theirs.
  const float aspect = F32(tl_proj_args + 12), k = F32(0x467DE4u);
  if (k > 0.0f && std::fabs(aspect / k - float(kNarrow)) < 0.01f) {
    apply_fov(tl_proj_out);
    if (widened()) F32(tl_proj_out) *= float(kNarrow / display::view_aspect());
    // The scene's view, for ambient occlusion: M[0][0] and M[1][1] are 1 /
    // tan of the half fields of view; near and far are the last arguments.
    const float m00 = F32(tl_proj_out), m11 = F32(tl_proj_out + 20);
    if (m00 != 0.0f && m11 != 0.0f)
      gpu::ssao::set_projection(1.0f / std::fabs(m00), 1.0f / std::fabs(m11), F32(tl_proj_args + 16),
                                F32(tl_proj_args + 20));
  }
  tl_proj_out = 0;
}

// ---- The canvas's per-frame update (0x00099350, canvas in ecx) --------------
// It copies the viewport's size into ClipX/ClipY and SizeX/SizeY (+0x68/+0x6C,
// ints) and builds the canvas utility's (+0xB4) matrices from ClipX:
// canvas-to-screen at +0x60, screen-to-canvas at +0x20. Widened, a 640x480
// canvas maps 480 * A canvas pixels onto the picture; the script is still told
// 640, since most of the HUD and menus are placed in fixed pixels.
UC2_HLE(CanvasUpdateEntry) { tl_canvas = c.r[ECX]; }

UC2_HLE(CanvasUpdateExit) {
  const uint32_t canvas = tl_canvas;
  tl_canvas = 0;
  if (!canvas || !widened()) return;
  const uint32_t util = M32(canvas + 0xB4);
  if (!util || int32_t(M32(canvas + 0x68)) != 640 || int32_t(M32(canvas + 0x6C)) != 480) return;
  float &c2s_x = F32(util + 0x60), &c2s_tx = F32(util + 0x60 + 48);
  c2s_x = 2.0f / canvas_width();  // x_ndc = x * c2s[0] + c2s[12]
  F32(util + 0x20) = 1.0f / c2s_x;
  F32(util + 0x20 + 48) = -c2s_tx / c2s_x;
}

// ---- The canvas's flush (0x00142960, canvas utility on the stack) -----------
// Batches are 64-byte entries at util+0xC (count at +0x10): +0 the primitive
// type, +0xC the vertices, +0x10 their count. A vertex is x, y, z, colour, u, v
// (floats, canvas pixels), four to a quad. Before the original runs:
// - vertices on the old right edge (x 639-640) move to the new one (full-width
//   bars, fades and tints);
// - a menu (the flush returning to 0x135340, and the HUD's flush while a menu
//   is up, for its pop-ups) moves to the middle whole;
// - the match HUD (0x135302, and 0x9A173 for the crosshair) is spread: quads
//   that touch are one widget, and each moves to the left, middle or right by
//   which third it is in;
// - in every mode, edge bars reach the bottom row (the game stops them at 479).
namespace {

constexpr uint32_t kHudFlushRet = 0x00135302u, kAimFlushRet = 0x0009A173u, kMenuFlushRet = 0x00135340u;
constexpr int kMaxQuads = 4096;
constexpr float kTouch = 2.0f;  // pixels apart that still count as one widget
// A full-screen overlay (the sniper scope's surround: panels around the lens,
// each the screen's full height) is at least this tall. Moving it whole to
// the middle left the screen's left part bare and laid its top and bottom
// over its right panel; instead its edges stay on the screen's edges and the
// rest moves to the middle, so its side panels stretch.
constexpr float kOverlayHeight = 240.0f;

void note_overlay() {
  static bool once = false;
  if (!once) {
    once = true;
    log("widescreen: a full-screen overlay stretched to the edges");
  }
}

struct Quad {
  uint32_t v;  // guest address of its first vertex
  float x0, x1, y0, y1;
  int up;
};

int root(Quad *q, int i) {
  while (q[i].up != i) i = q[i].up = q[q[i].up].up;
  return i;
}

// Moves each widget of the n quads to its third of the widened canvas.
void spread(Quad *q, int n, float extra) {
  static float bx0[kMaxQuads], bx1[kMaxQuads], by0[kMaxQuads], by1[kMaxQuads];
  for (int i = 0; i < n; i++)
    for (int j = i + 1; j < n; j++)
      if (q[i].x0 <= q[j].x1 + kTouch && q[j].x0 <= q[i].x1 + kTouch && q[i].y0 <= q[j].y1 + kTouch &&
          q[j].y0 <= q[i].y1 + kTouch) {
        const int a = root(q, i), b = root(q, j);
        if (a != b) q[a].up = b;
      }
  for (int i = 0; i < n; i++) {
    bx0[i] = by0[i] = 1e9f;
    bx1[i] = by1[i] = -1e9f;
  }
  for (int i = 0; i < n; i++) {
    const int r = root(q, i);
    bx0[r] = std::min(bx0[r], q[i].x0);
    bx1[r] = std::max(bx1[r], q[i].x1);
    by0[r] = std::min(by0[r], q[i].y0);
    by1[r] = std::max(by1[r], q[i].y1);
  }
  for (int i = 0; i < n; i++) {
    const int r = root(q, i);
    if (bx0[r] <= 0.5f && by1[r] - by0[r] >= kOverlayHeight) {
      // Part of a full-screen overlay on the left edge: that edge stays.
      for (int k = 0; k < 4; k++)
        if (F32(q[i].v + k * 24) > 0.5f) F32(q[i].v + k * 24) += extra * 0.5f;
      note_overlay();
      continue;
    }
    const float cx = (bx0[r] + bx1[r]) * 0.5f;
    float dx;
    if (bx1[r] - bx0[r] > 400.0f)
      dx = extra * 0.5f;  // the scoreboard: centred
    else if (by1[r] - by0[r] <= 40.0f && bx1[r] >= 582.0f && bx1[r] <= 600.0f)
      dx = extra;  // a line of text set against the right margin (kill messages)
    else if (by0[r] >= 100.0f && by1[r] <= 420.0f)
      // Between the top and bottom strips: with the crosshair, unless wholly
      // in an outer third.
      dx = bx1[r] <= 640.0f / 3.0f ? 0.0f : bx0[r] >= 1280.0f / 3.0f ? extra : extra * 0.5f;
    else
      dx = cx < 640.0f / 3.0f ? 0.0f : cx > 1280.0f / 3.0f ? extra : extra * 0.5f;
    for (int k = 0; k < 4; k++) F32(q[i].v + k * 24) += dx;
  }
}

int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace

UC2_HLE(CanvasFlush) {
  static Quad quads[kMaxQuads];
  static int64_t menu_ms = -1000;
  const uint32_t ret = M32(c.r[ESP]), util = M32(c.r[ESP] + 4);
  if (!util) return;
  const int32_t n = int32_t(M32(util + 0x10));
  const uint32_t arr = M32(util + 0xC);
  if (n <= 0 || !arr) return;
  const float c2s = F32(util + 0x60);
  const float wide_w = canvas_width();
  // UC2_CANVAS_LOG=1: the big quads (200+ pixels tall) of a flush, as the
  // game laid them out, every 2 s per caller.
  static const bool canvas_log = std::getenv("UC2_CANVAS_LOG") != nullptr;
  if (canvas_log) {
    static int64_t last_ms[4] = {0, 0, 0, 0};
    const int slot = ret == kHudFlushRet ? 0 : ret == kAimFlushRet ? 1 : ret == kMenuFlushRet ? 2 : 3;
    const int64_t now = now_ms();
    if (now - last_ms[slot] > 2000) {
      last_ms[slot] = now;
      for (int32_t e = 0; e < n; e++) {
        const uint32_t en = arr + e * 64, v = M32(en + 0xC);
        const int32_t nv = int32_t(M32(en + 0x10));
        for (int32_t i = 0; v && i + 4 <= nv; i += 4) {
          float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
          for (int k = 0; k < 4; k++) {
            x0 = std::min(x0, F32(v + (i + k) * 24));
            x1 = std::max(x1, F32(v + (i + k) * 24));
            y0 = std::min(y0, F32(v + (i + k) * 24 + 4));
            y1 = std::max(y1, F32(v + (i + k) * 24 + 4));
          }
          if (y1 - y0 >= 200.0f)
            log("canvas: flush from 0x%06x batch %d/%d (type %u, %d verts) quad %d: x %.1f-%.1f y %.1f-%.1f", ret, e,
                n, M32(en), nv, i / 4, x0, x1, y0, y1);
        }
      }
    }
  }
  if (widened() && c2s > 0.0f && std::fabs(2.0f / c2s - wide_w) < 1.0f) {
    const int64_t now = now_ms();
    if (ret == kMenuFlushRet)
      for (int32_t e = 0; e < n; e++)
        if (int32_t(M32(arr + e * 64 + 0x10)) > 0) menu_ms = now;
    const bool menu_up = now - menu_ms < 150;
    const bool spread_hud = !menu_up && (ret == kHudFlushRet || ret == kAimFlushRet);
    const bool centre = ret == kMenuFlushRet || (menu_up && ret == kHudFlushRet);
    const float extra = wide_w - 640.0f, half = extra * 0.5f;
    int nq = 0;
    for (int32_t e = 0; e < n; e++) {
      const uint32_t en = arr + e * 64, v = M32(en + 0xC);
      const int32_t nv = int32_t(M32(en + 0x10));
      if (!v || nv <= 0) continue;
      auto x = [&](int32_t i) -> float & { return F32(v + i * 24); };
      for (int32_t i = 0; i < nv; i++)
        if (x(i) >= 638.5f && x(i) <= 640.5f) x(i) = wide_w;  // the old right edge
      if (centre) {  // a menu: the 4:3 layout to the middle, quad by quad
        const int32_t m = nv % 4 == 0 ? 4 : nv;
        for (int32_t i = 0; i + m <= nv; i += m) {
          bool edge = false;
          for (int32_t k = 0; k < m; k++) edge |= x(i + k) > 640.5f || x(i + k) < 0.5f;
          if (!edge)
            for (int32_t k = 0; k < m; k++) x(i + k) += half;
        }
      }
      if (!spread_hud || nv % 4 != 0) continue;
      for (int32_t i = 0; i < nv && nq < kMaxQuads; i += 4) {
        Quad &q = quads[nq];
        q.v = v + i * 24;
        q.x0 = q.x1 = x(i);
        q.y0 = q.y1 = F32(v + i * 24 + 4);
        for (int32_t k = 1; k < 4; k++) {
          q.x0 = std::min(q.x0, x(i + k));
          q.x1 = std::max(q.x1, x(i + k));
          q.y0 = std::min(q.y0, F32(v + (i + k) * 24 + 4));
          q.y1 = std::max(q.y1, F32(v + (i + k) * 24 + 4));
        }
        if (q.x1 > 640.5f) {  // on the right edge: stretched to the new one above
          // A full-screen overlay's right panel: its inner side follows the
          // middle (the left panel's is moved in spread()).
          if (q.y1 - q.y0 >= kOverlayHeight && q.x0 > 0.5f)
            for (int32_t k = 0; k < 4; k++)
              if (x(i + k) < wide_w - 0.5f) x(i + k) += half;
          continue;
        }
        q.up = nq++;
      }
    }
    if (nq) spread(quads, nq, extra);
  }
  // In every mode: bars on the screen's edges reach the bottom row.
  const float right = widened() ? wide_w - 1.5f : 638.5f;
  for (int32_t e = 0; e < n; e++) {
    const uint32_t en = arr + e * 64, v = M32(en + 0xC);
    const int32_t nv = int32_t(M32(en + 0x10));
    if (!v || nv <= 0 || nv % 4 != 0) continue;
    for (int32_t i = 0; i < nv; i += 4) {
      bool edge = false;
      for (int32_t k = 0; k < 4; k++) {
        const float px = F32(v + (i + k) * 24);
        edge |= px <= 1.5f || px >= right;
      }
      if (!edge) continue;
      for (int32_t k = 0; k < 4; k++) {
        float &y = F32(v + (i + k) * 24 + 4);
        if (y >= 476.0f && y < 480.0f) y = 480.0f;
      }
    }
  }
}

// ---- Movies ---------------------------------------------------------------
// The game's CreateFile (0x00262187, name first) says which kind of movie was
// opened last; the decoder (0x00030570) says one is playing. Full-screen
// movies (\Movies) are shown 4:3; those inside menus (\Textures\Movies) are
// part of the widened picture.
UC2_HLE(MovieOpen) {
  const uint32_t name = M32(c.r[ESP] + 4);
  if (!name) return;
  std::string path;
  for (uint32_t i = 0; i < 260 && uc2_mem[name + i]; i++) path += char(std::tolower(uc2_mem[name + i]));
  if (path.size() > 4 && path.compare(path.size() - 4, 4, ".xmv") == 0)
    display::note_movie_opened(path.find("\\movies\\") != std::string::npos &&
                               path.find("\\textures\\") == std::string::npos);
}

UC2_HLE(MovieDecode) { display::note_movie_decoded(); }

// ---- Boot waits -------------------------------------------------------------
// The boot code (0x00019BB0) holds its first screens for a fixed time: it
// sleeps out the rest of a minimum after its set-up (the Sleep returning to
// 0x19CED), then sleeps 4900 ms more (returning to 0x19D1C), about 9 s of
// every boot. With [game] skip_boot_waits those two sleeps are Sleep(0).
// Hook on entry to the game's Sleep(ms) (0x00266885, stdcall).
UC2_HLE(BootSleep) {
  const uint32_t ret = M32(c.r[ESP]);
  if ((ret == 0x00019CEDu || ret == 0x00019D1Cu) && gpu::gfx_settings().skip_boot_waits) {
    log("boot: skipping a %u ms wait of the boot screens", M32(c.r[ESP] + 4));
    M32(c.r[ESP] + 4) = 0;
  }
}
