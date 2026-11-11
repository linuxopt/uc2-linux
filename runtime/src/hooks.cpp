// Guest hooks. Compiled with -fvisibility=default (see CMakeLists.txt) so the
// guest library can resolve them; the C linkage comes from the declarations
// in <uc2rt/guest.h>.
//
// Every hook lifted code can call is bracketed by a HookScope (cpu/token.h),
// so preemption is deferred while it runs runtime code and honoured when it
// returns to guest code. The guest.h list, all covered:
//   uc2_call_indirect, uc2_jump_indirect (cpu/indirect.cpp: the scope covers
//     the lookup and a kernel call, not the guest function it then runs)
//   uc2_kernel_call, uc2_unimpl, uc2_privileged, uc2_port_in, uc2_port_out,
//   uc2_store_table, uc2_interrupt, uc2_cpuid, uc2_rdtsc, uc2_ret_mismatch,
//   uc2_hle, uc2_set_if (here)
// uc2_safepoint (ABI 3) is the exception: it is the poll itself, and yields
// directly (token::safepoint) without a scope.
#include "hle/registry.h"
#include "hw/mmio.h"
#include <uc2rt/guest.h>

#include <cstdio>
#include <string>

#include "cpu/cpu.h"
#include "cpu/indirect.h"
#include "cpu/thread.h"
#include "cpu/time.h"
#include "kernel/dispatch.h"
#include "log.h"
#include "mem/guest_memory.h"

uint8_t *uc2_mem = nullptr;

namespace uc2rt {
namespace {

// cli/sti/popfd: EFLAGS.IF in eflags_rest (what pushfd shows) and its mirror
// for the preemption handler. Turning IF on lets the hook exit honour a
// pending yield.
void set_if(GuestContext *c, bool on) {
  c->eflags_rest = on ? (c->eflags_rest | 0x200u) : (c->eflags_rest & ~0x200u);
  if (token::SchedState *s = token::self()) s->if_on.store(on, std::memory_order_relaxed);
}

bool mapped(uint32_t va, uint32_t len) {
  if (len == 0) return true;
  const uint64_t end = uint64_t(va) + len;
  if (end > 0x100000000ull) return false;
  for (uint64_t p = va & ~uint64_t(mem::PAGE_SIZE - 1); p < end; p += mem::PAGE_SIZE)
    if (mem::va_to_pa(uint32_t(p)) == mem::UNMAPPED) return false;
  return true;
}

// int 2Dh service 1 (BREAKPOINT_PRINT): ECX points at an ANSI_STRING
// {USHORT Length; USHORT MaximumLength; PCHAR Buffer;}. Evidence: the game's
// only int 2Dh (0x269dc3, its DbgPrint-style helper) builds the string on the
// stack and does `lea ecx,[ebp-8]; mov eax,1; int 2Dh`.
void debug_print(GuestContext *c, uint32_t addr) {
  const uint32_t s = c->r[ECX];
  if (!mapped(s, 8)) {
    log("int 2Dh print at %s: ANSI_STRING pointer 0x%08x is not mapped", cpu::where(addr).c_str(), s);
    return;
  }
  uint32_t len = M16(s);
  const uint32_t buf = M32(s + 4);
  if (len > 4096) len = 4096;
  if (!mapped(buf, len)) {
    log("int 2Dh print at %s: buffer 0x%08x (%u bytes) is not mapped", cpu::where(addr).c_str(), buf, len);
    return;
  }
  std::string text(reinterpret_cast<const char *>(uc2_mem + buf), len);
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
  log("DbgPrint: %s", text.c_str());
}

}  // namespace

namespace cpu {
std::string where(uint32_t addr) {
  char buf[48];
  if (const UC2FuncEntry *e = find_func_containing(addr))
    std::snprintf(buf, sizeof buf, "0x%08x in f_%08x", addr, e->addr);
  else
    std::snprintf(buf, sizeof buf, "0x%08x", addr);
  return buf;
}
}  // namespace cpu

}  // namespace uc2rt

using namespace uc2rt;

void uc2_kernel_call(GuestContext *c, uint32_t ordinal) {
  HookScope scope;
  kernel::call(*c, ordinal);
}

void uc2_unimpl(GuestContext *, uint32_t addr, const char *what) {
  HookScope scope;
  fatal(77, std::string("CPU trap or unimplemented instruction: ") + what + " at " + cpu::where(addr));
}

void uc2_privileged(GuestContext *c, uint32_t addr, const char *what) {
  HookScope scope;
  const std::string w = what;
  if (w == "Cli") {
    set_if(c, false);
  } else if (w == "Sti") {
    set_if(c, true);
  } else if (w == "Wbinvd") {
    // Write back and invalidate caches: nothing to do on the host.
  } else if (w == "Jmp_ptr1632") {
    // jmp far sel:off: the lifted code continues at the offset; segments are
    // flat, so the selector changes nothing (m1-results: no redirect).
  } else {
    fatal(77, "privileged instruction " + w + " at " + cpu::where(addr));
  }
}

void uc2_port_in(GuestContext *c, uint32_t addr, uint16_t port, int size) {
  HookScope scope;
  cpu::port_in(*c, addr, port, size);
}

void uc2_port_out(GuestContext *c, uint32_t addr, uint16_t port, int size) {
  HookScope scope;
  cpu::port_out(*c, addr, port, size);
}

void uc2_store_table(GuestContext *, uint32_t, uint32_t ea, int which) {
  HookScope scope;
  uint32_t base;
  uint16_t limit;
  thread::descriptor_table(which, &base, &limit);
  M16(ea) = limit;
  M32(ea + 2) = base;
}

void uc2_interrupt(GuestContext *c, uint32_t addr, uint8_t vector) {
  HookScope scope;
  if (vector == 0x2D) {
    const uint32_t service = c->r[EAX];
    if (service == 1) debug_print(c, addr);
    else log("int 2Dh debug service %u at %s ignored (no debugger)", service, cpu::where(addr).c_str());
    return;
  }
  char buf[96];
  if (vector == 3) std::snprintf(buf, sizeof buf, "int3 at %s", cpu::where(addr).c_str());
  else std::snprintf(buf, sizeof buf, "int 0x%02x at %s", vector, cpu::where(addr).c_str());
  fatal(77, buf);
}

void uc2_cpuid(GuestContext *c) {
  HookScope scope;
  cpu::cpuid(*c);
}

uint64_t uc2_rdtsc(GuestContext *) {
  HookScope scope;
  return clock::tsc();
}

void uc2_ret_mismatch(GuestContext *, uint32_t expected, uint32_t got) {
  HookScope scope;
  char buf[160];
  std::snprintf(buf, sizeof buf, "return-address mismatch: expected 0x%08x (call site in %s), got 0x%08x",
                expected, cpu::where(expected).c_str(), got);
  fatal(78, buf);
}

void uc2_hle(GuestContext *c, uint32_t addr, const char *name) {
  HookScope scope;
  hle::dispatch(*c, addr, name);
}

void uc2_set_if(GuestContext *c, uint32_t, uint32_t on) {
  HookScope scope;
  set_if(c, on != 0);
}

void uc2_safepoint(GuestContext *c) { token::safepoint(c); }

// A guest store to the hardware range: the device models react to it.
extern "C" void uc2_mmio_write(uint32_t addr, uint32_t value, int size) { uc2rt::hw::on_write(addr, value, size); }
