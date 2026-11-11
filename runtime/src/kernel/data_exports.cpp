// KDATA objects (data exports of the kernel) and the thunk table.
//
// Every data export the XBE imports gets a runtime-owned object in the kernel
// window (physical RAM mapped at KERNEL_WINDOW + pa), zero-filled at its
// documented size (or the UC2_KDATA size override). The tasks that own a
// family register the real contents with UC2_KDATA; this file only holds the
// mechanism.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

#include "kernel/dispatch.h"
#include "mem/guest_memory.h"

namespace uc2rt::kernel {

uint32_t kdata_size(uint32_t ord);
KDataInit kdata_init_fn(uint32_t ord);

namespace {
std::mutex g_mu;
mem::PhysAlloc *g_phys = nullptr;
std::map<uint32_t, uint32_t> g_kdata_va;  // ordinal -> guest VA
}  // namespace

void init(mem::PhysAlloc &phys) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_phys = &phys;
}

mem::PhysAlloc *phys_alloc() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_phys;
}

uint32_t kdata_va(uint32_t ord) {
  std::lock_guard<std::mutex> lk(g_mu);
  auto it = g_kdata_va.find(ord);
  return it == g_kdata_va.end() ? 0 : it->second;
}

void init_thunks(const Uc2Xbe *x) {
  Uc2XbeInfo info;
  uc2xbe_info(x, &info);
  std::vector<uint32_t> ords(info.n_imports);
  for (uint32_t i = 0; i < info.n_imports; i++) ords[i] = uc2xbe_import(x, i);
  init_thunks(info.kernel_thunk, ords.data(), ords.size());
}

void init_thunks(uint32_t thunk_va, const uint32_t *ords, size_t n) {
  // Initializers run after the lock is released, so they may call kdata_va().
  struct Pending { KDataInit fn; uint32_t va, size; };
  std::vector<Pending> pending;
  {
  std::lock_guard<std::mutex> lk(g_mu);
  // Validate first, and size the objects still to be allocated.
  std::vector<uint32_t> fresh;  // data ordinals without an object yet
  uint32_t total = 0;
  for (size_t i = 0; i < n; i++) {
    const ExportInfo *e = find_export(ords[i]);
    if (!e) {
      char buf[128];
      std::snprintf(buf, sizeof buf, "the XBE imports kernel ordinal %u (thunk slot %zu), which is not in the export table",
                    ords[i], i);
      fatal(73, buf);
    }
    if (e->is_data && !g_kdata_va.count(e->ord) &&
        std::find(fresh.begin(), fresh.end(), e->ord) == fresh.end()) {
      fresh.push_back(e->ord);
      total += (kdata_size(e->ord) + 15u) & ~15u;
    }
  }
  if (!fresh.empty()) {
    if (!g_phys) fatal(74, "kernel::init was not called before init_thunks");
    const uint32_t span = (total + mem::PAGE_SIZE - 1) & ~(mem::PAGE_SIZE - 1);
    uint32_t pa = g_phys->alloc(span, 0, mem::phys_bytes(), mem::PAGE_SIZE);
    if (pa == mem::UNMAPPED) fatal(74, "no physical memory for the kernel data objects");
    std::memset(uc2_mem + mem::KERNEL_WINDOW + pa, 0, span);
    uint32_t off = 0;
    for (uint32_t ord : fresh) {
      const uint32_t size = kdata_size(ord);
      const uint32_t va = mem::KERNEL_WINDOW + pa + off;
      g_kdata_va[ord] = va;
      off += (size + 15u) & ~15u;
      if (const ExportInfo *e = find_export(ord))
        log("kernel data %s at 0x%08x (%u bytes)%s", e->name, va, size, kdata_init_fn(ord) ? "" : ", zeros");
      if (KDataInit init = kdata_init_fn(ord)) pending.push_back({init, va, size});
    }
  }
  for (size_t i = 0; i < n; i++) {
    const ExportInfo *e = find_export(ords[i]);
    M32(thunk_va + 4u * uint32_t(i)) = e->is_data ? g_kdata_va[e->ord] : sentinel_for(e->ord);
  }
  }
  for (const Pending &p : pending) p.fn(uc2_mem + p.va, p.va, p.size);
}

}  // namespace uc2rt::kernel
