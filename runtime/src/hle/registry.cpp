#include "hle/registry.h"

#include "cpu/time.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

#include "cpu/fpu_guard.h"
#include "cpu/indirect.h"
#include "mem/guest_memory.h"

namespace uc2rt::hle {
namespace {

std::map<std::string, Handler> &handlers() {
  static auto *m = new std::map<std::string, Handler>;
  return *m;
}

// @trace: at most this many entries per traced function reach the log
// (UC2_TRACE_LIMIT, default 40).
const uint32_t TRACE_LIMIT = [] {
  const char *v = std::getenv("UC2_TRACE_LIMIT");
  return v ? uint32_t(std::strtoul(v, nullptr, 0)) : 40u;
}();
std::mutex &g_trace_mu = *new std::mutex;
std::map<uint32_t, uint32_t> &g_trace_counts = *new std::map<uint32_t, uint32_t>;

// UC2_TRACE_AFTER=secs: traced functions log only from that time on.
bool trace_started() {
  static const uint64_t after_ns = [] {
    const char *v = std::getenv("UC2_TRACE_AFTER");
    return v ? uint64_t(std::atof(v) * 1e9) : 0ull;
  }();
  return !after_ns || clock::mono_ns() >= after_ns;
}

// The text at guest address va (8-bit or UTF-16), when it reads as at least
// three printable characters; empty otherwise.
std::string guest_text(uint32_t va) {
  auto readable = [](uint32_t a) { return a >= mem::USER_LO && mem::va_to_pa(a) != mem::UNMAPPED; };
  if (!readable(va)) return {};
  std::string out;
  const bool wide = readable(va + 1) && uc2_mem[va] && !uc2_mem[va + 1];
  const uint32_t step = wide ? 2 : 1;
  for (uint32_t a = va; out.size() < 64; a += step) {
    if (!readable(a) || (wide && !readable(a + 1))) return {};
    const uint32_t ch = wide ? M16(a) : uc2_mem[a];
    if (!ch) break;
    if (ch < 0x20 || ch > 0x7E) return {};
    out += char(ch);
  }
  return out.size() >= 3 ? out : std::string();
}

void trace(const GuestContext &c, uint32_t addr) {
  if (!trace_started()) return;
  uint32_t n;
  {
    std::lock_guard<std::mutex> lk(g_trace_mu);
    n = ++g_trace_counts[addr];
  }
  if (n > TRACE_LIMIT) return;
  const uint32_t sp = c.r[ESP];
  const uint32_t ret = M32(sp);
  const UC2FuncEntry *caller = find_func_containing(ret);
  // Arguments (and ecx) that point at text are shown as strings too; with
  // UC2_TRACE_HEX, other pointers show their first 16 bytes.
  static const bool hex = std::getenv("UC2_TRACE_HEX") != nullptr;
  std::string strs;
  const uint32_t ptrs[7] = {c.r[ECX], M32(sp + 4), M32(sp + 8), M32(sp + 12), M32(sp + 16), M32(sp + 20), M32(sp + 24)};
  for (int i = 0; i < 7; i++) {
    const std::string t = guest_text(ptrs[i]);
    if (!t.empty()) strs += (i ? " arg" + std::to_string(i) : std::string(" ecx")) + "=\"" + t + "\"";
    else if (hex && ptrs[i] >= mem::USER_LO && mem::va_to_pa(ptrs[i]) != mem::UNMAPPED &&
             mem::va_to_pa(ptrs[i] + 15) != mem::UNMAPPED) {
      char b[64];
      int k = std::snprintf(b, sizeof b, " %s%d=[", i ? "arg" : "ecx", i);
      for (int j = 0; j < 16; j++) k += std::snprintf(b + k, sizeof b - k, "%02x", uc2_mem[ptrs[i] + j]);
      strs += std::string(b) + "]";
    }
  }
  log("trace f_%08x #%u from 0x%08x (f_%08x): eax=%x ecx=%x edx=%x ebx=%x esi=%x edi=%x args %x %x %x %x %x %x%s",
      addr, n, ret, caller ? caller->addr : 0u, c.r[EAX], c.r[ECX], c.r[EDX], c.r[EBX], c.r[ESI], c.r[EDI],
      M32(sp + 4), M32(sp + 8), M32(sp + 12), M32(sp + 16), M32(sp + 20), M32(sp + 24), strs.c_str());
}

// @traceret: the traced function's result (as many as its entries logged).
void trace_return(const GuestContext &c, uint32_t addr) {
  if (!trace_started()) return;
  uint32_t n;
  {
    std::lock_guard<std::mutex> lk(g_trace_mu);
    n = g_trace_counts[addr];
  }
  if (n > TRACE_LIMIT) return;
  log("trace f_%08x returns eax=%x (to 0x%08x)", addr, c.r[EAX], c.eip);
}

}  // namespace

void register_handler(const char *name, Handler fn) {
  auto [it, inserted] = handlers().emplace(name, fn);
  if (!inserted) fatal(73, std::string("duplicate HLE handler '") + name + "'");
}

Handler find(const char *name) {
  auto it = handlers().find(name);
  return it == handlers().end() ? nullptr : it->second;
}

void hle_return(GuestContext &c, uint32_t eax, uint32_t stack_arg_bytes) {
  const uint32_t ret = M32(c.r[ESP]);
  c.r[EAX] = eax;
  c.r[ESP] += 4u + stack_arg_bytes;
  c.eip = ret;
}

void dispatch(GuestContext &c, uint32_t addr, const char *name) {
  if (name[0] == '@') {
    if (!std::strcmp(name, "@trace")) return trace(c, addr);
    if (!std::strcmp(name, "@traceret")) return trace_return(c, addr);
  }
  Handler h = find(name);
  if (!h) {
    char buf[200];
    std::snprintf(buf, sizeof buf, "HLE '%s' at 0x%08x not implemented", name, addr);
    fatal(73, buf);
  }
  FpuGuard guard;
  h(c, addr);
}

}  // namespace uc2rt::hle
