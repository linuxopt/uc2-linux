#include "log.h"

#include <unistd.h>

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>

namespace uc2rt {
namespace {
std::mutex g_mu;
std::FILE *g_log = nullptr;
std::chrono::steady_clock::time_point g_t0 = std::chrono::steady_clock::now();

void write_line(const char *text) {
  if (!g_log) return;
  double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_t0).count();
  std::fprintf(g_log, "[%9.3f] %s\n", t, text);
  std::fflush(g_log);
}
}  // namespace

bool log_open(const std::string &path, std::string &err) {
  std::lock_guard<std::mutex> lk(g_mu);
  std::error_code ec;
  std::filesystem::path p(path);
  if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
  if (ec) {
    err = "cannot create " + p.parent_path().string() + ": " + ec.message();
    return false;
  }
  std::FILE *f = std::fopen(path.c_str(), "w");
  if (!f) {
    err = "cannot open log " + path + ": " + std::strerror(errno);
    return false;
  }
  if (g_log) std::fclose(g_log);
  g_log = f;
  g_t0 = std::chrono::steady_clock::now();
  return true;
}

void log_close() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_log) std::fclose(g_log);
  g_log = nullptr;
}

void log(const char *fmt, ...) {
  char buf[2048];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  std::lock_guard<std::mutex> lk(g_mu);
  write_line(buf);
}

namespace {
std::string (*g_fatal_context)() = nullptr;
}

void set_fatal_context(std::string (*fn)()) { g_fatal_context = fn; }

void fatal(int exit_code, const std::string &message) {
  std::string msg = message;
  if (g_fatal_context) msg += g_fatal_context();
  // No lock: fatal may be reached while this thread already holds the log lock.
  write_line(msg.c_str());
  std::fprintf(stderr, "uc2-run: fatal: %s\n", msg.c_str());
  std::fflush(stderr);
  _exit(exit_code);
}

}  // namespace uc2rt
