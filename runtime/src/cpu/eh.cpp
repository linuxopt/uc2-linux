// C++ exception continuations: see cpu/eh.h. Compiled with
// -fvisibility=default (CMakeLists.txt) so the game library resolves
// uc2_land_push / uc2_land_resume.
#include "cpu/eh.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "cpu/fpu_guard.h"
#include "cpu/indirect.h"

namespace uc2rt::eh {
namespace {

const uint32_t *g_conts = nullptr;
uint32_t g_nconts = 0;

// The calling thread's landings, outermost first. Entries are dropped
// lazily: a push discards every entry at or below the new frame (those
// functions have returned), a resume every entry below its target.
std::vector<UC2Landing *> &landings() {
  static thread_local std::vector<UC2Landing *> v;
  return v;
}

}  // namespace

void set_continuations(const uint32_t *addrs, uint32_t count) {
  g_conts = addrs;
  g_nconts = count;
}

bool is_continuation(uint32_t addr) { return g_nconts && std::binary_search(g_conts, g_conts + g_nconts, addr); }

void resume(GuestContext *c, uint32_t target) {
  std::vector<UC2Landing *> &v = landings();
  // The frame being resumed: `push ebp; mov ebp, esp` at its entry put its
  // EBP just below its return address.
  const uint32_t frame = c->r[EBP] + 4;
  for (size_t i = v.size(); i-- > 0;) {
    UC2Landing *l = v[i];
    if (l->entry_esp != frame) continue;
    static const bool trace = std::getenv("UC2_EH_LOG") != nullptr;
    if (trace)
      log("eh: continuation 0x%08x in the frame at EBP 0x%08x (landing %zu of %zu)", target, c->r[EBP], i + 1, v.size());
    v.resize(i + 1);
    // The abandoned frames' runtime state: their FPU guards (the host FPU
    // already holds the guest state the jump ran with) and in_runtime (0:
    // the jump came from guest code).
    FpuGuard::set_current(static_cast<FpuGuard *>(l->saved));
    l->target = target;
    longjmp(l->jb, 1);
  }
  char buf[200];
  std::snprintf(buf, sizeof buf,
                "C++ exception continuation 0x%08x: no live frame with EBP 0x%08x has a landing (ESP 0x%08x)",
                target, c->r[EBP], c->r[ESP]);
  fatal(79, buf);
}

void reset_thread() { landings().clear(); }

}  // namespace uc2rt::eh

extern "C" void uc2_land_push(GuestContext *c, UC2Landing *l) {
  std::vector<UC2Landing *> &v = uc2rt::eh::landings();
  const uint32_t esp = c->r[ESP];
  while (!v.empty() && v.back()->entry_esp <= esp) v.pop_back();
  l->entry_esp = esp;
  l->target = 0;
  l->saved = uc2rt::FpuGuard::current();
  v.push_back(l);
}

extern "C" void uc2_land_resume(GuestContext *c, UC2Landing *l) {
  const UC2FuncEntry *e = uc2rt::find_func(l->target);
  if (!e) uc2rt::indirect_miss(l->target, __builtin_return_address(0));
  e->fn(c);
}
