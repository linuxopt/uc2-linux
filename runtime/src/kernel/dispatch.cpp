#include <string>
#include <vector>
#include <unordered_map>
#include <algorithm>
#include <cstdlib>
#include "kernel/dispatch.h"
#include "cpu/indirect.h"
#include "cpu/time.h"
#include "cpu/token.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "cpu/fpu_guard.h"

namespace uc2rt {
namespace {
// The kernel export this thread is running and its guest return address, for
// fatal reports (nested calls restore the outer one).
thread_local const char *tl_call_name = nullptr;
thread_local uint32_t tl_call_ret = 0;
struct CallScope {
  const char *prev_name;
  uint32_t prev_ret;
  CallScope(const char *n, uint32_t r) : prev_name(tl_call_name), prev_ret(tl_call_ret) {
    tl_call_name = n;
    tl_call_ret = r;
  }
  ~CallScope() {
    tl_call_name = prev_name;
    tl_call_ret = prev_ret;
  }
};
}  // namespace

namespace kernel {
namespace {

#define KFN(o, n, c, a) {o, #n, false, Conv::c, a, 0},
#define KDATA(o, n, b) {o, #n, true, Conv::STD, 0, b},
constexpr ExportInfo kExports[] = {
#include "kernel/exports.inc"
};
#undef KFN
#undef KDATA
constexpr size_t kCount = sizeof kExports / sizeof kExports[0];
static_assert(kCount == MAX_ORDINAL, "exports.inc must cover ordinals 1..MAX_ORDINAL");

std::atomic<KHandler> g_handlers[MAX_ORDINAL + 1]{};
struct KDataReg {
  KDataInit init = nullptr;
  uint32_t bytes_override = 0;
};
KDataReg g_kdata_reg[MAX_ORDINAL + 1];

[[noreturn]] void bad_registration(const char *what, const char *name) {
  std::fprintf(stderr, "uc2rt: bad kernel registration: %s '%s'\n", what, name);
  fatal(72, std::string("bad kernel registration: ") + what + " '" + name + "'");
}

}  // namespace

const ExportInfo *exports(size_t *count) {
  if (count) *count = kCount;
  return kExports;
}

const ExportInfo *find_export(uint32_t ord) {
  // exports.inc is in ordinal order from 1 (checked by the table_complete test).
  if (ord == 0 || ord > kCount) return nullptr;
  return kExports[ord - 1].ord == ord ? &kExports[ord - 1] : nullptr;
}

const ExportInfo *find_export(const char *name) {
  for (const ExportInfo &e : kExports)
    if (std::strcmp(e.name, name) == 0) return &e;
  return nullptr;
}

void register_handler(const char *name, KHandler fn, bool replace) {
  const ExportInfo *e = find_export(name);
  if (!e) bad_registration("no such export", name);
  if (e->is_data) bad_registration("data export given a handler", name);
  KHandler old = g_handlers[e->ord].load(std::memory_order_relaxed);
  if (old && !replace) bad_registration("duplicate handler for", name);
  g_handlers[e->ord].store(fn, std::memory_order_relaxed);
}

void clear_handler(const char *name) {
  if (const ExportInfo *e = find_export(name)) g_handlers[e->ord].store(nullptr);
}

KHandler handler_for(uint32_t ord) {
  return ord <= MAX_ORDINAL ? g_handlers[ord].load(std::memory_order_relaxed) : nullptr;
}

void register_kdata(const char *name, uint32_t bytes_override, KDataInit init) {
  const ExportInfo *e = find_export(name);
  if (!e) bad_registration("no such export", name);
  if (!e->is_data) bad_registration("function export given KDATA contents", name);
  if (g_kdata_reg[e->ord].init) bad_registration("duplicate KDATA initializer for", name);
  g_kdata_reg[e->ord] = {init, bytes_override};
}

bool kdata_has_initializer(uint32_t ord) {
  return ord <= MAX_ORDINAL && g_kdata_reg[ord].init != nullptr;
}

// data_exports.cpp
uint32_t kdata_size(uint32_t ord) {
  const ExportInfo *e = find_export(ord);
  if (!e) return 0;
  return g_kdata_reg[ord].bytes_override ? g_kdata_reg[ord].bytes_override : e->bytes;
}
KDataInit kdata_init_fn(uint32_t ord) { return ord <= MAX_ORDINAL ? g_kdata_reg[ord].init : nullptr; }

namespace {
void count_call(uint32_t ord, uint32_t ret, const char *name) {
  static std::mutex mu;
  static std::unordered_map<uint64_t, uint64_t> &n = *new std::unordered_map<uint64_t, uint64_t>;
  static std::unordered_map<uint32_t, const char *> &names = *new std::unordered_map<uint32_t, const char *>;
  static uint64_t last = clock::mono_ns(), total = 0;
  std::lock_guard<std::mutex> lk(mu);
  n[(uint64_t(ord) << 32) | ret]++;
  names[ord] = name;
  total++;
  const uint64_t now = clock::mono_ns();
  if (now - last < 10'000'000'000ull) return;
  std::vector<std::pair<uint64_t, uint64_t>> v(n.begin(), n.end());
  std::sort(v.begin(), v.end(), [](auto &a, auto &b) { return a.second > b.second; });
  std::string line;
  char buf[96];
  for (size_t i = 0; i < v.size() && i < 8; i++) {
    std::snprintf(buf, sizeof buf, " %s@%08x=%llu", names[uint32_t(v[i].first >> 32)], uint32_t(v[i].first),
                  (unsigned long long)v[i].second);
    line += buf;
  }
  log("kernel: %llu calls in %.0f s:%s", (unsigned long long)total, double(now - last) / 1e9, line.c_str());
  n.clear();
  total = 0;
  last = now;
}
}  // namespace

void call(GuestContext &c, uint32_t ord) {
  const ExportInfo *e = find_export(ord);
  if (!e) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "kernel call to ordinal %u, which is not in the export table", ord);
    fatal(70, buf);
  }
  KHandler h = handler_for(ord);
  if (e->is_data || !h) fatal_unimplemented_export(ord, e->name);

  token::run_tick_hook();
  FpuGuard guard;
  const uint32_t esp = c.r[ESP];
  const uint32_t ret = M32(esp);
  // UC2_KERNEL_STATS=1: every 10 s, the most called exports and call sites.
  static const bool stats = std::getenv("UC2_KERNEL_STATS") != nullptr;
  if (stats) count_call(ord, ret, e->name);
  CallScope scope{e->name, ret};
  const KArgs args{c.r[ECX], c.r[EDX], esp + 4, e->conv};
  const uint64_t r = h(c, args);
  uint32_t pop = 4;
  if (e->conv == Conv::STD) pop += 4u * e->nargs;
  else if (e->conv == Conv::FAST && e->nargs > 2) pop += 4u * (e->nargs - 2u);
  c.r[EAX] = uint32_t(r);
  c.r[EDX] = uint32_t(r >> 32);
  c.r[ESP] = esp + pop;
  c.eip = ret;
  // UC2_TRACE_KERNEL=1: every kernel call with its first arguments and result.
  // UC2_TRACE_KERNEL_AFTER=secs: the same, from that many seconds in.
  static const bool trace = [] {
    const char *v = std::getenv("UC2_TRACE_KERNEL");
    return (v && *v && *v != '0') || std::getenv("UC2_TRACE_KERNEL_AFTER");
  }();
  static const uint64_t trace_after_ns = [] {
    const char *v = std::getenv("UC2_TRACE_KERNEL_AFTER");
    return v ? uint64_t(std::atof(v) * 1e9) : 0ull;
  }();
  if (trace && (!trace_after_ns || clock::mono_ns() >= trace_after_ns)) {
    const uint32_t n = e->nargs < 4 ? e->nargs : 4;
    char argbuf[64] = "";
    for (uint32_t i = 0, o = 0; i < n; i++)
      o += uint32_t(std::snprintf(argbuf + o, sizeof argbuf - o, i ? ", %x" : "%x", args[i]));
    log("k %s(%s%s) = 0x%x  [from 0x%08x]", e->name, argbuf, e->nargs > 4 ? ", ..." : "", uint32_t(r), ret);
  }
}

}  // namespace kernel

namespace {
std::string call_context() {
  if (!tl_call_name) return {};
  const UC2FuncEntry *f = find_func_containing(tl_call_ret);
  char buf[160];
  std::snprintf(buf, sizeof buf, " [in %s, called from guest 0x%08x in f_%08x]", tl_call_name, tl_call_ret,
                f ? f->addr : 0u);
  return buf;
}
struct ContextInstaller {
  ContextInstaller() { set_fatal_context(call_context); }
} g_context_installer;
}  // namespace

void fatal_unimplemented_export(uint32_t ord, const char *name) {
  const kernel::ExportInfo *e = kernel::find_export(ord);
  char buf[256];
  std::snprintf(buf, sizeof buf, "unimplemented kernel export: ordinal %u %s%s", ord, name,
                e && e->is_data ? " (a data export, called as a function)" : "");
  fatal(70, buf);
}

}  // namespace uc2rt
