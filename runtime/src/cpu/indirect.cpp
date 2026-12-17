// uc2_call_indirect / uc2_jump_indirect. Compiled with -fvisibility=default
// (see CMakeLists.txt) so the game library resolves them; C linkage comes from
// <uc2rt/guest.h>.
#include "cpu/indirect.h"

#include <dlfcn.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>

#include "config.h"
#include "cpu/eh.h"
#include "cpu/token.h"
#include "kernel/dispatch.h"
#include "uc2rt/exit_codes.h"

namespace uc2rt {
namespace {
const UC2FuncEntry *g_table = nullptr;
uint32_t g_count = 0;
std::mutex g_hint_mu;

std::string hints_path() { return config().data_dir + "/build/hints.txt"; }
}  // namespace


namespace {
const UC2FuncEntry *search(uint32_t addr) {
  uint32_t lo = 0, hi = g_count;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (g_table[mid].addr < addr) lo = mid + 1;
    else hi = mid;
  }
  return lo < g_count && g_table[lo].addr == addr ? &g_table[lo] : nullptr;
}
// Indirect calls repeat a few thousand targets: a direct-mapped cache of
// (address << 32 | table index + 1), one atomic word per slot.
constexpr uint32_t CACHE_SLOTS = 1u << 14;
std::atomic<uint64_t> g_cache[CACHE_SLOTS];
}  // namespace

const UC2FuncEntry *find_func(uint32_t addr) {
  std::atomic<uint64_t> &slot = g_cache[((addr >> 2) ^ (addr >> 16)) & (CACHE_SLOTS - 1)];
  const uint64_t c = slot.load(std::memory_order_relaxed);
  if (uint32_t(c >> 32) == addr && uint32_t(c)) return &g_table[uint32_t(c) - 1];
  const UC2FuncEntry *e = search(addr);
  if (e) slot.store(uint64_t(addr) << 32 | uint32_t(e - g_table + 1), std::memory_order_relaxed);
  return e;
}

void set_func_table(const UC2FuncEntry *table, uint32_t count) {
  g_table = table;
  g_count = count;
  for (auto &slot : g_cache) slot.store(0, std::memory_order_relaxed);
}

const UC2FuncEntry *find_func_containing(uint32_t addr) {
  uint32_t lo = 0, hi = g_count;  // first entry with address > addr
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (g_table[mid].addr <= addr) lo = mid + 1;
    else hi = mid;
  }
  return lo ? &g_table[lo - 1] : nullptr;
}

std::string caller_name(const void *host_addr) {
  Dl_info di;
  if (host_addr && dladdr(host_addr, &di) && di.dli_sname && std::strlen(di.dli_sname) == 10 &&
      std::strncmp(di.dli_sname, "f_", 2) == 0)
    return di.dli_sname;
  return "unknown";
}

bool record_hint(uint32_t target) {
  char line[16];
  std::snprintf(line, sizeof line, "0x%08x", target);
  std::lock_guard<std::mutex> lk(g_hint_mu);
  const std::string path = hints_path();
  std::error_code ec;
  std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
  if (ec) return false;
  bool needs_newline = false;
  {
    std::ifstream in(path, std::ios::binary);
    std::string s;
    while (std::getline(in, s))
      if (s == line) return true;
    std::ifstream tail(path, std::ios::binary | std::ios::ate);
    if (tail && tail.tellg() > 0) {
      tail.seekg(-1, std::ios::end);
      needs_newline = tail.get() != '\n';
    }
  }
  std::FILE *f = std::fopen(path.c_str(), "a");
  if (!f) return false;
  if (needs_newline) std::fputc('\n', f);
  std::fprintf(f, "%s\n", line);
  std::fclose(f);
  return true;
}

void indirect_miss(uint32_t target, const void *host_return_address) {
  bool ok = record_hint(target);
  char buf[512];
  std::snprintf(buf, sizeof buf, "indirect miss at 0x%08x from %s (%s %s)", target,
                caller_name(host_return_address).c_str(),
                ok ? "recorded in" : "could not record in", hints_path().c_str());
  fatal(UC2RT_EXIT_INDIRECT_MISS, buf);
}

}  // namespace uc2rt

namespace {
// The runtime part of an indirect transfer, inside a HookScope; returns the
// guest function to run (after the scope has closed), or nullptr when the
// target was a kernel export, already called.
__attribute__((noinline)) uc2_fn resolve(GuestContext *c, uint32_t target, const void *ra) {
  uc2rt::HookScope scope;
  if (uc2rt::kernel::is_sentinel(target)) {
    uc2rt::kernel::call(*c, uc2rt::kernel::sentinel_ordinal(target));
    return nullptr;
  }
  const UC2FuncEntry *e = uc2rt::find_func(target);
  if (!e) uc2rt::indirect_miss(target, ra);
  return e->fn;
}
}  // namespace

void uc2_call_indirect(GuestContext *c, uint32_t target) {
  // The return address is already pushed, which is what a kernel call expects.
  if (uc2_fn f = resolve(c, target, __builtin_return_address(0))) f(c);
}

void uc2_jump_indirect(GuestContext *c, uint32_t target) {
  // The end of a C++ exception dispatch: a jump into a frame further up.
  if (uc2rt::eh::is_continuation(target)) uc2rt::eh::resume(c, target);
  // A tail jump: the caller's return address is on top of the stack, so a
  // sentinel target is the same kernel call as above.
  if (uc2_fn f = resolve(c, target, __builtin_return_address(0))) f(c);
}
