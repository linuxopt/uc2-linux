#include "mem/guest_memory.h"

#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <string>

#include <uc2rt/guest.h>

#include "log.h"

namespace uc2rt::mem {

namespace {

constexpr uint64_t GUEST_SPACE = 1ull << 32;
constexpr uint32_t NUM_PAGES = uint32_t(GUEST_SPACE / PAGE_SIZE);

struct State {
  std::mutex mu;
  bool ready = false;
  int memfd = -1;
  uint32_t phys = 0;
  std::vector<uint32_t> table;  // per guest page: PA of the page, or UNMAPPED
};

State &st() {
  static State s;
  return s;
}

[[noreturn]] void die(const char *what) {
  fatal(70, std::string(what) + ": " + std::strerror(errno));
}

void check_range(const char *what, uint32_t va, uint32_t pa, uint32_t len, bool has_pa) {
  if ((va | len | (has_pa ? pa : 0)) & (PAGE_SIZE - 1))
    fatal(70, std::string(what) + ": unaligned range");
  if (uint64_t(va) + len > GUEST_SPACE) fatal(70, std::string(what) + ": range beyond 4 GiB");
  if (has_pa && uint64_t(pa) + len > st().phys) fatal(70, std::string(what) + ": beyond physical RAM");
}

// Caller holds st().mu.
void map_locked(uint32_t va, uint32_t pa, uint32_t len, int prot) {
  State &s = st();
  void *p = mmap(uc2_mem + va, len, prot, MAP_FIXED | MAP_SHARED, s.memfd, pa);
  if (p == MAP_FAILED) die("mmap(guest pages)");
  for (uint32_t i = 0; i < len / PAGE_SIZE; i++) s.table[va / PAGE_SIZE + i] = pa + i * PAGE_SIZE;
}

}  // namespace

bool init(uint32_t phys_bytes_) {
  State &s = st();
  std::lock_guard<std::mutex> g(s.mu);
  if (s.ready) return true;
  if (phys_bytes_ == 0 || phys_bytes_ % PAGE_SIZE || phys_bytes_ > (1u << 31))
    fatal(70, "mem::init: bad physical RAM size");

  void *base = mmap(nullptr, GUEST_SPACE, PROT_NONE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (base == MAP_FAILED) die("mmap(4 GiB guest reservation)");
  s.memfd = memfd_create("uc2-guest-ram", MFD_CLOEXEC);
  if (s.memfd < 0) die("memfd_create");
  if (ftruncate(s.memfd, phys_bytes_) != 0) die("ftruncate(guest RAM)");
  uc2_mem = static_cast<uint8_t *>(base);
  s.phys = phys_bytes_;
  s.table.assign(NUM_PAGES, UNMAPPED);

  // All physical RAM at KERNEL_WINDOW + pa.
  map_locked(KERNEL_WINDOW, 0, phys_bytes_, PROT_READ | PROT_WRITE);
  // And again at WC_WINDOW + pa: the kernel's write-combined view of RAM
  // (Direct3D and the XMV decoder write GPU-bound data through it).
  map_locked(WC_WINDOW, 0, phys_bytes_, PROT_READ | PROT_WRITE);
  for (const MmioRange &r : MMIO_RANGES) {
    void *p = mmap(uc2_mem + r.base, r.size, PROT_READ | PROT_WRITE,
                   MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) die("mmap(MMIO scratch)");
    log("mmio scratch %s at 0x%08X, %u bytes", r.name, r.base, r.size);
  }
  log("guest memory: %u MiB physical, 4 GiB reserved at %p", phys_bytes_ >> 20, base);
  s.ready = true;
  return true;
}

uint32_t phys_bytes() { return st().phys; }

void map(uint32_t va, uint32_t pa, uint32_t len, int prot) {
  check_range("mem::map", va, pa, len, true);
  std::lock_guard<std::mutex> g(st().mu);
  map_locked(va, pa, len, prot);
}

void unmap(uint32_t va, uint32_t len) {
  check_range("mem::unmap", va, 0, len, false);
  State &s = st();
  std::lock_guard<std::mutex> g(s.mu);
  void *p = mmap(uc2_mem + va, len, PROT_NONE,
                 MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) die("mmap(unmap guest pages)");
  for (uint32_t i = 0; i < len / PAGE_SIZE; i++) s.table[va / PAGE_SIZE + i] = UNMAPPED;
}

uint32_t va_to_pa(uint32_t va) {
  State &s = st();
  std::lock_guard<std::mutex> g(s.mu);
  if (s.table.empty()) return UNMAPPED;
  uint32_t pa = s.table[va / PAGE_SIZE];
  return pa == UNMAPPED ? UNMAPPED : pa + (va & (PAGE_SIZE - 1));
}

// ---------------------------------------------------------------- VirtAlloc

namespace {
uint64_t round_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }
}  // namespace

uint32_t VirtAlloc::reserve(uint32_t hint, uint32_t bytes, uint32_t align) {
  if (bytes == 0) return UNMAPPED;
  const uint64_t size = round_up(bytes, PAGE_SIZE);
  if (align < 0x10000) align = 0x10000;
  if (align & (align - 1)) return UNMAPPED;  // not a power of two
  std::lock_guard<std::mutex> g(mu_);

  if (hint != 0) {
    if (hint % PAGE_SIZE || hint < USER_LO || uint64_t(hint) + size > KERNEL_WINDOW) return UNMAPPED;
    auto it = regions_.upper_bound(hint);  // first region starting after hint
    if (it != regions_.end() && it->first < uint64_t(hint) + size) return UNMAPPED;
    if (it != regions_.begin()) {
      auto prev = std::prev(it);
      if (uint64_t(prev->first) + prev->second.size > hint) return UNMAPPED;
    }
    Region r{uint32_t(size), false, std::vector<uint32_t>(size / PAGE_SIZE, UNMAPPED),
             std::vector<int>(size / PAGE_SIZE, 0)};
    regions_.emplace(hint, std::move(r));
    return hint;
  }

  // Top-down: the highest free gap below KERNEL_WINDOW that fits, keeping low
  // memory (the XBE image and its neighbours) clear.
  uint64_t gap_hi = KERNEL_WINDOW;
  auto place = [&](uint64_t gap_lo) -> uint32_t {
    if (gap_hi < gap_lo + size) return UNMAPPED;
    uint64_t cand = (gap_hi - size) & ~uint64_t(align - 1);
    if (cand < gap_lo) return UNMAPPED;
    Region r{uint32_t(size), false, std::vector<uint32_t>(size / PAGE_SIZE, UNMAPPED),
             std::vector<int>(size / PAGE_SIZE, 0)};
    regions_.emplace(uint32_t(cand), std::move(r));
    return uint32_t(cand);
  };
  for (auto it = regions_.rbegin(); it != regions_.rend(); ++it) {
    uint64_t end = uint64_t(it->first) + it->second.size;
    if (end < gap_hi) {
      uint32_t got = place(end);
      if (got != UNMAPPED) return got;
    }
    gap_hi = it->first;
  }
  return place(USER_LO);
}

VirtAlloc::Region *VirtAlloc::find_locked(uint32_t va, uint32_t bytes, uint32_t *base) {
  auto it = regions_.upper_bound(va);
  if (it == regions_.begin()) return nullptr;
  --it;
  if (uint64_t(va) + bytes > uint64_t(it->first) + it->second.size) return nullptr;
  *base = it->first;
  return &it->second;
}

bool VirtAlloc::commit(uint32_t va, uint32_t bytes, int prot) {
  if (bytes == 0) return false;
  uint64_t lo = va & ~uint64_t(PAGE_SIZE - 1), hi = round_up(uint64_t(va) + bytes, PAGE_SIZE);
  std::lock_guard<std::mutex> g(mu_);
  uint32_t base;
  Region *r = find_locked(uint32_t(lo), uint32_t(hi - lo), &base);
  if (!r || r->external || hi > uint64_t(base) + r->size) return false;
  std::vector<uint32_t> fresh;  // pages newly committed by this call, for rollback
  for (uint64_t a = lo; a < hi; a += PAGE_SIZE) {
    size_t i = (a - base) / PAGE_SIZE;
    if (r->pa[i] == UNMAPPED) {
      uint32_t p = phys_.alloc(PAGE_SIZE, 0, 0xFFFFFFFFu, PAGE_SIZE);
      if (p == UNMAPPED) {
        for (uint32_t f : fresh) {
          size_t j = f;
          unmap(base + uint32_t(j * PAGE_SIZE), PAGE_SIZE);
          phys_.free(r->pa[j]);
          r->pa[j] = UNMAPPED;
          r->prot[j] = 0;
        }
        return false;
      }
      std::memset(uc2_mem + KERNEL_WINDOW + p, 0, PAGE_SIZE);
      r->pa[i] = p;
      fresh.push_back(uint32_t(i));
    }
    r->prot[i] = prot;
    map(uint32_t(a), r->pa[i], PAGE_SIZE, prot);
  }
  return true;
}

bool VirtAlloc::free_locked(uint32_t va, uint32_t bytes) {
  uint64_t lo = va & ~uint64_t(PAGE_SIZE - 1), hi = round_up(uint64_t(va) + bytes, PAGE_SIZE);
  uint32_t base;
  Region *r = find_locked(uint32_t(lo), uint32_t(hi - lo), &base);
  if (!r || r->external || hi > uint64_t(base) + r->size) return false;
  for (uint64_t a = lo; a < hi; a += PAGE_SIZE) {
    size_t i = (a - base) / PAGE_SIZE;
    if (r->pa[i] == UNMAPPED) continue;
    unmap(uint32_t(a), PAGE_SIZE);
    phys_.free(r->pa[i]);
    r->pa[i] = UNMAPPED;
    r->prot[i] = 0;
  }
  return true;
}

bool VirtAlloc::decommit(uint32_t va, uint32_t bytes) {
  if (bytes == 0) return false;
  std::lock_guard<std::mutex> g(mu_);
  return free_locked(va, bytes);
}

bool VirtAlloc::release(uint32_t va) {
  std::lock_guard<std::mutex> g(mu_);
  auto it = regions_.find(va);
  if (it == regions_.end() || it->second.external) return false;
  free_locked(va, it->second.size);
  regions_.erase(it);
  return true;
}

VirtAlloc::Info VirtAlloc::query(uint32_t va) const {
  const uint32_t page = va & ~(PAGE_SIZE - 1);
  std::lock_guard<std::mutex> g(mu_);
  Info inf{page, 0, 0, 0, Info::Free, false, 0};
  auto it = regions_.upper_bound(page);
  const uint64_t next = it == regions_.end() ? KERNEL_WINDOW : it->first;
  if (it != regions_.begin()) {
    auto r = std::prev(it);
    const uint64_t end = uint64_t(r->first) + r->second.size;
    if (page < end) {
      const Region &rg = r->second;
      inf.alloc_base = r->first;
      inf.alloc_size = rg.size;
      if (rg.external) {
        inf.state = Info::Committed;
        inf.image = true;
        inf.prot = PROT_READ | PROT_WRITE;
        inf.size = uint32_t(end - page);
        return inf;
      }
      size_t i = (page - r->first) / PAGE_SIZE;
      const bool c = rg.pa[i] != UNMAPPED;
      const int pr = rg.prot[i];
      inf.state = c ? Info::Committed : Info::Reserved;
      inf.prot = c ? pr : 0;
      size_t j = i;
      while (j < rg.pa.size() && (rg.pa[j] != UNMAPPED) == c && (!c || rg.prot[j] == pr)) j++;
      inf.size = uint32_t((j - i) * PAGE_SIZE);
      return inf;
    }
  }
  inf.size = uint32_t(next - page);
  return inf;
}

bool VirtAlloc::protect(uint32_t va, uint32_t bytes, int prot) {
  if (bytes == 0) return false;
  uint64_t lo = va & ~uint64_t(PAGE_SIZE - 1), hi = round_up(uint64_t(va) + bytes, PAGE_SIZE);
  std::lock_guard<std::mutex> g(mu_);
  uint32_t base;
  Region *r = find_locked(uint32_t(lo), uint32_t(hi - lo), &base);
  if (!r || r->external) return false;
  for (uint64_t a = lo; a < hi; a += PAGE_SIZE)
    if (r->pa[(a - base) / PAGE_SIZE] == UNMAPPED) return false;
  for (uint64_t a = lo; a < hi; a += PAGE_SIZE) {
    size_t i = (a - base) / PAGE_SIZE;
    r->prot[i] = prot;
    map(uint32_t(a), r->pa[i], PAGE_SIZE, prot);
  }
  return true;
}

bool VirtAlloc::adopt(uint32_t va, uint32_t bytes) {
  if (bytes == 0 || va % PAGE_SIZE || va < USER_LO) return false;
  uint64_t size = round_up(bytes, PAGE_SIZE);
  if (uint64_t(va) + size > KERNEL_WINDOW) return false;
  std::lock_guard<std::mutex> g(mu_);
  auto it = regions_.upper_bound(va);
  if (it != regions_.end() && it->first < uint64_t(va) + size) return false;
  if (it != regions_.begin()) {
    auto prev = std::prev(it);
    if (uint64_t(prev->first) + prev->second.size > va) return false;
  }
  regions_.emplace(va, Region{uint32_t(size), true, {}, {}});
  return true;
}

}  // namespace uc2rt::mem
