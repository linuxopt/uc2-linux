// The Xbox memory model. `uc2_mem` points at a 4 GiB PROT_NONE reservation
// (guest VA == offset from it). Physical RAM (64 MiB) is a memfd; guest pages
// are MAP_SHARED aliases of memfd pages, so two VAs for one PA see the same
// bytes. All of physical RAM is mapped at KERNEL_WINDOW + pa, as on the Xbox.
#pragma once
#include <cstdint>
#include <map>
#include <mutex>
#include <vector>

#include "mem/phys_alloc.h"

namespace uc2rt::mem {

constexpr uint32_t PAGE_SIZE = 0x1000;
constexpr uint32_t KERNEL_WINDOW = 0x80000000u;
constexpr uint32_t WC_WINDOW = 0xF0000000u;  // write-combined alias of physical RAM
constexpr uint32_t USER_LO = 0x00010000u;   // user range [USER_LO, KERNEL_WINDOW)
constexpr uint32_t UNMAPPED = 0xFFFFFFFFu;

struct MmioRange { const char *name; uint32_t base, size; };
// Anonymous RW scratch, not backed by physical RAM.
constexpr MmioRange MMIO_RANGES[] = {
    {"NV2A", 0xFD000000u, 16u << 20},
    {"APU", 0xFE800000u, 512u << 10},
    {"0xFEC00000", 0xFEC00000u, 4096},
    {"USB", 0xFED00000u, 4096},
    {"NIC", 0xFEF00000u, 4096},
};

// Reserves the address space, creates the memfd, maps the kernel window and
// the MMIO ranges. Failure is fatal (uc2rt::fatal). A second call is a no-op
// that returns true.
bool init(uint32_t phys_bytes = 64u << 20);
uint32_t phys_bytes();  // size of physical RAM (0 before init)

// Page-granular aliases of memfd pages: [va, va+len) -> [pa, pa+len), prot is
// PROT_* flags. unmap restores PROT_NONE (the reservation is never munmapped).
void map(uint32_t va, uint32_t pa, uint32_t len, int prot);
void unmap(uint32_t va, uint32_t len);
// Physical address of the page containing `va` plus its offset, or UNMAPPED
// (also for MMIO pages, which are not physical).
uint32_t va_to_pa(uint32_t va);

// Virtual address allocator over the user range. Committed pages come from a
// PhysAlloc, one allocation per page, and are zero-filled.
class VirtAlloc {
 public:
  explicit VirtAlloc(PhysAlloc &phys) : phys_(phys) {}
  // Reserves `bytes` (page-rounded) aligned to `align` (>= 64 KiB). hint != 0
  // asks for exactly that address (fails if taken). hint == 0 chooses the
  // highest free gap below KERNEL_WINDOW (top-down), keeping low memory free
  // for the XBE image. Returns UNMAPPED on failure.
  uint32_t reserve(uint32_t hint, uint32_t bytes, uint32_t align);
  // Commits pages in [va, va+bytes) inside one reserved region, zero-filled;
  // already committed pages just get the new protection.
  bool commit(uint32_t va, uint32_t bytes, int prot);
  // Frees the physical pages of [va, va+bytes) (the pages stay reserved).
  bool decommit(uint32_t va, uint32_t bytes);
  // Decommits everything and drops the region starting exactly at `va`.
  bool release(uint32_t va);
  // Records [va, va+bytes), already mapped by someone else (the XBE image), as
  // an untouchable region.
  bool adopt(uint32_t va, uint32_t bytes);

  // NtQueryVirtualMemory's view of `va`: the run of pages from va's page with
  // the same state and protection. A free address reports the gap up to the
  // next region (or KERNEL_WINDOW).
  struct Info {
    uint32_t base;        // page of va
    uint32_t size;        // bytes in the run
    uint32_t alloc_base;  // region base (0 when free)
    uint32_t alloc_size;  // region size (0 when free)
    enum State { Free, Reserved, Committed } state;
    bool image;           // an adopted region (the XBE image)
    int prot;             // host PROT_* of the run (committed pages)
  };
  Info query(uint32_t va) const;
  // Changes the host protection of committed pages; false when any page in
  // the range is not committed.
  bool protect(uint32_t va, uint32_t bytes, int prot);

 private:
  struct Region {
    uint32_t size;
    bool external;
    std::vector<uint32_t> pa;   // per page; UNMAPPED = not committed
    std::vector<int> prot;      // per page
  };
  Region *find_locked(uint32_t va, uint32_t bytes, uint32_t *base);
  bool free_locked(uint32_t va, uint32_t bytes);
  PhysAlloc &phys_;
  mutable std::mutex mu_;
  std::map<uint32_t, Region> regions_;  // keyed by base
};

}  // namespace uc2rt::mem
