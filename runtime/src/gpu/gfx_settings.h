// The launcher's [graphics] settings (settings.toml), read once when the
// game starts. Environment variables override some of them for testing:
// UC2_RES_SCALE (internal_scale), UC2_UPSCALER, UC2_SHARPEN (0-100),
// UC2_AA (UC2_SMAA_SPLIT=1: SMAA on the right half only), UC2_SHADER_CACHE
// (0 turns the cache off), UC2_ASPECT, UC2_SKIP_BOOT_WAITS (0 keeps them),
// UC2_SSAO (0 or 1), UC2_SSAO_RADIUS, UC2_SSAO_STRENGTH, UC2_BLOOM (0 or 1),
// UC2_BLOOM_STRENGTH (0-200), UC2_BLOOM_THRESHOLD (0-100).
#pragma once
#include <string>

namespace uc2rt::gpu {

enum class Upscaler { Bilinear, Nearest, Integer, Bicubic, Lanczos, Fsr1 };
enum class PostAA { Off, Fxaa, Smaa };
enum class TexFilter { Default, Bilinear, Trilinear };

struct GfxSettings {
  float internal_scale = 2.0f;  // 0: match the window
  Upscaler upscaler = Upscaler::Fsr1;
  float sharpening = 0.3f;  // 0-1, AMD FSR 1 RCAS; 0 = off
  PostAA aa = PostAA::Smaa;
  std::string aa_name = "smaa";        // as chosen, for the log
  std::string upscaler_name = "fsr1";  // as chosen, for the log
  TexFilter texture_filter = TexFilter::Default;
  float anisotropy = 16.0f;  // 1 = off
  float lod_bias = 0.0f;
  bool shader_cache = true;
  // Screen-space ambient occlusion (gpu/ssao.h): radius in game units,
  // strength 0-2.
  bool ssao = true;
  float ssao_radius = 80.0f, ssao_strength = 1.0f;
  // Bloom (gpu/bloom.h): strength 0-2, threshold (linear brightness 0-1).
  bool bloom = true;
  float bloom_strength = 1.0f, bloom_threshold = 0.6f;
  // Texture dumps and HD texture packs (gpu/texpack.h).
  bool texture_packs = true, texture_dump = false;
  // 3D view and picture shape: auto (the window's), 4:3, 16:9, 16:10, 21:9,
  // 32:9, stretch (the 4:3 picture stretched to the window).
  std::string aspect = "auto";
  // [graphics] model_detail: normal (the game's), max (full-resolution
  // character, weapon and world textures; fs/ini_tweaks.cpp).
  std::string model_detail = "max";
  // [gore] blood: normal (the game's), more, max (fs/ini_tweaks.cpp).
  std::string blood = "more";
  // [game]: skip the ~9 s the boot screens hold for.
  bool skip_boot_waits = true;
  // [game] language: en, fr, de, es, it (the console's language setting the
  // game reads: its menus, text and voices; kernel/hal.cpp).
  std::string language = "en";
  // [fov] horizontal: the horizontal field of view in degrees at 4:3 for the
  // game's normal view (wider screens add to the sides); 0 (setting 90) =
  // the game's own.
  // Zoomed views (the sniper scope) keep theirs (hle/widescreen.cpp).
  float fov = 0.0f;
  // [display]
  int fps_limit = 60;          // flips per second the game may make; 0 = unlimited
  std::string vsync = "on";    // on (FIFO), mailbox, off (immediate)
  std::string mode = "windowed";  // windowed, borderless, fullscreen
};

const GfxSettings &gfx_settings();

// $XDG_CACHE_HOME/uc2-native (else ~/.cache/uc2-native), created on demand.
std::string cache_dir();

}  // namespace uc2rt::gpu
