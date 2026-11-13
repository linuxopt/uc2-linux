// uc2-run: runs the recompiled game (or, with --info, describes it).
#include <cstdio>
#include <cstring>
#include <string>

#include <uc2rt/guest.h>

#include "boot.h"
#include "config.h"
#include "game.h"
#include "log.h"

namespace {

void usage(std::FILE *f) {
  std::fprintf(f,
               "usage: uc2-run --iso PATH --game PATH [--data-dir DIR] [--stop-at display-mode] "
               "[--info] [--log FILE] [--dump-textures]\n"
               "  --info   print the game library's function count and ABI version, then exit\n"
               "  --dump-textures   write every texture on the disc to <data>/dump/textures, then exit\n");
}

struct Args {
  std::string iso, game, data_dir, stop_at, log;
  bool info = false;
};

// Returns 0 to continue, otherwise the exit code.
int parse(int argc, char **argv, Args &a) {
  auto value = [&](int &i, const char *flag, std::string &dst) -> bool {
    if (i + 1 >= argc) {
      std::fprintf(stderr, "uc2-run: %s needs a value\n", flag);
      return false;
    }
    dst = argv[++i];
    return true;
  };
  for (int i = 1; i < argc; i++) {
    const char *s = argv[i];
    bool ok = true;
    if (!std::strcmp(s, "--iso")) ok = value(i, s, a.iso);
    else if (!std::strcmp(s, "--game")) ok = value(i, s, a.game);
    else if (!std::strcmp(s, "--data-dir")) ok = value(i, s, a.data_dir);
    else if (!std::strcmp(s, "--stop-at")) ok = value(i, s, a.stop_at);
    else if (!std::strcmp(s, "--log")) ok = value(i, s, a.log);
    else if (!std::strcmp(s, "--info")) a.info = true;
    else if (!std::strcmp(s, "--dump-textures")) uc2rt::config().dump_textures = true;
    else if (!std::strcmp(s, "--help") || !std::strcmp(s, "-h")) { usage(stdout); return -1; }
    else {
      std::fprintf(stderr, "uc2-run: unknown argument '%s'\n", s);
      ok = false;
    }
    if (!ok) { usage(stderr); return 2; }
  }
  return 0;
}

}  // namespace

int main(int argc, char **argv) {
  Args a;
  if (int rc = parse(argc, argv, a)) return rc < 0 ? 0 : rc;

  if (!a.data_dir.empty()) uc2rt::config().data_dir = a.data_dir;

  if (!a.log.empty()) {
    std::string err;
    if (!uc2rt::log_open(a.log, err)) {
      std::fprintf(stderr, "uc2-run: %s\n", err.c_str());
      return 2;
    }
  }

  if (!a.stop_at.empty()) {
    if (a.stop_at != "display-mode") {
      std::fprintf(stderr, "uc2-run: unknown --stop-at '%s' (expected display-mode)\n", a.stop_at.c_str());
      return 2;
    }
    uc2rt::config().stop_at_display_mode = true;
  }

  if (!a.info) {
    if (a.iso.empty() || a.game.empty()) {
      std::fprintf(stderr, "uc2-run: running the game needs --iso PATH and --game PATH\n");
      usage(stderr);
      return 2;
    }
    uc2rt::boot::install_crash_handler();
    return uc2rt::boot::run({a.iso, a.game});
  }
  if (a.game.empty()) {
    std::fprintf(stderr, "uc2-run: --info needs --game PATH\n");
    return 2;
  }

  uc2rt::GameLib g;
  std::string err;
  if (!uc2rt::game_open(a.game, g, err)) {
    std::fprintf(stderr, "uc2-run: %s\n", err.c_str());
    return 2;
  }
  std::printf("functions=%u abi=%u\n", g.func_count, g.abi);
  uc2rt::log("info: functions=%u abi=%u game=%s", g.func_count, g.abi, a.game.c_str());

  if (!a.iso.empty()) {
    std::string line;
    if (!uc2rt::describe_disc(a.iso, line, err)) {
      std::fprintf(stderr, "uc2-run: %s\n", err.c_str());
      return 1;
    }
    std::printf("%s\n", line.c_str());
  }
  return 0;
}
