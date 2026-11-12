// UC2_PROFILE=start,seconds: a sampling profiler for finding where the CPU
// time goes (no perf needed). From `start` seconds after boot, for `seconds`,
// every millisecond of the process's CPU time records the interrupted
// thread's instruction pointer. The samples and /proc/self/maps are then
// written to $UC2_PROFILE_OUT (default ./uc2-profile.txt) for
// scripts/profile-report.py to map to functions.
#include "profiler.h"

#include <signal.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>

#include "log.h"

namespace uc2rt::profiler {
namespace {

constexpr size_t MAX_SAMPLES = 1u << 20;
struct Sample {
  uint64_t ip;
  uint32_t tid;
};
Sample *g_samples = nullptr;
std::atomic<size_t> g_n{0};

void on_prof(int, siginfo_t *, void *uc) {
  const size_t i = g_n.fetch_add(1, std::memory_order_relaxed);
  if (i >= MAX_SAMPLES) return;
  const auto *ctx = static_cast<const ucontext_t *>(uc);
  g_samples[i] = {uint64_t(ctx->uc_mcontext.gregs[REG_RIP]), uint32_t(syscall(SYS_gettid))};
}

void arm(bool on) {
  itimerval t{};
  if (on) t.it_interval.tv_usec = t.it_value.tv_usec = 1000;
  setitimer(ITIMER_PROF, &t, nullptr);
}

}  // namespace

void start() {
  const char *s = std::getenv("UC2_PROFILE");
  if (!s) return;
  char *e = nullptr;
  const double at = std::strtod(s, &e), len = (e && *e == ',') ? std::strtod(e + 1, nullptr) : 10.0;
  g_samples = new Sample[MAX_SAMPLES];
  struct sigaction sa{};
  sa.sa_sigaction = on_prof;
  sa.sa_flags = SA_SIGINFO | SA_RESTART;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGPROF, &sa, nullptr);
  std::thread([at, len] {
    std::this_thread::sleep_for(std::chrono::duration<double>(at));
    log("profiler: sampling for %.0f s", len);
    arm(true);
    std::this_thread::sleep_for(std::chrono::duration<double>(len));
    arm(false);
    const size_t n = std::min(g_n.load(), MAX_SAMPLES);
    const char *out = std::getenv("UC2_PROFILE_OUT");
    const std::string path = out ? out : "uc2-profile.txt";
    if (FILE *f = std::fopen(path.c_str(), "w")) {
      std::fprintf(f, "samples %zu\n", n);
      for (size_t i = 0; i < n; i++) std::fprintf(f, "%llx %u\n", (unsigned long long)g_samples[i].ip, g_samples[i].tid);
      std::fprintf(f, "maps\n");
      std::ifstream maps("/proc/self/maps");
      for (std::string line; std::getline(maps, line);) std::fprintf(f, "%s\n", line.c_str());
      std::fclose(f);
    }
    log("profiler: %zu samples written to %s", n, path.c_str());
  }).detach();
}

}  // namespace uc2rt::profiler
