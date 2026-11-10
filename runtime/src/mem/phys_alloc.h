#pragma once
#include <cstdint>
#include <map>
#include <mutex>
#include <vector>

namespace uc2rt::mem {

// Page-granular first-fit allocator over physical RAM. Page 0 is reserved as
// a guard. Allocations are tracked by start PA.
class PhysAlloc {
 public:
  // total_bytes == 0 uses mem::phys_bytes().
  explicit PhysAlloc(uint32_t total_bytes = 0);
  // Contiguous `bytes` (page-rounded) with start in [lo, hi) aligned to
  // `align` (>= page); the whole block must end by `hi`. UNMAPPED
  // (0xFFFFFFFF) on failure.
  uint32_t alloc(uint32_t bytes, uint32_t lo, uint32_t hi, uint32_t align);
  void free(uint32_t pa);              // no-op for an unknown pa
  uint32_t size_of(uint32_t pa) const; // bytes, 0 for an unknown pa
  uint32_t free_bytes() const;

 private:
  mutable std::mutex mu_;
  std::vector<bool> used_;
  std::map<uint32_t, uint32_t> allocs_;  // start PA -> bytes
  uint32_t hint_ = 0;                    // every page below is used
  uint32_t free_pages_ = 0;
};

}  // namespace uc2rt::mem
