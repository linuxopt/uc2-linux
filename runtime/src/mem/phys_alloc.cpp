#include "mem/phys_alloc.h"

#include <algorithm>

#include "mem/guest_memory.h"

namespace uc2rt::mem {

namespace {
constexpr uint32_t PAGE = 0x1000;
constexpr uint32_t FAIL = 0xFFFFFFFFu;
}  // namespace

PhysAlloc::PhysAlloc(uint32_t total_bytes) {
  if (total_bytes == 0) total_bytes = phys_bytes();
  const uint32_t pages = total_bytes / PAGE;
  used_.assign(pages, false);
  if (pages > 0) used_[0] = true;  // guard page
  hint_ = 1;
  free_pages_ = pages > 0 ? pages - 1 : 0;
}

uint32_t PhysAlloc::alloc(uint32_t bytes, uint32_t lo, uint32_t hi, uint32_t align) {
  if (bytes == 0) return FAIL;
  const uint64_t need = (uint64_t(bytes) + PAGE - 1) / PAGE;
  if (align < PAGE) align = PAGE;
  if (align & (align - 1)) return FAIL;
  std::lock_guard<std::mutex> g(mu_);
  if (need > free_pages_) return FAIL;
  const uint64_t total = used_.size();
  const uint64_t end_page = std::min<uint64_t>(total, uint64_t(hi) / PAGE);
  const uint64_t apages = align / PAGE;
  uint64_t p = std::max<uint64_t>((uint64_t(lo) + PAGE - 1) / PAGE, hint_);
  p = (p + apages - 1) / apages * apages;
  while (p + need <= end_page) {
    uint64_t k = 0;
    while (k < need && !used_[p + k]) k++;
    if (k == need) {
      for (uint64_t i = 0; i < need; i++) used_[p + i] = true;
      free_pages_ -= uint32_t(need);
      allocs_[uint32_t(p * PAGE)] = uint32_t(need * PAGE);
      while (hint_ < total && used_[hint_]) hint_++;
      return uint32_t(p * PAGE);
    }
    // Skip past the used page that stopped us, back onto the alignment grid.
    p = (p + k + 1 + apages - 1) / apages * apages;
  }
  return FAIL;
}

void PhysAlloc::free(uint32_t pa) {
  std::lock_guard<std::mutex> g(mu_);
  auto it = allocs_.find(pa);
  if (it == allocs_.end()) return;
  const uint32_t first = pa / PAGE, n = it->second / PAGE;
  for (uint32_t i = 0; i < n; i++) used_[first + i] = false;
  free_pages_ += n;
  if (first < hint_) hint_ = first;
  allocs_.erase(it);
}

uint32_t PhysAlloc::size_of(uint32_t pa) const {
  std::lock_guard<std::mutex> g(mu_);
  auto it = allocs_.find(pa);
  return it == allocs_.end() ? 0 : it->second;
}

uint32_t PhysAlloc::free_bytes() const {
  std::lock_guard<std::mutex> g(mu_);
  return free_pages_ * PAGE;
}

}  // namespace uc2rt::mem
