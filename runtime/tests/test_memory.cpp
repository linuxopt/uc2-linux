#include <catch2/catch_test_macros.hpp>

#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstring>
#include <vector>

#include <uc2rt/uc2fs_test.h>

#include "mem/guest_memory.h"
#include "mem/xbe_loader.h"

extern uint8_t *uc2_mem;

using namespace uc2rt::mem;

namespace {
struct Env {
  Env() { REQUIRE(init()); }
};
const Env &env() { static Env e; return e; }
}  // namespace

TEST_CASE("alias", "[mem]") {
  env();
  PhysAlloc phys;
  VirtAlloc virt(phys);
  uint32_t va = virt.reserve(0, 0x4000, 0x10000);
  REQUIRE(va != UNMAPPED);
  REQUIRE(va >= USER_LO);
  REQUIRE(va + 0x4000 <= KERNEL_WINDOW);
  REQUIRE(virt.commit(va, 0x4000, PROT_READ | PROT_WRITE));
  uint32_t pa = va_to_pa(va + 0x1234);
  REQUIRE(pa != UNMAPPED);
  REQUIRE((pa & 0xFFF) == 0x234);
  uc2_mem[va + 0x1234] = 0xAB;
  REQUIRE(uc2_mem[KERNEL_WINDOW + pa] == 0xAB);
  // And the other way round.
  uc2_mem[KERNEL_WINDOW + pa + 1] = 0xCD;
  REQUIRE(uc2_mem[va + 0x1235] == 0xCD);
  // Two VAs aliasing one PA see the same bytes.
  uint32_t va2 = virt.reserve(0, 0x1000, 0x10000);
  REQUIRE(va2 != UNMAPPED);
  map(va2, pa & ~0xFFFu, 0x1000, PROT_READ | PROT_WRITE);
  REQUIRE(uc2_mem[va2 + 0x234] == 0xAB);
  unmap(va2, 0x1000);
  REQUIRE(va_to_pa(va2) == UNMAPPED);
  // Kernel window and MMIO.
  REQUIRE(va_to_pa(KERNEL_WINDOW + 0x5000) == 0x5000);
  REQUIRE(va_to_pa(0xFD000000u) == UNMAPPED);
  uc2_mem[0xFD000010u] = 5;  // MMIO scratch is writable
  REQUIRE(uc2_mem[0xFD000010u] == 5);
  REQUIRE(virt.release(va));
  REQUIRE(virt.release(va2));
}

TEST_CASE("virt commit decommit release", "[mem]") {
  env();
  PhysAlloc phys;
  const uint32_t before = phys.free_bytes();
  VirtAlloc virt(phys);
  uint32_t va = virt.reserve(0, 0x3000, 0x10000);
  REQUIRE(va != UNMAPPED);
  REQUIRE(phys.free_bytes() == before);  // reserve takes no physical pages
  REQUIRE(va_to_pa(va) == UNMAPPED);
  REQUIRE_FALSE(virt.commit(va, 0x4000, PROT_READ | PROT_WRITE));  // beyond region
  REQUIRE(virt.commit(va, 0x3000, PROT_READ | PROT_WRITE));
  REQUIRE(phys.free_bytes() == before - 0x3000);
  std::memset(uc2_mem + va, 0x5A, 0x3000);
  REQUIRE(virt.decommit(va + 0x1000, 0x1000));
  REQUIRE(phys.free_bytes() == before - 0x2000);
  REQUIRE(va_to_pa(va + 0x1000) == UNMAPPED);
  REQUIRE(va_to_pa(va) != UNMAPPED);
  REQUIRE(virt.commit(va + 0x1000, 0x1000, PROT_READ | PROT_WRITE));
  for (uint32_t i = 0; i < 0x1000; i++) REQUIRE(uc2_mem[va + 0x1000 + i] == 0);  // zero-filled
  REQUIRE_FALSE(virt.release(va + 0x1000));  // not a region base
  REQUIRE(virt.release(va));
  REQUIRE(phys.free_bytes() == before);
  REQUIRE(va_to_pa(va) == UNMAPPED);
  // Fixed hint: exact address, and not twice.
  REQUIRE(virt.reserve(0x20000000, 0x2000, 0x10000) == 0x20000000);
  REQUIRE(virt.reserve(0x20001000, 0x1000, 0x1000) == UNMAPPED);
  REQUIRE(virt.reserve(0x7FFFF000, 0x2000, 0x1000) == UNMAPPED);  // crosses the kernel window
  REQUIRE(virt.adopt(0x10000, 0x2000));
  REQUIRE(virt.reserve(0x11000, 0x1000, 0x1000) == UNMAPPED);
}

TEST_CASE("contiguous", "[mem]") {
  env();
  PhysAlloc phys;
  uint32_t a = phys.alloc(3 * 4096, 0x1000000, 0x2000000, 0x10000);
  REQUIRE(a != UNMAPPED);
  REQUIRE((a & 0xFFF) == 0);
  REQUIRE((a & 0xFFFF) == 0);
  REQUIRE(a >= 0x1000000);
  REQUIRE(a + 3 * 4096 <= 0x2000000);
  REQUIRE(phys.size_of(a) == 3 * 4096);
  uint32_t b = phys.alloc(3 * 4096, 0x1000000, 0x2000000, 0x10000);
  REQUIRE(b != UNMAPPED);
  REQUIRE((b & 0xFFFF) == 0);
  REQUIRE((b + 3 * 4096 <= a || a + 3 * 4096 <= b));
  phys.free(a);
  REQUIRE(phys.size_of(a) == 0);
  REQUIRE(phys.alloc(3 * 4096, 0x1000000, 0x2000000, 0x10000) == a);
  // Unaligned byte counts round up; page 0 is never handed out.
  uint32_t c = phys.alloc(1, 0, 0xFFFFFFFFu, 0);
  REQUIRE(c != UNMAPPED);
  REQUIRE(c != 0);
  REQUIRE(phys.size_of(c) == 4096);
}

TEST_CASE("exhaustion", "[mem]") {
  env();
  PhysAlloc phys;
  const uint32_t free0 = phys.free_bytes();
  REQUIRE(phys.alloc(free0 + 4096, 0, 0xFFFFFFFFu, 4096) == UNMAPPED);
  REQUIRE(phys.free_bytes() == free0);
  uint32_t all = phys.alloc(free0, 0, 0xFFFFFFFFu, 4096);
  REQUIRE(all != UNMAPPED);
  REQUIRE(phys.free_bytes() == 0);
  REQUIRE(phys.alloc(4096, 0, 0xFFFFFFFFu, 4096) == UNMAPPED);
  phys.free(all);
  REQUIRE(phys.free_bytes() == free0);
}

TEST_CASE("unmapped_faults", "[mem]") {
  env();
  fflush(nullptr);
  pid_t pid = fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    volatile uint8_t v = uc2_mem[0x30000000u];
    (void)v;
    _exit(0);
  }
  int st = 0;
  REQUIRE(waitpid(pid, &st, 0) == pid);
  REQUIRE(WIFSIGNALED(st));
  REQUIRE(WTERMSIG(st) == SIGSEGV);
}

TEST_CASE("load_xbe", "[mem]") {
  env();
  PhysAlloc phys;
  std::vector<uint8_t> text(0x1800), data(100);
  for (size_t i = 0; i < text.size(); i++) text[i] = uint8_t(i * 7 + 1);
  for (size_t i = 0; i < data.size(); i++) data[i] = uint8_t(0xF0 - i);
  Uc2TestXbeSection secs[] = {
      {".text", 0x11000, text.data(), text.size(), 0},
      {".data", 0x13000, data.data(), data.size(), 0x3000},
  };
  Uc2Xbe *x = uc2xbe_test_build(secs, 2, 0x11000);
  REQUIRE(x != nullptr);
  uint32_t free0 = phys.free_bytes();
  uint32_t end = load_xbe(x, phys);
  REQUIRE(end == 0x16000);
  REQUIRE(free0 - phys.free_bytes() == end - 0x10000);
  REQUIRE(std::memcmp(uc2_mem + 0x11000, text.data(), text.size()) == 0);
  for (uint32_t i = text.size(); i < 0x2000; i++) REQUIRE(uc2_mem[0x11000 + i] == 0);
  REQUIRE(std::memcmp(uc2_mem + 0x13000, data.data(), data.size()) == 0);
  for (uint32_t i = data.size(); i < 0x3000; i++) REQUIRE(uc2_mem[0x13000 + i] == 0);
  REQUIRE(std::memcmp(uc2_mem + 0x10000, "XBEH", 4) == 0);
  // Low first: the image starts at the lowest free page (page 0 is a guard).
  REQUIRE(va_to_pa(0x10000) == 0x1000);
  uc2xbe_free(x);
}
