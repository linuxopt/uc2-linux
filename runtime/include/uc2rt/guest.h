/* Guest ABI contract: every recompiled function `void f_xxxxxxxx(GuestContext *ctx)`
 * compiles against this header. The runtime (M2) implements the runtime-provided
 * functions; runtime/stub/stub_runtime.c stubs them for M1. */
#ifndef UC2RT_GUEST_H
#define UC2RT_GUEST_H

#include <stdint.h>
#include <string.h>
#include <xmmintrin.h>

#ifdef __cplusplus
extern "C" {
static_assert(sizeof(long double) == 16, "x86-64 SysV long double (80-bit in 16 bytes) required");
#else
_Static_assert(sizeof(long double) == 16, "x86-64 SysV long double (80-bit in 16 bytes) required");
#endif

/* ---- Guest CPU state ---------------------------------------------------- */

enum { EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI };          /* iced-x86 order */

typedef union { float f[4]; uint32_t u[4]; uint64_t q[2]; } uc2_xmm;

typedef struct GuestContext {
  uint32_t r[8];
  uint8_t cf, pf, af, zf, sf, of, df;
  uint32_t eflags_rest;          /* non-status EFLAGS bits for pushfd/popfd */
  long double st[8]; uint32_t ftop; uint16_t fcw, fsw, ftw;   /* ST(i) = st[(ftop+i)&7] */
  /* ftw: FXSAVE abridged tag byte: bit p = 1 <=> physical x87 register p is
   * non-empty (MMX write: 0xFF; emms: 0x00). */
  uc2_xmm xmm[8]; uint32_t mxcsr;
  uint64_t mm[8];
  uint32_t fs_base;
  uint32_t eip;                  /* last popped return address / fault address */
} GuestContext;

/* ---- Guest memory ------------------------------------------------------- */

extern uint8_t *uc2_mem;         /* base of the 4 GiB guest address space */

/* Unaligned, aliasing-safe accessors. The macros are lvalues. */
typedef uint8_t  uc2_u8u  __attribute__((aligned(1), may_alias));
typedef uint16_t uc2_u16u __attribute__((aligned(1), may_alias));
typedef uint32_t uc2_u32u __attribute__((aligned(1), may_alias));
typedef uint64_t uc2_u64u __attribute__((aligned(1), may_alias));
typedef float    uc2_f32u __attribute__((aligned(1), may_alias));
typedef double   uc2_f64u __attribute__((aligned(1), may_alias));

#define M8(a)   (*(uc2_u8u  *)(uc2_mem + (uint32_t)(a)))
#define M16(a)  (*(uc2_u16u *)(uc2_mem + (uint32_t)(a)))
#define M32(a)  (*(uc2_u32u *)(uc2_mem + (uint32_t)(a)))
#define M64(a)  (*(uc2_u64u *)(uc2_mem + (uint32_t)(a)))
#define MF32(a) (*(uc2_f32u *)(uc2_mem + (uint32_t)(a)))
#define MF64(a) (*(uc2_f64u *)(uc2_mem + (uint32_t)(a)))

/* Host pointers for the __atomic_* builtins (lock-prefixed instructions,
 * xchg with memory). Naturally aligned types on purpose: clang lowers atomics
 * on the aligned(1) types above to libatomic calls (and warns), while x86
 * lock-prefixed instructions accept any alignment. A guest atomic that
 * crosses a cache line is a split lock: slow, and SIGBUS under the kernel's
 * split_lock_detect=fatal. */
#define MA8(a)  ((uint8_t  *)(uc2_mem + (uint32_t)(a)))
#define MA16(a) ((uint16_t *)(uc2_mem + (uint32_t)(a)))
#define MA32(a) ((uint32_t *)(uc2_mem + (uint32_t)(a)))
#define MA64(a) ((uint64_t *)(uc2_mem + (uint32_t)(a)))

/* MF80: 10-byte x87 extended values cannot be an lvalue macro (host long double
 * is 16 bytes). Use these helpers: they copy exactly 10 bytes at guest address a. */
static inline long double uc2_ld80(uint32_t a) {
  long double v = 0;
  memcpy(&v, uc2_mem + a, 10);
  return v;
}
static inline void uc2_st80(uint32_t a, long double v) {
  memcpy(uc2_mem + a, &v, 10);
}

/* ---- Flags -------------------------------------------------------------- */

/* PF of the low byte: 1 if the number of set bits is even. */
static inline uint8_t uc2_parity(uint32_t v) {
  return (uint8_t)(!(__builtin_popcount(v & 0xFFu) & 1));
}

/* Status mask 0xCD5. Compose EFLAGS: CF b0, PF b2, AF b4, ZF b6, SF b7, DF b10, OF b11; bit 1 always set. */
static inline uint32_t uc2_eflags_get(const GuestContext *c) {
  return (c->eflags_rest & ~0xCD5u) | 0x2u
       | (uint32_t)c->cf | ((uint32_t)c->pf << 2) | ((uint32_t)c->af << 4)
       | ((uint32_t)c->zf << 6) | ((uint32_t)c->sf << 7)
       | ((uint32_t)c->df << 10) | ((uint32_t)c->of << 11);
}
static inline void uc2_eflags_set(GuestContext *c, uint32_t v) {
  c->cf = v & 1; c->pf = (v >> 2) & 1; c->af = (v >> 4) & 1; c->zf = (v >> 6) & 1;
  c->sf = (v >> 7) & 1; c->df = (v >> 10) & 1; c->of = (v >> 11) & 1;
  c->eflags_rest = v & ~0xCD5u;
}

/* ---- Host FP control ---------------------------------------------------- */

static inline void uc2_set_host_fcw(uint16_t fcw) {
  __asm__ volatile("fldcw %0" : : "m"(fcw));
}
static inline void uc2_set_host_mxcsr(uint32_t v) {
  _mm_setcsr(v);
}

/* ---- Runtime-provided (stubbed in M1) ----------------------------------- */

void uc2_call_indirect(GuestContext *c, uint32_t target);   /* return address already pushed */
void uc2_jump_indirect(GuestContext *c, uint32_t target);   /* tail position */
void uc2_kernel_call(GuestContext *c, uint32_t ordinal);
void uc2_unimpl(GuestContext *c, uint32_t addr, const char *what);
void uc2_privileged(GuestContext *c, uint32_t addr, const char *what);
/* in/out at guest addr (ctx->eip = addr too): size 1, 2 or 4 bytes; the
 * value is AL/AX/EAX (port_in writes it, port_out reads it). */
void uc2_port_in(GuestContext *c, uint32_t addr, uint16_t port, int size);
void uc2_port_out(GuestContext *c, uint32_t addr, uint16_t port, int size);
/* sgdt (which = 0) / sidt (which = 1): store the 6-byte table register at
 * guest address ea. */
void uc2_store_table(GuestContext *c, uint32_t addr, uint32_t ea, int which);
/* int imm8 (int 2Dh is the XAPI debug-service trap); execution continues
 * after the instruction when it returns. */
void uc2_interrupt(GuestContext *c, uint32_t addr, uint8_t vector);
void uc2_cpuid(GuestContext *c);
uint64_t uc2_rdtsc(GuestContext *c);
void uc2_ret_mismatch(GuestContext *c, uint32_t expected, uint32_t got);

typedef void (*uc2_fn)(GuestContext *);
typedef struct { uint32_t addr; uc2_fn fn; } UC2FuncEntry;

#ifdef __cplusplus
}
#endif

#endif /* UC2RT_GUEST_H */
