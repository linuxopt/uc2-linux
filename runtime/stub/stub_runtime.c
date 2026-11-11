/* M1 stub runtime: makes generated code link. Everything aborts except cpuid/rdtsc
 * and uc2_set_if/uc2_safepoint. */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <uc2rt/guest.h>

uint8_t *uc2_mem;

static void die(const char *name) { fflush(stderr); (void)name; abort(); }

void uc2_call_indirect(GuestContext *c, uint32_t target) {
  (void)c; fprintf(stderr, "uc2_call_indirect(target=0x%08x)\n", target); die(__func__);
}
void uc2_jump_indirect(GuestContext *c, uint32_t target) {
  (void)c; fprintf(stderr, "uc2_jump_indirect(target=0x%08x)\n", target); die(__func__);
}
void uc2_kernel_call(GuestContext *c, uint32_t ordinal) {
  (void)c; fprintf(stderr, "uc2_kernel_call(ordinal=%u)\n", ordinal); die(__func__);
}
void uc2_unimpl(GuestContext *c, uint32_t addr, const char *what) {
  (void)c; fprintf(stderr, "uc2_unimpl(addr=0x%08x, what=%s)\n", addr, what); die(__func__);
}
void uc2_privileged(GuestContext *c, uint32_t addr, const char *what) {
  (void)c; fprintf(stderr, "uc2_privileged(addr=0x%08x, what=%s)\n", addr, what); die(__func__);
}
void uc2_port_in(GuestContext *c, uint32_t addr, uint16_t port, int size) {
  (void)c; fprintf(stderr, "uc2_port_in(addr=0x%08x, port=0x%04x, size=%d)\n", addr, port, size); die(__func__);
}
void uc2_port_out(GuestContext *c, uint32_t addr, uint16_t port, int size) {
  (void)c; fprintf(stderr, "uc2_port_out(addr=0x%08x, port=0x%04x, size=%d)\n", addr, port, size); die(__func__);
}
void uc2_store_table(GuestContext *c, uint32_t addr, uint32_t ea, int which) {
  (void)c; fprintf(stderr, "uc2_store_table(addr=0x%08x, ea=0x%08x, which=%d)\n", addr, ea, which); die(__func__);
}
void uc2_interrupt(GuestContext *c, uint32_t addr, uint8_t vector) {
  (void)c; fprintf(stderr, "uc2_interrupt(addr=0x%08x, vector=0x%02x)\n", addr, vector); die(__func__);
}
void uc2_ret_mismatch(GuestContext *c, uint32_t expected, uint32_t got) {
  (void)c; fprintf(stderr, "uc2_ret_mismatch(expected=0x%08x, got=0x%08x)\n", expected, got); die(__func__);
}

void uc2_hle(GuestContext *c, uint32_t addr, const char *name) {
  (void)c; fprintf(stderr, "uc2_hle(addr=0x%08x, name=%s)\n", addr, name); die(__func__);
}
/* popfd's IF: a no-op here. The stub runs lifted code in ring 3 (compile
 * checks, difftest's lifted runner), where popfd leaves IF unchanged, as the
 * native reference does. The M2 runtime keeps IF (cpu/token.h). */
void uc2_set_if(GuestContext *c, uint32_t addr, uint32_t on) {
  (void)c; (void)addr; (void)on;
}
/* Safepoint: nothing preempts under the stub (ctx->preempt stays 0). */
void uc2_mmio_write(uint32_t addr, uint32_t value, int size) {
  (void)addr;
  (void)value;
  (void)size;
}

void uc2_safepoint(GuestContext *c) {
  c->preempt = 0;
}

/* Pentium III: max leaf 2, "GenuineIntel", leaf 1 EAX=0x68A EDX=0x0383F9FF. */
void uc2_cpuid(GuestContext *c) {
  uint32_t leaf = c->r[EAX];
  uint32_t a = 0, b = 0, cx = 0, d = 0;
  switch (leaf) {
  case 0:
    a = 2;
    memcpy(&b, "Genu", 4); memcpy(&d, "ineI", 4); memcpy(&cx, "ntel", 4);
    break;
  case 1:
    a = 0x0000068A; d = 0x0383F9FF;
    break;
  default:
    break;
  }
  c->r[EAX] = a; c->r[EBX] = b; c->r[ECX] = cx; c->r[EDX] = d;
}

/* 733 MHz virtual TSC derived from the monotonic clock. */
uint64_t uc2_rdtsc(GuestContext *c) {
  (void)c;
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
  return (ns / 1000ull) * 733ull + (ns % 1000ull) * 733ull / 1000ull;
}
