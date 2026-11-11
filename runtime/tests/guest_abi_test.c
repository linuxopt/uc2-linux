#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <uc2rt/guest.h>

/* ABI 3 (R11b): preempt is appended after eip; lifted code reads it at a
 * fixed offset, so the layout is pinned. */
_Static_assert(offsetof(GuestContext, preempt) == offsetof(GuestContext, eip) + 4, "preempt follows eip");
_Static_assert(offsetof(GuestContext, preempt) == 400, "preempt offset");
_Static_assert(sizeof(((GuestContext *)0)->preempt) == 4, "preempt is 32 bits");
_Static_assert(sizeof(GuestContext) == 416, "GuestContext size");

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "CHECK failed: %s (line %d)\n", #c, __LINE__); fails++; } } while (0)

int main(void) {
  GuestContext ctx, *c = &ctx;
  memset(c, 0, sizeof *c);

  uc2_eflags_set(c, 0x8D5);
  CHECK(c->cf == 1); CHECK(c->pf == 1); CHECK(c->af == 1); CHECK(c->zf == 1);
  CHECK(c->sf == 1); CHECK(c->df == 0); CHECK(c->of == 1);
  CHECK(uc2_eflags_get(c) == 0x8D7);
  uc2_eflags_set(c, 0x400);  /* DF only */
  CHECK(c->df == 1 && c->cf == 0 && c->of == 0);
  CHECK(uc2_eflags_get(c) == 0x402);

  /* DF must not linger in eflags_rest */
  uc2_eflags_set(c, 0x400); c->df = 0;
  CHECK(uc2_eflags_get(c) == 0x2);
  uc2_eflags_set(c, 0xFFFFFFFFu);
  CHECK((c->eflags_rest & 0xCD5u) == 0);
  {
    static const struct { int off; uint32_t bit; } fl[] = {
      {offsetof(GuestContext, cf), 0x1}, {offsetof(GuestContext, pf), 0x4},
      {offsetof(GuestContext, af), 0x10}, {offsetof(GuestContext, zf), 0x40},
      {offsetof(GuestContext, sf), 0x80}, {offsetof(GuestContext, df), 0x400},
      {offsetof(GuestContext, of), 0x800} };
    for (unsigned i = 0; i < sizeof fl / sizeof fl[0]; i++) {
      uc2_eflags_set(c, 0xFFFFFFFFu);
      uint32_t full = uc2_eflags_get(c);
      ((uint8_t *)c)[fl[i].off] = 0;
      CHECK(uc2_eflags_get(c) == (full & ~fl[i].bit));
      uc2_eflags_set(c, 0);
      ((uint8_t *)c)[fl[i].off] = 1;
      CHECK(uc2_eflags_get(c) == (0x2u | fl[i].bit));
    }
  }

  size_t sz = (size_t)1 << 32;
  void *m = mmap(NULL, sz, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  CHECK(m != MAP_FAILED);
  if (m != MAP_FAILED) {
    CHECK(mprotect((uint8_t *)m + 0x100000, 0x1000, PROT_READ | PROT_WRITE) == 0);
    uc2_mem = m;
    M32(0x100000) = 0x11223344u;
    CHECK(M8(0x100000) == 0x44 && M8(0x100001) == 0x33 && M8(0x100002) == 0x22 && M8(0x100003) == 0x11);
    M32(0x100101) = 0xAABBCCDDu;  /* unaligned */
    CHECK(M32(0x100101) == 0xAABBCCDDu && M16(0x100103) == 0xAABB);
    M64(0x100200) = 0x0102030405060708ull;
    CHECK(M8(0x100200) == 8 && M32(0x100204) == 0x01020304u);
    MF32(0x100300) = 1.5f; MF64(0x100308) = -2.25;
    CHECK(MF32(0x100300) == 1.5f && MF64(0x100308) == -2.25);
    uc2_st80(0x100310, 3.5L);
    CHECK(uc2_ld80(0x100310) == 3.5L);
    /* Atomic pointers, aligned and not (x86 lock ops accept both). */
    CHECK(__atomic_fetch_add(MA32(0x100000), 1u, __ATOMIC_SEQ_CST) == 0x11223344u);
    CHECK(M32(0x100000) == 0x11223345u);
    CHECK(__atomic_exchange_n(MA16(0x100103), (uint16_t)0x1234, __ATOMIC_SEQ_CST) == 0xAABB);
    CHECK(M32(0x100101) == 0x1234CCDDu);
    uint64_t want = 0x0102030405060708ull;
    CHECK(__atomic_compare_exchange_n(MA64(0x100200), &want, 7ull, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
    CHECK(M64(0x100200) == 7ull && __atomic_fetch_or(MA8(0x100200), (uint8_t)0x80, __ATOMIC_SEQ_CST) == 7);
    munmap(m, sz);
  }

  CHECK(sizeof(long double) == 16);

  memset(c, 0, sizeof *c);
  c->r[EAX] = 0; uc2_cpuid(c);
  char v[13]; memcpy(v, &c->r[EBX], 4); memcpy(v + 4, &c->r[EDX], 4); memcpy(v + 8, &c->r[ECX], 4); v[12] = 0;
  CHECK(strcmp(v, "GenuineIntel") == 0);
  CHECK(c->r[EAX] == 2);
  c->r[EAX] = 1; uc2_cpuid(c);
  CHECK(c->r[EAX] == 0x0000068A); CHECK(c->r[EDX] == 0x0383F9FF);

  CHECK(uc2_parity(0) == 1); CHECK(uc2_parity(1) == 0); CHECK(uc2_parity(3) == 1);
  CHECK(uc2_parity(0x100) == 1); CHECK(uc2_parity(0x7F) == 0);

  uc2_set_host_fcw(0x027F);
  uint16_t fcw = 0;
  __asm__ volatile("fnstcw %0" : "=m"(fcw));
  CHECK(fcw == 0x027F);
  uc2_set_host_fcw(0x037F);
  __asm__ volatile("fnstcw %0" : "=m"(fcw));
  CHECK(fcw == 0x037F);
  uc2_set_host_mxcsr(0x1F80);

  uint64_t t0 = uc2_rdtsc(c), t1 = uc2_rdtsc(c);
  CHECK(t1 >= t0);

  /* Privileged-instruction entry points link (the stubs abort if called). */
  void (*volatile port_in)(GuestContext *, uint32_t, uint16_t, int) = uc2_port_in;
  void (*volatile port_out)(GuestContext *, uint32_t, uint16_t, int) = uc2_port_out;
  void (*volatile store_table)(GuestContext *, uint32_t, uint32_t, int) = uc2_store_table;
  void (*volatile interrupt)(GuestContext *, uint32_t, uint8_t) = uc2_interrupt;
  CHECK(port_in && port_out && store_table && interrupt);

  return fails ? 1 : 0;
}
