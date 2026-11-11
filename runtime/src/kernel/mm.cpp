// The memory manager and pool exports (Task 7).
//
// - Contiguous and system memory comes from the physical allocator and is
//   addressed through the kernel window (KERNEL_WINDOW + physical address),
//   as on the Xbox.
// - Virtual memory (NtAllocateVirtualMemory) is the user range managed by
//   mem::VirtAlloc. Committed pages are zero-filled (MEM_NOZERO is honoured
//   by zeroing anyway, which the caller cannot tell apart).
// - The pool (ExAllocatePoolWithTag) carves power-of-two blocks from 64 KiB
//   kernel-window chunks; bigger requests take whole pages.
// - Xbox page protections map to host ones: NOACCESS -> none, READONLY /
//   EXECUTE / EXECUTE_READ -> read, everything else -> read/write. The exact
//   value the guest set is remembered per page for the query exports.
#include <sys/mman.h>

#include <cstring>
#include <map>
#include <mutex>
#include <vector>

#include "cpu/thread.h"
#include "kernel/dispatch.h"
#include "kernel/objects.h"
#include "mem/guest_memory.h"

using namespace uc2rt;
using namespace uc2rt::kernel;
using mem::KERNEL_WINDOW;
using mem::PAGE_SIZE;
using mem::UNMAPPED;

namespace {

constexpr uint32_t STATUS_NO_MEMORY = 0xC0000017u, STATUS_CONFLICTING_ADDRESSES = 0xC0000018u,
                   STATUS_MEMORY_NOT_ALLOCATED = 0xC00000A0u, STATUS_INVALID_PAGE_PROTECTION = 0xC0000045u;
constexpr uint32_t MEM_COMMIT = 0x1000, MEM_RESERVE = 0x2000, MEM_DECOMMIT = 0x4000, MEM_RELEASE = 0x8000,
                   MEM_FREE = 0x10000, MEM_PRIVATE = 0x20000, MEM_RESET = 0x80000, MEM_TOP_DOWN = 0x100000,
                   MEM_NOZERO = 0x800000, MEM_IMAGE = 0x1000000;
constexpr uint32_t PAGE_NOACCESS = 0x01, PAGE_READONLY = 0x02, PAGE_READWRITE = 0x04, PAGE_EXECUTE = 0x10,
                   PAGE_EXECUTE_READ = 0x20, PAGE_EXECUTE_READWRITE = 0x40, PAGE_TYPE_MASK = 0xFF,
                   PAGE_FLAGS_MASK = 0x700;  // GUARD | NOCACHE | WRITECOMBINE

std::mutex &g_mu = *new std::mutex;
std::map<uint32_t, uint32_t> &g_page_prot = *new std::map<uint32_t, uint32_t>;  // page VA -> Xbox protect
std::map<uint32_t, uint32_t> &g_persist = *new std::map<uint32_t, uint32_t>;    // persisted VA -> bytes
uint32_t g_gpu_instance = 0;

mem::PhysAlloc &phys() {
  mem::PhysAlloc *p = thread::phys_alloc();
  if (!p) fatal(74, "memory manager used before boot set up the allocators");
  return *p;
}
mem::VirtAlloc &virt() {
  mem::VirtAlloc *v = thread::virt_alloc();
  if (!v) fatal(74, "memory manager used before boot set up the allocators");
  return *v;
}

bool valid_protect(uint32_t p) {
  const uint32_t t = p & PAGE_TYPE_MASK;
  if (p & ~(PAGE_TYPE_MASK | PAGE_FLAGS_MASK)) return false;
  return t == PAGE_NOACCESS || t == PAGE_READONLY || t == PAGE_READWRITE || t == PAGE_EXECUTE ||
         t == PAGE_EXECUTE_READ || t == PAGE_EXECUTE_READWRITE || t == 0x08 /*WRITECOPY*/ ||
         t == 0x80 /*EXECUTE_WRITECOPY*/;
}

int host_prot(uint32_t p) {
  switch (p & PAGE_TYPE_MASK) {
    case PAGE_NOACCESS: return PROT_NONE;
    case PAGE_READONLY:
    case PAGE_EXECUTE:
    case PAGE_EXECUTE_READ: return PROT_READ;
    default: return PROT_READ | PROT_WRITE;
  }
}

uint32_t xbox_prot_of_host(int hp) {
  if (hp == PROT_NONE) return PAGE_NOACCESS;
  if (!(hp & PROT_WRITE)) return PAGE_READONLY;
  return PAGE_READWRITE;
}

void remember_prot(uint32_t va, uint32_t bytes, uint32_t prot) {
  std::lock_guard<std::mutex> lk(g_mu);
  for (uint64_t a = va & ~(PAGE_SIZE - 1); a < uint64_t(va) + bytes; a += PAGE_SIZE) g_page_prot[uint32_t(a)] = prot;
}
// Drops the recorded protection of freed pages. Kernel-window pages that
// MmSetAddressProtect made read-only or inaccessible get their read-write
// mapping back: the physical pages go to the next allocation, which the
// runtime zeroes.
void forget_prot(uint32_t va, uint32_t bytes) {
  std::vector<uint32_t> restore;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    const auto lo = g_page_prot.lower_bound(va & ~(PAGE_SIZE - 1)), hi = g_page_prot.lower_bound(va + bytes);
    for (auto it = lo; it != hi; ++it)
      if (it->first >= KERNEL_WINDOW && host_prot(it->second) != (PROT_READ | PROT_WRITE)) restore.push_back(it->first);
    g_page_prot.erase(lo, hi);
  }
  for (uint32_t p : restore) mem::map(p, p - KERNEL_WINDOW, PAGE_SIZE, PROT_READ | PROT_WRITE);
}

uint32_t contiguous(uint32_t bytes, uint32_t lo, uint32_t hi_inclusive, uint32_t align, uint32_t prot) {
  if (bytes == 0) return 0;
  const uint64_t hi = std::min<uint64_t>(uint64_t(hi_inclusive) + 1, mem::phys_bytes());
  if (align < PAGE_SIZE) align = PAGE_SIZE;
  if (align & (align - 1)) return 0;
  const uint32_t pa = phys().alloc(bytes, lo, uint32_t(hi), align);
  if (pa == UNMAPPED) return 0;
  const uint32_t va = KERNEL_WINDOW + pa;
  std::memset(uc2_mem + va, 0, (bytes + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1));
  remember_prot(va, bytes, prot);
  return va;
}

// ---- Pool ----------------------------------------------------------------------
constexpr uint32_t POOL_CHUNK = 0x10000, POOL_MIN = 16, POOL_MAX_SMALL = 2048;
std::vector<uint32_t> *const g_pool_free = new std::vector<uint32_t>[8];  // classes 16..2048
std::map<uint32_t, uint32_t> &g_pool = *new std::map<uint32_t, uint32_t>;  // block VA -> class bytes (0: pages)

unsigned pool_class(uint32_t n) {
  unsigned c = 0;
  for (uint32_t s = POOL_MIN; s < n; s <<= 1) c++;
  return c;
}

}  // namespace

namespace uc2rt::kernel {

// The pool, also used by other exports that hand out kernel memory.
uint32_t pool_alloc(uint32_t bytes) {
  if (bytes == 0) bytes = 1;
  std::lock_guard<std::mutex> lk(g_mu);
  if (bytes > POOL_MAX_SMALL) {
    const uint32_t pa = phys().alloc(bytes, 0, mem::phys_bytes(), PAGE_SIZE);
    if (pa == UNMAPPED) return 0;
    g_pool[KERNEL_WINDOW + pa] = 0;
    return KERNEL_WINDOW + pa;
  }
  const unsigned c = pool_class(bytes);
  const uint32_t size = POOL_MIN << c;
  std::vector<uint32_t> &freelist = g_pool_free[c];
  if (freelist.empty()) {
    const uint32_t pa = phys().alloc(POOL_CHUNK, 0, mem::phys_bytes(), PAGE_SIZE);
    if (pa == UNMAPPED) return 0;
    for (uint32_t off = POOL_CHUNK; off > 0; off -= size) freelist.push_back(KERNEL_WINDOW + pa + off - size);
  }
  const uint32_t va = freelist.back();
  freelist.pop_back();
  g_pool[va] = size;
  std::memset(uc2_mem + va, 0, size);
  return va;
}

bool pool_free(uint32_t va) {
  std::lock_guard<std::mutex> lk(g_mu);
  auto it = g_pool.find(va);
  if (it == g_pool.end()) return false;
  if (it->second == 0) phys().free(va - KERNEL_WINDOW);
  else g_pool_free[pool_class(it->second)].push_back(va);
  g_pool.erase(it);
  return true;
}

uint32_t pool_size(uint32_t va) {
  std::lock_guard<std::mutex> lk(g_mu);
  auto it = g_pool.find(va);
  if (it == g_pool.end()) return 0;
  return it->second ? it->second : phys().size_of(va - KERNEL_WINDOW);
}

}  // namespace uc2rt::kernel

// ExAllocatePoolWithTag(SIZE_T NumberOfBytes, ULONG Tag)
UC2_KERNEL(ExAllocatePoolWithTag) { return pool_alloc(a[0]); }

// ExFreePool(PVOID P)
UC2_KERNEL(ExFreePool) {
  if (!pool_free(a[0])) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "ExFreePool of 0x%08x, which is not a pool block", a[0]);
    fatal(74, buf);  // KeBugCheck(BAD_POOL_CALLER) on the Xbox
  }
  return 0;
}

// ExQueryPoolBlockSize(PVOID PoolBlock)
UC2_KERNEL(ExQueryPoolBlockSize) { return pool_size(a[0]); }

// MmAllocateContiguousMemory(SIZE_T NumberOfBytes): page-aligned, anywhere.
UC2_KERNEL(MmAllocateContiguousMemory) {
  return contiguous(a[0], 0, mem::phys_bytes() - 1, PAGE_SIZE, PAGE_READWRITE);
}

// MmAllocateContiguousMemoryEx(SIZE_T NumberOfBytes, ULONG_PTR LowestAcceptableAddress,
//   ULONG_PTR HighestAcceptableAddress, ULONG_PTR Alignment, ULONG Protect)
UC2_KERNEL(MmAllocateContiguousMemoryEx) {
  if (!valid_protect(a[4])) return 0;
  return contiguous(a[0], a[1], a[2], a[3], a[4]);
}

// MmFreeContiguousMemory(PVOID BaseAddress)
UC2_KERNEL(MmFreeContiguousMemory) {
  const uint32_t va = a[0];
  if (va < KERNEL_WINDOW || !phys().size_of(va - KERNEL_WINDOW)) {
    log("MmFreeContiguousMemory(0x%08x): not a contiguous allocation", va);
    return 0;
  }
  forget_prot(va, phys().size_of(va - KERNEL_WINDOW));
  phys().free(va - KERNEL_WINDOW);
  return 0;
}

// MmAllocateSystemMemory(SIZE_T NumberOfBytes, ULONG Protect)
UC2_KERNEL(MmAllocateSystemMemory) {
  if (!valid_protect(a[1])) return 0;
  return contiguous(a[0], 0, mem::phys_bytes() - 1, PAGE_SIZE, a[1]);
}

// MmFreeSystemMemory(PVOID BaseAddress, SIZE_T NumberOfBytes): pages freed.
UC2_KERNEL(MmFreeSystemMemory) {
  const uint32_t va = a[0];
  if (va < KERNEL_WINDOW) return 0;
  const uint32_t n = phys().size_of(va - KERNEL_WINDOW);
  if (!n) return 0;
  forget_prot(va, n);
  phys().free(va - KERNEL_WINDOW);
  return n / PAGE_SIZE;
}

// MmCreateKernelStack(SIZE_T NumberOfBytes, BOOLEAN DebuggerThread): the stack
// base (its highest address); the block below it is the stack.
UC2_KERNEL(MmCreateKernelStack) {
  const uint32_t bytes = (a[0] + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
  const uint32_t va = contiguous(bytes, 0, mem::phys_bytes() - 1, PAGE_SIZE, PAGE_READWRITE);
  return va ? va + bytes : 0;
}

// MmDeleteKernelStack(PVOID KernelStackBase, PVOID KernelStackLimit)
UC2_KERNEL(MmDeleteKernelStack) {
  const uint32_t limit = a[1];
  if (limit >= KERNEL_WINDOW && phys().size_of(limit - KERNEL_WINDOW)) {
    forget_prot(limit, a[0] - limit);
    phys().free(limit - KERNEL_WINDOW);
  }
  return 0;
}

// MmClaimGpuInstanceMemory(SIZE_T NumberOfBytes, OUT SIZE_T *NumberOfPaddingBytes)
// The NV2A's instance memory is the top 64 KiB of physical RAM on a retail
// Xbox. It is reserved on first use; the result is the address just past it
// (in the kernel window) and there is no padding on a 64 MiB console.
UC2_KERNEL(MmClaimGpuInstanceMemory) {
  constexpr uint32_t INSTANCE = 0x10000;
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_gpu_instance) {
    const uint32_t top = mem::phys_bytes();
    const uint32_t pa = phys().alloc(INSTANCE, top - INSTANCE, top, PAGE_SIZE);
    if (pa == UNMAPPED) fatal(74, "MmClaimGpuInstanceMemory: the top 64 KiB of RAM is already in use");
    g_gpu_instance = KERNEL_WINDOW + top;
    log("MmClaimGpuInstanceMemory(0x%x): instance memory 0x%08x-0x%08x", a[0], KERNEL_WINDOW + pa,
        g_gpu_instance - 1);
  }
  if (a[1]) M32(a[1]) = 0;
  return g_gpu_instance;
}

// MmGetPhysicalAddress(PVOID BaseAddress)
UC2_KERNEL(MmGetPhysicalAddress) {
  const uint32_t pa = mem::va_to_pa(a[0]);
  if (pa == UNMAPPED) {
    log("MmGetPhysicalAddress(0x%08x): not mapped to RAM", a[0]);
    return 0;
  }
  return pa;
}

// MmLockUnlockBufferPages(PVOID, SIZE_T, BOOLEAN) / MmLockUnlockPhysicalPage(ULONG_PTR, BOOLEAN):
// guest memory is never paged out, so every page is always locked.
UC2_KERNEL(MmLockUnlockBufferPages) { return 0; }
UC2_KERNEL(MmLockUnlockPhysicalPage) { return 0; }

// MmPersistContiguousMemory(PVOID BaseAddress, SIZE_T NumberOfBytes, BOOLEAN Persist): keeps memory
// across a title reboot. The runtime does not reboot titles; the request is recorded.
UC2_KERNEL(MmPersistContiguousMemory) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (a[2] & 0xFF) g_persist[a[0]] = a[1];
  else g_persist.erase(a[0]);
  return 0;
}

// MmQueryAddressProtect(PVOID VirtualAddress): 0 when not mapped.
UC2_KERNEL(MmQueryAddressProtect) {
  const uint32_t page = a[0] & ~(PAGE_SIZE - 1);
  {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_page_prot.find(page);
    if (it != g_page_prot.end()) return it->second;
  }
  if (a[0] >= KERNEL_WINDOW) return mem::va_to_pa(a[0]) != UNMAPPED ? PAGE_READWRITE : 0;
  const auto inf = virt().query(a[0]);
  return inf.state == mem::VirtAlloc::Info::Committed ? xbox_prot_of_host(inf.prot) : 0;
}

// MmSetAddressProtect(PVOID BaseAddress, ULONG NumberOfBytes, ULONG NewProtect)
UC2_KERNEL(MmSetAddressProtect) {
  if (!valid_protect(a[2])) return 0;
  const uint32_t va = a[0], n = a[1];
  if (va >= KERNEL_WINDOW) {
    for (uint64_t p = va & ~(PAGE_SIZE - 1); p < uint64_t(va) + n; p += PAGE_SIZE)
      mem::map(uint32_t(p), uint32_t(p) - KERNEL_WINDOW, PAGE_SIZE, host_prot(a[2]));
  } else if (!virt().protect(va, n, host_prot(a[2]))) {
    log("MmSetAddressProtect(0x%08x, 0x%x): not committed", va, n);
    return 0;
  }
  remember_prot(va, n, a[2]);
  return 0;
}

// MmQueryAllocationSize(PVOID BaseAddress)
UC2_KERNEL(MmQueryAllocationSize) {
  const uint32_t va = a[0];
  if (va >= KERNEL_WINDOW) return phys().size_of(va - KERNEL_WINDOW);
  const auto inf = virt().query(va);
  return inf.alloc_base == va ? inf.alloc_size : 0;
}

// MmQueryStatistics(PMM_STATISTICS): Length must be sizeof(MM_STATISTICS) = 36.
UC2_KERNEL(MmQueryStatistics) {
  const uint32_t s = a[0];
  if (!s || M32(s) != 36) return STATUS_INVALID_PARAMETER;
  const uint32_t total = mem::phys_bytes() / PAGE_SIZE, avail = phys().free_bytes() / PAGE_SIZE;
  M32(s + 4) = total;
  M32(s + 8) = avail;
  M32(s + 12) = (total - avail) * PAGE_SIZE;  // VirtualMemoryBytesCommitted
  M32(s + 16) = 0;                            // VirtualMemoryBytesReserved (not tracked)
  M32(s + 20) = 0;                            // CachePagesCommitted
  M32(s + 24) = 0;                            // PoolPagesCommitted
  M32(s + 28) = 0;                            // StackPagesCommitted
  M32(s + 32) = 0;                            // ImagePagesCommitted
  return STATUS_SUCCESS;
}

// NtAllocateVirtualMemory(IN OUT PVOID *BaseAddress, ULONG_PTR ZeroBits, IN OUT PSIZE_T RegionSize,
//   ULONG AllocationType, ULONG Protect)
UC2_KERNEL(NtAllocateVirtualMemory) {
  const uint32_t pbase = a[0], psize = a[2], type = a[3], prot = a[4];
  if (!pbase || !psize) return STATUS_INVALID_PARAMETER;
  if (!(type & (MEM_COMMIT | MEM_RESERVE | MEM_RESET)) || (type & ~(MEM_COMMIT | MEM_RESERVE | MEM_RESET |
                                                                      MEM_TOP_DOWN | MEM_NOZERO)))
    return STATUS_INVALID_PARAMETER;
  if (!valid_protect(prot)) return STATUS_INVALID_PAGE_PROTECTION;
  uint32_t base = M32(pbase), size = M32(psize);
  if (size == 0) return STATUS_INVALID_PARAMETER;
  if (type & MEM_RESET) return STATUS_SUCCESS;  // contents may be discarded; keeping them is allowed
  mem::VirtAlloc &v = virt();
  if ((type & MEM_RESERVE) || base == 0) {
    // Reservations start on a 64 KiB boundary and cover [base, base + size).
    const uint32_t lo = base & ~0xFFFFu;
    const uint64_t hi = (uint64_t(base) + size + PAGE_SIZE - 1) & ~uint64_t(PAGE_SIZE - 1);
    if (hi > KERNEL_WINDOW) return STATUS_INVALID_PARAMETER;
    const uint32_t got = v.reserve(lo, uint32_t(hi - lo), 0x10000);
    if (got == UNMAPPED) return base ? STATUS_CONFLICTING_ADDRESSES : STATUS_NO_MEMORY;
    base = got;
    size = uint32_t(hi - lo);
    if (type & MEM_COMMIT) {
      if (!v.commit(base, size, host_prot(prot))) {
        v.release(base);
        return STATUS_NO_MEMORY;
      }
      remember_prot(base, size, prot);
    }
  } else {
    const uint32_t lo = base & ~(PAGE_SIZE - 1);
    const uint32_t hi = uint32_t((uint64_t(base) + size + PAGE_SIZE - 1) & ~uint64_t(PAGE_SIZE - 1));
    const auto inf = v.query(lo);
    if (inf.state == mem::VirtAlloc::Info::Free) return STATUS_CONFLICTING_ADDRESSES;
    if (!v.commit(lo, hi - lo, host_prot(prot))) return STATUS_NO_MEMORY;
    remember_prot(lo, hi - lo, prot);
    base = lo;
    size = hi - lo;
  }
  M32(pbase) = base;
  M32(psize) = size;
  return STATUS_SUCCESS;
}

// NtFreeVirtualMemory(IN OUT PVOID *BaseAddress, IN OUT PSIZE_T RegionSize, ULONG FreeType)
UC2_KERNEL(NtFreeVirtualMemory) {
  const uint32_t pbase = a[0], psize = a[1], type = a[2];
  if (!pbase || !psize || (type != MEM_DECOMMIT && type != MEM_RELEASE)) return STATUS_INVALID_PARAMETER;
  uint32_t base = M32(pbase), size = M32(psize);
  mem::VirtAlloc &v = virt();
  const auto inf = v.query(base);
  if (inf.state == mem::VirtAlloc::Info::Free) return STATUS_MEMORY_NOT_ALLOCATED;
  if (type == MEM_RELEASE) {
    if (size != 0 || base != inf.alloc_base) return STATUS_INVALID_PARAMETER;
    size = inf.alloc_size;
    if (!v.release(base)) return STATUS_MEMORY_NOT_ALLOCATED;
  } else {
    if (size == 0) {
      base = inf.alloc_base;
      size = inf.alloc_size;
    } else {
      const uint32_t lo = base & ~(PAGE_SIZE - 1);
      size = uint32_t(((uint64_t(base) + size + PAGE_SIZE - 1) & ~uint64_t(PAGE_SIZE - 1)) - lo);
      base = lo;
    }
    if (!v.decommit(base, size)) return STATUS_MEMORY_NOT_ALLOCATED;
  }
  forget_prot(base, size);
  M32(pbase) = base;
  M32(psize) = size;
  return STATUS_SUCCESS;
}

// NtQueryVirtualMemory(PVOID BaseAddress, OUT PMEMORY_BASIC_INFORMATION)
UC2_KERNEL(NtQueryVirtualMemory) {
  const uint32_t va = a[0], out = a[1];
  if (va >= KERNEL_WINDOW || va < mem::USER_LO) return STATUS_INVALID_PARAMETER;
  const auto inf = virt().query(va);
  M32(out + 0) = inf.base;
  M32(out + 4) = inf.alloc_base;
  uint32_t aprot = 0, prot = 0;
  if (inf.state != mem::VirtAlloc::Info::Free) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_page_prot.find(inf.alloc_base);
    aprot = it != g_page_prot.end() ? it->second : PAGE_READWRITE;
    auto pt = g_page_prot.find(inf.base);
    prot = inf.state == mem::VirtAlloc::Info::Committed
               ? (pt != g_page_prot.end() ? pt->second : xbox_prot_of_host(inf.prot))
               : 0;
  }
  M32(out + 8) = aprot;
  M32(out + 12) = inf.size;
  M32(out + 16) = inf.state == mem::VirtAlloc::Info::Free       ? MEM_FREE
                  : inf.state == mem::VirtAlloc::Info::Reserved ? MEM_RESERVE
                                                                : MEM_COMMIT;
  M32(out + 20) = prot;
  M32(out + 24) = inf.state == mem::VirtAlloc::Info::Free ? 0 : (inf.image ? MEM_IMAGE : MEM_PRIVATE);
  return STATUS_SUCCESS;
}
