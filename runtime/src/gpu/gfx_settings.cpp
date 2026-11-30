#include "gpu/gfx_settings.h"

#include <cmath>
#include <algorithm>
#include <cstdlib>
#include <filesystem>

#include <toml++/toml.hpp>

#include "log.h"

namespace uc2rt::gpu {
namespace {

std::string home() { return std::getenv("HOME") ? std::getenv("HOME") : "."; }

std::string config_path() {
  const char *x = std::getenv("XDG_CONFIG_HOME");
  return (x && *x ? std::string(x) : home() + "/.config") + "/uc2-native/settings.toml";
}

bool env_off(const char *name) {
  const char *s = std::getenv(name);
  return s && (*s == '0' || std::string(s) == "off" || std::string(s) == "false");
}

GfxSettings load() {
  GfxSettings s;
  toml::table t;
  try {
    t = toml::parse_file(config_path());
  } catch (const std::exception &) {
    // No settings yet: the defaults (the launcher's defaults).
  }
  const auto gr = t["graphics"];
  s.internal_scale = float(gr["internal_scale"].value_or(2.0));
  s.upscaler_name = gr["upscaler"].value_or(std::string("fsr1"));
  s.sharpening = float(gr["sharpening"].value_or(30.0)) / 100.0f;
  s.aa_name = gr["aa"].value_or(std::string("smaa"));
  const std::string tf = gr["texture_filter"].value_or(std::string("default"));
  s.anisotropy = float(gr["anisotropy"].value_or(16.0));
  s.lod_bias = float(gr["lod_bias"].value_or(0.0));
  s.shader_cache = gr["shader_cache"].value_or(true);
  s.ssao = gr["ssao"].value_or(true);
  s.ssao_strength = float(gr["ssao_strength"].value_or(100.0)) / 100.0f;
  if (const char *e = std::getenv("UC2_SSAO")) s.ssao = *e == '1';
  if (const char *e = std::getenv("UC2_SSAO_RADIUS")) s.ssao_radius = float(std::atof(e));
  if (const char *e = std::getenv("UC2_SSAO_STRENGTH")) s.ssao_strength = float(std::atof(e)) / 100.0f;
  s.bloom = gr["bloom"].value_or(true);
  s.bloom_strength = float(gr["bloom_strength"].value_or(100.0)) / 100.0f;
  if (const char *e = std::getenv("UC2_BLOOM")) s.bloom = *e == '1';
  if (const char *e = std::getenv("UC2_BLOOM_STRENGTH")) s.bloom_strength = float(std::atof(e)) / 100.0f;
  if (const char *e = std::getenv("UC2_BLOOM_THRESHOLD")) s.bloom_threshold = float(std::atof(e)) / 100.0f;
  s.bloom_strength = std::clamp(s.bloom_strength, 0.0f, 2.0f);
  s.bloom_threshold = std::clamp(s.bloom_threshold, 0.05f, 1.0f);
  s.ssao_radius = std::clamp(s.ssao_radius, 4.0f, 512.0f);
  s.ssao_strength = std::clamp(s.ssao_strength, 0.0f, 2.0f);
  s.texture_packs = gr["texture_packs"].value_or(true);
  s.texture_dump = gr["texture_dump"].value_or(false);
  s.aspect = gr["aspect"].value_or(std::string("auto"));
  if (const char *e = std::getenv("UC2_ASPECT")) s.aspect = e;
  s.skip_boot_waits = t["game"]["skip_boot_waits"].value_or(true);
  s.language = t["game"]["language"].value_or(std::string("en"));
  if (s.language != "en" && s.language != "fr" && s.language != "de" && s.language != "es" && s.language != "it")
    s.language = "en";
  // [fov] horizontal: 90 (the launcher's default) is the game's own view.
  s.fov = float(t["fov"]["horizontal"].value_or(90.0));
  if (const char *e = std::getenv("UC2_FOV")) s.fov = float(std::atof(e));
  s.fov = std::fabs(s.fov - 90.0f) < 0.01f ? 0.0f : std::clamp(s.fov, 60.0f, 130.0f);
  s.blood = t["gore"]["blood"].value_or(std::string("more"));
  s.model_detail = gr["model_detail"].value_or(std::string("max"));
  if (const char *e = std::getenv("UC2_MODEL_DETAIL")) s.model_detail = e;
  if (const char *e = std::getenv("UC2_BLOOD")) s.blood = e;
  if (env_off("UC2_SKIP_BOOT_WAITS")) s.skip_boot_waits = false;
  const auto di = t["display"];
  s.fps_limit = int(di["fps_limit"].value_or(int64_t(60)));
  s.vsync = di["vsync"].value_or(std::string("on"));
  s.mode = di["mode"].value_or(std::string("windowed"));
  if (const char *e = std::getenv("UC2_WINDOW_MODE")) s.mode = e;
  if (const char *e = std::getenv("UC2_FPS_LIMIT")) s.fps_limit = std::atoi(e);
  if (const char *e = std::getenv("UC2_VSYNC")) s.vsync = e;
  s.fps_limit = std::clamp(s.fps_limit, 0, 1000);

  if (const char *e = std::getenv("UC2_RES_SCALE")) s.internal_scale = float(std::atof(e));
  if (const char *e = std::getenv("UC2_UPSCALER")) s.upscaler_name = e;
  if (const char *e = std::getenv("UC2_SHARPEN")) s.sharpening = float(std::atof(e)) / 100.0f;
  if (const char *e = std::getenv("UC2_AA")) s.aa_name = e;
  if (env_off("UC2_SHADER_CACHE")) s.shader_cache = false;

  s.internal_scale = s.internal_scale <= 0.0f ? 0.0f : std::clamp(s.internal_scale, 1.0f, 8.0f);
  s.sharpening = std::clamp(s.sharpening, 0.0f, 1.0f);
  s.anisotropy = std::clamp(s.anisotropy, 1.0f, 16.0f);
  s.lod_bias = std::clamp(s.lod_bias, -4.0f, 4.0f);
  const std::string &u = s.upscaler_name;
  s.upscaler = u == "nearest"   ? Upscaler::Nearest
               : u == "integer" ? Upscaler::Integer
               : u == "bilinear" ? Upscaler::Bilinear
               : u == "bicubic" ? Upscaler::Bicubic
               : u == "lanczos" ? Upscaler::Lanczos
                                : Upscaler::Fsr1;  // fsr1, and nis (not available: FSR 1 instead)
  // Post-process anti-aliasing: SMAA 1x or FXAA. MSAA is not available
  // yet: SMAA stands in for it.
  const bool msaa = s.aa_name.rfind("msaa", 0) == 0;
  s.aa = s.aa_name == "fxaa" ? PostAA::Fxaa : (s.aa_name == "smaa" || msaa) ? PostAA::Smaa : PostAA::Off;
  s.texture_filter = tf == "bilinear" ? TexFilter::Bilinear : tf == "trilinear" ? TexFilter::Trilinear : TexFilter::Default;
  log("gpu: graphics: internal resolution %s, upscaler %s%s, sharpening %d%%, anti-aliasing %s%s, "
      "ambient occlusion %s, bloom %s, anisotropy %gx, LOD bias %g, texture filter %s, shader cache %s, aspect %s; frame rate limit %d, vsync %s, "
      "window %s; boot waits %s, blood %s",
      s.internal_scale ? (std::to_string(int(s.internal_scale)) + "x").c_str() : "match window", u.c_str(),
      u == "nis" ? " (not available: FSR 1)" : "", int(s.sharpening * 100.0f + 0.5f), s.aa_name.c_str(),
      msaa ? " (not available: SMAA)" : "", s.ssao ? ("on, " + std::to_string(int(s.ssao_strength * 100.0f + 0.5f)) + "%").c_str() : "off",
      s.bloom ? ("on, " + std::to_string(int(s.bloom_strength * 100.0f + 0.5f)) + "%").c_str() : "off",
      double(s.anisotropy), double(s.lod_bias), tf.c_str(), s.shader_cache ? "on" : "off", s.aspect.c_str(),
      s.fps_limit, s.vsync.c_str(), s.mode.c_str(), s.skip_boot_waits ? "skipped" : "kept", s.blood.c_str());
  return s;
}

}  // namespace

const GfxSettings &gfx_settings() {
  static const GfxSettings s = load();
  return s;
}

std::string cache_dir() {
  const char *x = std::getenv("XDG_CACHE_HOME");
  const std::string d = (x && *x ? std::string(x) : home() + "/.cache") + "/uc2-native";
  std::error_code ec;
  std::filesystem::create_directories(d, ec);
  return d;
}

}  // namespace uc2rt::gpu
