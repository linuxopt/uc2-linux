/* Guest ABI contract: every recompiled function `void f_xxxxxxxx(GuestContext *ctx)`
 * compiles against this header. The runtime (M2) implements the runtime-provided
 * functions; runtime/stub/stub_runtime.c stubs them for M1. */
#ifndef UC2RT_GUEST_H
#define UC2RT_GUEST_H

/* Version of this contract, bumped on any incompatible change. xrecomp
 * writes the version its output was generated for into report.json
 * (`abi_version`, from the Rust constant xrecomp::UC2RT_ABI_VERSION, which
 * a test keeps equal to this). */
#define UC2RT_ABI_VERSION 5

#include <setjmp.h>
#include <stdint.h>
#include <string.h>
#include <xmmintrin.h>
#include <emmintrin.h>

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
   * non-empty (MMX instruction: 0xFF; emms: 0x00).
   * MMi is bytes 0-7 of st[i] (physical register i), see the SSE/MMX
   * helpers. */
  uc2_xmm xmm[8];
  uint32_t mxcsr;                /* as last loaded; the sticky flags live in the host MXCSR */
  uint64_t mm[8];                /* reserved, unused (MMX aliases st[], R39) */
  uint32_t fs_base;
  uint32_t eip;                  /* last popped return address / fault address */
  /* Preemption request (ABI 3, R11b): the runtime's timer signal sets it to
   * 1; lifted code polls it at every function entry and loop header
   * (`if (__builtin_expect(ctx->preempt, 0)) uc2_safepoint(ctx);`), so a
   * thread switch happens only between guest instructions. volatile: the
   * store comes from a signal handler, so no poll may be hoisted or
   * unswitched out of a loop. */
  volatile uint32_t preempt;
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

/* Stores from lifted instructions: the store, then the MMIO hook for the
 * hardware range (0xFD000000 and up: NV2A, APU, AC'97, USB, NIC, flash). */
#define UC2_MMIO_BASE 0xFD000000u
#define UC2_ST_(bits, ty, a, v)                                                      \
  do {                                                                               \
    uint32_t uc2_sa_ = (uint32_t)(a);                                                \
    ty uc2_sv_ = (ty)(v);                                                            \
    M##bits(uc2_sa_) = uc2_sv_;                                                      \
    if (__builtin_expect(uc2_sa_ >= UC2_MMIO_BASE, 0))                               \
      uc2_mmio_write(uc2_sa_, (uint32_t)uc2_sv_, (bits) / 8);                         \
  } while (0)
#define UC2_ST8(a, v)  UC2_ST_(8, uint8_t, a, v)
#define UC2_ST16(a, v) UC2_ST_(16, uint16_t, a, v)
#define UC2_ST32(a, v) UC2_ST_(32, uint32_t, a, v)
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

/* "memory": strict-FP operations (which read the FP environment) are not
 * moved across the control word change. */
static inline void uc2_set_host_fcw(uint16_t fcw) {
  __asm__ volatile("fldcw %0" : : "m"(fcw) : "memory");
}
static inline void uc2_set_host_mxcsr(uint32_t v) {
  _mm_setcsr(v);
}

/* ---- x87 helpers ----------------------------------------------------------
 * Lifted x87 code computes on the host x87: long double is the x87 80-bit
 * format and the host FCW is the guest FCW (uc2_x87_fldcw), so precision and
 * rounding control apply. Operations without a C operator are host inline
 * asm (uc2_fpu_*), so results match the guest bit for bit.
 *
 * State: ST(i) = ctx->st[(ctx->ftop + i) & 7]; ctx->ftw bit p = 1 <=>
 * physical register p is non-empty. ctx->fsw holds C0-C3 and, in bits 0-7,
 * exception flags raised by this emulation (stack faults) or loaded by
 * fldenv/frstor; TOP and B in ctx->fsw are ignored (ctx->ftop is TOP).
 *
 * Exception flags (IE DE ZE OE UE PE) raised by arithmetic accumulate in the
 * host FSW, where the host instruction sets them. uc2_x87_fsw composes the
 * guest FSW from both; whoever exposes guest state (fnstsw/fnstenv/fnsave
 * here, the runtime at context switches, the difftest runner after a case)
 * folds the host flags in with it and clears the host's with fnclex.
 * Host loads and stores of long double values (fldt, fstpt, fld st(i),
 * fxch) raise no exceptions; conversions from and to m32/m64 (flds, fstps,
 * ...) raise exactly what the guest instruction's own conversion raises.
 *
 * C1 is emulated where it is cheap: 0 after loads, compares, fchs, fabs,
 * fxch and stack underflow, 1 after stack overflow, the sign for fxam, the
 * host's value after fsin/fcos/fsincos/fptan/fprem/fprem1. Other
 * instructions leave it unchanged (on hardware it is the round-up bit).
 *
 * Masked stack faults (the only kind: exceptions are never unmasked) follow
 * the SDM: IE and SF set, C1 = 1 on overflow, 0 on underflow, and the
 * destination receives the QNaN indefinite. */

#define UC2_FSW_IE 0x0001u
#define UC2_FSW_SF 0x0040u
#define UC2_FSW_ES 0x0080u
#define UC2_FSW_C0 0x0100u
#define UC2_FSW_C1 0x0200u
#define UC2_FSW_C2 0x0400u
#define UC2_FSW_C3 0x4000u
#define UC2_FSW_CC 0x4700u  /* C0 C1 C2 C3 */
#define UC2_FSW_B  0x8000u

/* ST(i) as an lvalue. */
#define UC2_ST(c, i) ((c)->st[((c)->ftop + (uint32_t)(i)) & 7u])

static inline uint32_t uc2_x87_phys(const GuestContext *c, uint32_t i) {
  return (c->ftop + i) & 7u;
}
/* 1 if ST(i) is non-empty. */
static inline uint32_t uc2_x87_full(const GuestContext *c, uint32_t i) {
  return ((uint32_t)c->ftw >> uc2_x87_phys(c, i)) & 1u;
}
/* The QNaN floating-point indefinite, built from bytes (no host load). */
static inline long double uc2_x87_indefinite(void) {
  static const uint8_t b[10] = {0, 0, 0, 0, 0, 0, 0, 0xC0, 0xFF, 0xFF};
  long double v;
  memset(&v, 0, sizeof v);
  memcpy(&v, b, 10);
  return v;
}
static inline void uc2_x87_set_c1(GuestContext *c, uint32_t v) {
  c->fsw = (uint16_t)((c->fsw & ~UC2_FSW_C1) | (v ? UC2_FSW_C1 : 0u));
}
/* C0-C3 := those bits of w. */
static inline void uc2_x87_set_cc(GuestContext *c, uint32_t w) {
  c->fsw = (uint16_t)((c->fsw & ~UC2_FSW_CC) | (w & UC2_FSW_CC));
}
/* Only the bits of `mask` (within C0-C3) := those bits of w. */
static inline void uc2_x87_set_cc_bits(GuestContext *c, uint32_t w, uint32_t mask) {
  c->fsw = (uint16_t)((c->fsw & ~mask) | (w & mask));
}
static inline void uc2_x87_stack_fault(GuestContext *c, uint32_t overflow) {
  c->fsw = (uint16_t)((c->fsw & ~UC2_FSW_C1) | UC2_FSW_IE | UC2_FSW_SF | (overflow ? UC2_FSW_C1 : 0u));
}
/* ST(i) := v, tagged non-empty. */
static inline void uc2_x87_put(GuestContext *c, uint32_t i, long double v) {
  uint32_t p = uc2_x87_phys(c, i);
  c->st[p] = v;
  c->ftw = (uint16_t)(c->ftw | (1u << p));
}
/* ST(i), or the indefinite after a stack underflow if it is empty. */
static inline long double uc2_x87_get(GuestContext *c, uint32_t i) {
  if (__builtin_expect(uc2_x87_full(c, i), 1)) return UC2_ST(c, i);
  uc2_x87_stack_fault(c, 0);
  return uc2_x87_indefinite();
}
/* 1 if ST(a) and ST(b) are non-empty; otherwise a stack underflow and 0. */
static inline uint32_t uc2_x87_have(GuestContext *c, uint32_t a, uint32_t b) {
  if (__builtin_expect(uc2_x87_full(c, a) & uc2_x87_full(c, b), 1)) return 1;
  uc2_x87_stack_fault(c, 0);
  return 0;
}
/* uc2_x87_have(a, b) for an operation writing ST(d): on underflow ST(d)
 * receives the indefinite. */
static inline uint32_t uc2_x87_need(GuestContext *c, uint32_t d, uint32_t a, uint32_t b) {
  if (__builtin_expect(uc2_x87_have(c, a, b), 1)) return 1;
  uc2_x87_put(c, d, uc2_x87_indefinite());
  return 0;
}
/* Push: TOP - 1. Returns 1 if the new ST(0) was empty (now tagged, C1 = 0;
 * the caller stores the value); on stack overflow ST(0) receives the
 * indefinite and it returns 0. */
static inline uint32_t uc2_x87_push(GuestContext *c) {
  uint32_t p = (c->ftop - 1u) & 7u;
  c->ftop = p;
  if (__builtin_expect(!((c->ftw >> p) & 1u), 1)) {
    c->ftw = (uint16_t)(c->ftw | (1u << p));
    uc2_x87_set_c1(c, 0);
    return 1;
  }
  uc2_x87_stack_fault(c, 1);
  c->st[p] = uc2_x87_indefinite();
  return 0;
}
static inline void uc2_x87_pop(GuestContext *c) {
  c->ftw = (uint16_t)(c->ftw & ~(1u << c->ftop));
  c->ftop = (c->ftop + 1u) & 7u;
}
static inline void uc2_x87_ffree(GuestContext *c, uint32_t i) {
  c->ftw = (uint16_t)(c->ftw & ~(1u << uc2_x87_phys(c, i)));
}
static inline void uc2_x87_fxch(GuestContext *c, uint32_t i) {
  long double a = uc2_x87_get(c, 0), b = uc2_x87_get(c, i);
  uc2_x87_put(c, 0, b);
  uc2_x87_put(c, i, a);
  uc2_x87_set_c1(c, 0);
}

/* Host status and control. */
static inline uint16_t uc2_fpu_fnstsw(void) {
  uint16_t w;
  __asm__ volatile("fnstsw %0" : "=a"(w) : : "memory");
  return w;
}
static inline void uc2_fpu_fnclex(void) {
  __asm__ volatile("fnclex" : : : "memory");
}
/* The guest FSW: exception flags, SF and ES from ctx->fsw and the host;
 * C0-C3 from ctx->fsw; TOP from ctx->ftop; B = ES. */
static inline uint16_t uc2_x87_fsw(const GuestContext *c) {
  uint32_t s = ((c->fsw | uc2_fpu_fnstsw()) & 0xFFu) | (c->fsw & UC2_FSW_CC) | ((c->ftop & 7u) << 11);
  if (s & UC2_FSW_ES) s |= UC2_FSW_B;
  return (uint16_t)s;
}
static inline void uc2_x87_fldcw(GuestContext *c, uint16_t v) {
  c->fcw = (uint16_t)((v & 0x1F3Fu) | 0x40u);
  uc2_set_host_fcw(c->fcw);
}
static inline void uc2_x87_fnclex(GuestContext *c) {
  uc2_fpu_fnclex();
  c->fsw = (uint16_t)(c->fsw & 0x7F00u);
}
static inline void uc2_x87_fninit(GuestContext *c) {
  uc2_x87_fldcw(c, 0x037F);
  uc2_fpu_fnclex();
  c->fsw = 0;
  c->ftw = 0;
  c->ftop = 0;
}

/* Host instructions on values (ST(0) = x, ST(1) = y). */
static inline long double uc2_fpu_fsqrt(long double x) {
  long double r;
  __asm__ volatile("fsqrt" : "=t"(r) : "0"(x));
  return r;
}
static inline long double uc2_fpu_frndint(long double x) {
  long double r;
  __asm__ volatile("frndint" : "=t"(r) : "0"(x));
  return r;
}
static inline long double uc2_fpu_f2xm1(long double x) {
  long double r;
  __asm__ volatile("f2xm1" : "=t"(r) : "0"(x));
  return r;
}
static inline long double uc2_fpu_fscale(long double x, long double y) {
  long double r;
  __asm__ volatile("fscale" : "=t"(r) : "0"(x), "u"(y));
  return r;
}
/* atan(y / x), y * log2(x), y * log2(x + 1). */
static inline long double uc2_fpu_fpatan(long double x, long double y) {
  long double r;
  __asm__ volatile("fpatan" : "=t"(r) : "0"(x), "u"(y) : "st(1)");
  return r;
}
static inline long double uc2_fpu_fyl2x(long double x, long double y) {
  long double r;
  __asm__ volatile("fyl2x" : "=t"(r) : "0"(x), "u"(y) : "st(1)");
  return r;
}
static inline long double uc2_fpu_fyl2xp1(long double x, long double y) {
  long double r;
  __asm__ volatile("fyl2xp1" : "=t"(r) : "0"(x), "u"(y) : "st(1)");
  return r;
}
/* Constants (the irrational ones round per FCW.RC). */
static inline long double uc2_fpu_fldpi(void) {
  long double r;
  __asm__ volatile("fldpi" : "=t"(r));
  return r;
}
static inline long double uc2_fpu_fldl2e(void) {
  long double r;
  __asm__ volatile("fldl2e" : "=t"(r));
  return r;
}
static inline long double uc2_fpu_fldl2t(void) {
  long double r;
  __asm__ volatile("fldl2t" : "=t"(r));
  return r;
}
static inline long double uc2_fpu_fldlg2(void) {
  long double r;
  __asm__ volatile("fldlg2" : "=t"(r));
  return r;
}
static inline long double uc2_fpu_fldln2(void) {
  long double r;
  __asm__ volatile("fldln2" : "=t"(r));
  return r;
}
/* fistp in the current rounding mode: out of range or NaN stores the
 * integer indefinite (0x8000...) and raises IE, as on the guest. */
static inline int16_t uc2_fpu_fist16(long double x) {
  int16_t r;
  __asm__ volatile("fistps %0" : "=m"(r) : "t"(x) : "st");
  return r;
}
static inline int32_t uc2_fpu_fist32(long double x) {
  int32_t r;
  __asm__ volatile("fistpl %0" : "=m"(r) : "t"(x) : "st");
  return r;
}
static inline int64_t uc2_fpu_fist64(long double x) {
  int64_t r;
  __asm__ volatile("fistpll %0" : "=m"(r) : "t"(x) : "st");
  return r;
}
/* Compares: C0 C2 C3 (C1 clear). fcom raises IE on any NaN, fucom only on
 * an SNaN. */
static inline uint16_t uc2_fpu_fcom(long double x, long double y) {
  uint16_t w;
  __asm__ volatile("fcom %%st(1)\n\tfnstsw %0" : "=a"(w) : "t"(x), "u"(y));
  return (uint16_t)(w & (UC2_FSW_C0 | UC2_FSW_C2 | UC2_FSW_C3));
}
static inline uint16_t uc2_fpu_fucom(long double x, long double y) {
  uint16_t w;
  __asm__ volatile("fucom %%st(1)\n\tfnstsw %0" : "=a"(w) : "t"(x), "u"(y));
  return (uint16_t)(w & (UC2_FSW_C0 | UC2_FSW_C2 | UC2_FSW_C3));
}
static inline uint16_t uc2_fpu_ftst(long double x) {
  uint16_t w;
  __asm__ volatile("ftst\n\tfnstsw %0" : "=a"(w) : "t"(x));
  return (uint16_t)(w & (UC2_FSW_C0 | UC2_FSW_C2 | UC2_FSW_C3));
}

/* Arithmetic and compares with an m32/m64 operand run the host instruction
 * on the guest memory operand: converting it first (flds + faddp) differs
 * when ST(0) is a NaN (no DE for a denormal operand; a QNaN ST(0) wins over
 * an SNaN operand). Integer operands convert exactly, so fiadd & co. are C.
 * uc2_fpu_<op>_m32/_m64(x, a): x <op> the operand at guest address a. */
#define UC2_FPU_MEM_OP(name, insn, type)                                         \
  static inline long double name(long double x, uint32_t a) {                     \
    long double r;                                                               \
    __asm__ volatile(insn " %2" : "=t"(r) : "0"(x), "m"(*(const type *)(uc2_mem + a))); \
    return r;                                                                    \
  }
UC2_FPU_MEM_OP(uc2_fpu_fadd_m32, "fadds", uc2_f32u)
UC2_FPU_MEM_OP(uc2_fpu_fadd_m64, "faddl", uc2_f64u)
UC2_FPU_MEM_OP(uc2_fpu_fsub_m32, "fsubs", uc2_f32u)
UC2_FPU_MEM_OP(uc2_fpu_fsub_m64, "fsubl", uc2_f64u)
UC2_FPU_MEM_OP(uc2_fpu_fsubr_m32, "fsubrs", uc2_f32u)
UC2_FPU_MEM_OP(uc2_fpu_fsubr_m64, "fsubrl", uc2_f64u)
UC2_FPU_MEM_OP(uc2_fpu_fmul_m32, "fmuls", uc2_f32u)
UC2_FPU_MEM_OP(uc2_fpu_fmul_m64, "fmull", uc2_f64u)
UC2_FPU_MEM_OP(uc2_fpu_fdiv_m32, "fdivs", uc2_f32u)
UC2_FPU_MEM_OP(uc2_fpu_fdiv_m64, "fdivl", uc2_f64u)
UC2_FPU_MEM_OP(uc2_fpu_fdivr_m32, "fdivrs", uc2_f32u)
UC2_FPU_MEM_OP(uc2_fpu_fdivr_m64, "fdivrl", uc2_f64u)
#undef UC2_FPU_MEM_OP
static inline uint16_t uc2_fpu_fcom_m32(long double x, uint32_t a) {
  uint16_t w;
  __asm__ volatile("fcoms %1\n\tfnstsw %0" : "=a"(w) : "m"(*(const uc2_f32u *)(uc2_mem + a)), "t"(x));
  return (uint16_t)(w & (UC2_FSW_C0 | UC2_FSW_C2 | UC2_FSW_C3));
}
static inline uint16_t uc2_fpu_fcom_m64(long double x, uint32_t a) {
  uint16_t w;
  __asm__ volatile("fcoml %1\n\tfnstsw %0" : "=a"(w) : "m"(*(const uc2_f64u *)(uc2_mem + a)), "t"(x));
  return (uint16_t)(w & (UC2_FSW_C0 | UC2_FSW_C2 | UC2_FSW_C3));
}

/* Unordered compare result after a stack underflow. */
#define UC2_X87_UNORDERED (UC2_FSW_C0 | UC2_FSW_C2 | UC2_FSW_C3)

/* Instructions with status results or extra pushes, on ctx. */
static inline void uc2_x87_fxam(GuestContext *c) {
  uint16_t w;
  if (uc2_x87_full(c, 0)) {
    __asm__ volatile("fxam\n\tfnstsw %0" : "=a"(w) : "t"(UC2_ST(c, 0)));
  } else {
    uint8_t hi;
    memcpy(&hi, (const uint8_t *)&UC2_ST(c, 0) + 9, 1);
    w = (uint16_t)(UC2_FSW_C3 | UC2_FSW_C0 | ((hi & 0x80u) ? UC2_FSW_C1 : 0u));
  }
  uc2_x87_set_cc(c, w);
}
/* uc2_x87_need for instructions that report C2 (fsin fcos fprem fprem1):
 * a stack underflow also clears C2 (C0 and C3 are unchanged). */
static inline uint32_t uc2_x87_need_c2(GuestContext *c, uint32_t d, uint32_t a, uint32_t b) {
  if (__builtin_expect(uc2_x87_need(c, d, a, b), 1)) return 1;
  c->fsw = (uint16_t)(c->fsw & ~UC2_FSW_C2);
  return 0;
}
/* Instructions that replace ST(0) and push a second result (fsincos fptan
 * fxtract): 1 if they may run. On a stack underflow (ST(0) empty) or
 * overflow (the push target ST(7) non-empty) nothing is computed: ST(0)
 * and the pushed register both receive the indefinite, IE and SF are set,
 * C1 = 1 for overflow, 0 for underflow; C2 is cleared when `c2` (fsincos,
 * fptan report it, fxtract leaves it). */
static inline uint32_t uc2_x87_two_results(GuestContext *c, uint32_t c2) {
  uint32_t under = !uc2_x87_full(c, 0), over = uc2_x87_full(c, 7);
  if (__builtin_expect(!(under | over), 1)) return 1;
  uc2_x87_put(c, 0, uc2_x87_indefinite());
  c->ftop = (c->ftop - 1u) & 7u;
  uc2_x87_put(c, 0, uc2_x87_indefinite());
  uc2_x87_stack_fault(c, !under);
  if (c2) c->fsw = (uint16_t)(c->fsw & ~UC2_FSW_C2);
  return 0;
}
/* fsin/fcos: when the operand is out of range (C2 = 1) ST(0) is unchanged. */
static inline void uc2_x87_fsin(GuestContext *c) {
  if (!uc2_x87_need_c2(c, 0, 0, 0)) return;
  long double r;
  uint16_t w;
  __asm__ volatile("fsin\n\tfnstsw %1" : "=t"(r), "=a"(w) : "0"(UC2_ST(c, 0)));
  UC2_ST(c, 0) = r;
  uc2_x87_set_cc_bits(c, w, UC2_FSW_C1 | UC2_FSW_C2);
}
static inline void uc2_x87_fcos(GuestContext *c) {
  if (!uc2_x87_need_c2(c, 0, 0, 0)) return;
  long double r;
  uint16_t w;
  __asm__ volatile("fcos\n\tfnstsw %1" : "=t"(r), "=a"(w) : "0"(UC2_ST(c, 0)));
  UC2_ST(c, 0) = r;
  uc2_x87_set_cc_bits(c, w, UC2_FSW_C1 | UC2_FSW_C2);
}
/* fsincos/fptan push only when the operand is in range; when it is not the
 * asm duplicates ST(0) so it always leaves two values. */
static inline void uc2_x87_fsincos(GuestContext *c) {
  if (!uc2_x87_two_results(c, 1)) return;
  long double cs, sn;
  uint16_t w;
  __asm__ volatile("fsincos\n\tfnstsw %%ax\n\ttestb $4, %%ah\n\tjz 1f\n\tfld %%st(0)\n1:"
                   : "=t"(cs), "=u"(sn), "=&a"(w) : "0"(UC2_ST(c, 0)));
  if (!(w & UC2_FSW_C2)) {
    UC2_ST(c, 0) = sn;
    if (uc2_x87_push(c)) UC2_ST(c, 0) = cs;
  }
  uc2_x87_set_cc_bits(c, w, UC2_FSW_C1 | UC2_FSW_C2);
}
static inline void uc2_x87_fptan(GuestContext *c) {
  if (!uc2_x87_two_results(c, 1)) return;
  long double one, t;
  uint16_t w;
  __asm__ volatile("fptan\n\tfnstsw %%ax\n\ttestb $4, %%ah\n\tjz 1f\n\tfld %%st(0)\n1:"
                   : "=t"(one), "=u"(t), "=&a"(w) : "0"(UC2_ST(c, 0)));
  if (!(w & UC2_FSW_C2)) {
    UC2_ST(c, 0) = t;
    if (uc2_x87_push(c)) UC2_ST(c, 0) = one;
  }
  uc2_x87_set_cc_bits(c, w, UC2_FSW_C1 | UC2_FSW_C2);
}
/* 1 if v is a NaN (exponent all ones, fraction non-zero), from its bytes. */
static inline uint32_t uc2_x87_is_nan(const long double *v) {
  uint64_t mant;
  uint16_t se;
  memcpy(&mant, v, 8);
  memcpy(&se, (const uint8_t *)v + 8, 2);
  return (se & 0x7FFFu) == 0x7FFFu && (mant << 1) != 0;
}
/* fprem/fprem1: ST(0) := partial remainder of ST(0) / ST(1); C0 C1 C3 are
 * quotient bits 2 0 1, C2 = incomplete. Without a quotient (a NaN result:
 * NaN operand or invalid operation) C0 and C3 are left unchanged. */
static inline void uc2_x87_fprem_cc(GuestContext *c, long double r, uint16_t w) {
  UC2_ST(c, 0) = r;
  uint32_t mask = uc2_x87_is_nan(&r) ? (UC2_FSW_C1 | UC2_FSW_C2) : UC2_FSW_CC;
  uc2_x87_set_cc_bits(c, w, mask);
}
static inline void uc2_x87_fprem(GuestContext *c) {
  if (!uc2_x87_need_c2(c, 0, 0, 1)) return;
  long double r;
  uint16_t w;
  __asm__ volatile("fprem\n\tfnstsw %1" : "=t"(r), "=a"(w) : "0"(UC2_ST(c, 0)), "u"(UC2_ST(c, 1)));
  uc2_x87_fprem_cc(c, r, w);
}
static inline void uc2_x87_fprem1(GuestContext *c) {
  if (!uc2_x87_need_c2(c, 0, 0, 1)) return;
  long double r;
  uint16_t w;
  __asm__ volatile("fprem1\n\tfnstsw %1" : "=t"(r), "=a"(w) : "0"(UC2_ST(c, 0)), "u"(UC2_ST(c, 1)));
  uc2_x87_fprem_cc(c, r, w);
}
/* fxtract: ST(0) := exponent, then push the significand. */
static inline void uc2_x87_fxtract(GuestContext *c) {
  if (!uc2_x87_two_results(c, 0)) return;
  long double sig, ex;
  __asm__ volatile("fxtract" : "=t"(sig), "=u"(ex) : "0"(UC2_ST(c, 0)));
  UC2_ST(c, 0) = ex;
  if (uc2_x87_push(c)) UC2_ST(c, 0) = sig;
}

/* Environment (32-bit protected-mode layouts: fnstenv/fldenv 28 bytes,
 * fnsave/frstor 108 = environment + ST(0)..ST(7), 10 bytes each). The
 * instruction and operand pointers and the opcode are stored as 0; the
 * reserved upper halves of the 16-bit fields as 0xFFFF. */

/* The full tag word: per physical register 00 valid, 01 zero, 10 special
 * (NaN, infinity, denormal, unsupported), 11 empty. */
static inline uint16_t uc2_x87_tag_word(const GuestContext *c) {
  uint32_t t = 0;
  for (uint32_t p = 0; p < 8; p++) {
    uint32_t tag;
    if (!((c->ftw >> p) & 1u)) {
      tag = 3;
    } else {
      uint64_t mant;
      uint16_t se;
      memcpy(&mant, &c->st[p], 8);
      memcpy(&se, (const uint8_t *)&c->st[p] + 8, 2);
      uint32_t e = se & 0x7FFFu;
      if (e == 0x7FFF) tag = 2;
      else if (e == 0) tag = mant ? 2 : 1;
      else tag = (mant >> 63) ? 0 : 2;
    }
    t |= tag << (2 * p);
  }
  return (uint16_t)t;
}
static inline void uc2_x87_store_env(GuestContext *c, uint32_t a) {
  M32(a + 0) = 0xFFFF0000u | c->fcw;
  M32(a + 4) = 0xFFFF0000u | uc2_x87_fsw(c);
  M32(a + 8) = 0xFFFF0000u | uc2_x87_tag_word(c);
  M32(a + 12) = 0;               /* FIP */
  M32(a + 16) = 0;               /* FCS, opcode */
  M32(a + 20) = 0;               /* FDP */
  M32(a + 24) = 0xFFFF0000u;     /* FDS */
}
static inline void uc2_x87_load_env(GuestContext *c, uint32_t a) {
  uc2_x87_fldcw(c, M16(a + 0));
  uc2_fpu_fnclex();
  c->fsw = M16(a + 4);
  c->ftop = (c->fsw >> 11) & 7u;
  uint32_t t = M16(a + 8), ftw = 0;
  for (uint32_t p = 0; p < 8; p++)
    if (((t >> (2 * p)) & 3u) != 3u) ftw |= 1u << p;
  c->ftw = (uint16_t)ftw;
}
/* fnstenv also masks all exceptions. */
static inline void uc2_x87_fnstenv(GuestContext *c, uint32_t a) {
  uc2_x87_store_env(c, a);
  uc2_x87_fldcw(c, (uint16_t)(c->fcw | 0x3Fu));
}
static inline void uc2_x87_fldenv(GuestContext *c, uint32_t a) {
  uc2_x87_load_env(c, a);
}
/* fnsave then initializes the FPU (fninit). */
static inline void uc2_x87_fnsave(GuestContext *c, uint32_t a) {
  uc2_x87_store_env(c, a);
  for (uint32_t i = 0; i < 8; i++) memcpy(uc2_mem + a + 28 + 10 * i, &UC2_ST(c, i), 10);
  uc2_x87_fninit(c);
}
static inline void uc2_x87_frstor(GuestContext *c, uint32_t a) {
  uc2_x87_load_env(c, a);
  for (uint32_t i = 0; i < 8; i++) {
    long double *r = &UC2_ST(c, i);
    memset(r, 0, sizeof *r);
    memcpy(r, uc2_mem + a + 28 + 10 * i, 10);
  }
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
 * after the instruction when it returns.
 * - vector 3 from a standalone int3 (CC) at addr never returns: the lifted
 *   code ends the path there (a `return;` follows the call only to keep the
 *   C well formed), so nothing after the CC runs (R47).
 * - vector 0x2D from int 2Dh at addr: execution continues at addr + 2, or at
 *   addr + 3 when the next byte is CC (`int 2Dh; int3`, which the NT-derived
 *   kernel resumes past; the lifted code makes no call for that CC). */
void uc2_interrupt(GuestContext *c, uint32_t addr, uint8_t vector);
void uc2_cpuid(GuestContext *c);
uint64_t uc2_rdtsc(GuestContext *c);
void uc2_ret_mismatch(GuestContext *c, uint32_t expected, uint32_t got);
/* An HLE function (profile `hle` entry): the body of the lifted function at
 * guest address addr is this call. The runtime looks `name` up in its handler
 * registry and runs the handler on ctx (guest call state at addr), returning
 * as the guest function would; an unregistered name is fatal. (ABI 2) */
void uc2_hle(GuestContext *c, uint32_t addr, const char *name);
/* The lifted `popfd` at addr set the interrupt flag to `on` (0 or 1). cli and
 * sti arrive through uc2_privileged. (ABI 2) */
void uc2_set_if(GuestContext *c, uint32_t addr, uint32_t on);
/* A preemption safepoint: ctx->preempt was set. The runtime clears it and
 * may switch to another guest thread before returning. (ABI 3) */
void uc2_safepoint(GuestContext *c);
/* A store to the hardware range (>= UC2_MMIO_BASE) happened: `size` bytes of
 * `value` were written to `addr`. The runtime's device models react here
 * (registers the hardware changes on write). Called after the store. */
void uc2_mmio_write(uint32_t addr, uint32_t value, int size);

/* ---- C++ exception continuations (ABI 5) ---------------------------------
 * MSVC's exception dispatch ends with a jump to a continuation: code of a
 * function further up the stack (after its catch block), entered with that
 * function's ESP/EBP. Every lifted function that installs an exception
 * frame (`mov fs:[0], esp`) opens with a landing:
 *
 *   UC2Landing uc2_land;
 *   uc2_land_push(ctx, &uc2_land);
 *   if (setjmp(uc2_land.jb)) { uc2_land_resume(ctx, &uc2_land); return; }
 *
 * When guest code jumps to a continuation (an address in
 * uc2_eh_continuations), the runtime longjmps to the landing of the frame
 * whose EBP the jump restored, abandoning the host frames below it; that
 * frame then runs the continuation (lifted as a function of its own, which
 * ends with the frame's `ret`) and returns as the function would have. */
typedef struct UC2Landing {
  jmp_buf jb;
  uint32_t entry_esp;  /* guest ESP at the function's entry (its return address) */
  uint32_t target;     /* the continuation, set by the runtime before the jump */
  void *saved;         /* runtime state at the push (the thread's FPU guard) */
} UC2Landing;
void uc2_land_push(GuestContext *ctx, UC2Landing *l);
void uc2_land_resume(GuestContext *ctx, UC2Landing *l);  /* runs l->target; tail position */

typedef void (*uc2_fn)(GuestContext *);
typedef struct { uint32_t addr; uc2_fn fn; } UC2FuncEntry;

/* Generated in functions.c: every lifted function, sorted by guest address
 * (strictly ascending), and their number. */
extern const UC2FuncEntry uc2_func_table[];
extern const uint32_t uc2_func_count;
/* Generated in functions.c (ABI 5): the continuation addresses of the
 * program's catch blocks, sorted, and their number. */
extern const uint32_t uc2_eh_continuations[];
extern const uint32_t uc2_eh_continuation_count;

/* ---- SSE/MMX helpers ------------------------------------------------------
 * SSE: every operation that depends on MXCSR (arithmetic, sqrt, rcp, rsqrt,
 * min/max, compares, conversions) is the host instruction itself, as
 * volatile inline asm on register operands (so the compiler can neither
 * fold it nor move it across an ldmxcsr), with the host MXCSR = the guest
 * MXCSR. Rounding, FTZ, DAZ, NaN selection and the rcp/rsqrt
 * approximations are therefore the host's (the reference CPU, R38/R41).
 * Memory operands are loaded first (loads raise no SSE exceptions, and DAZ
 * applies to the operand in the register form just the same).
 *
 * MXCSR (R40): the sticky exception flags (bits 0-5) accumulate in the host
 * MXCSR, where the host instructions set them; ctx->mxcsr is the value last
 * loaded (ldmxcsr, a context load). stmxcsr stores the host MXCSR; whoever
 * exposes guest state (the runtime at context switches, the difftest runner
 * after a case) reads it with _mm_getcsr. ldmxcsr of a value with any of
 * bits 16-31 set raises #GP (uc2_unimpl "ldmxcsr #GP"), as on the P3 (the
 * host would accept AMD's bit 17, MM). DAZ (bit 6) is accepted, following
 * the host; a P3 has no DAZ and raises #GP.
 *
 * Alignment: a 128-bit memory operand of a legacy SSE instruction other than
 * movups must be 16-byte aligned or the instruction raises #GP
 * (uc2_sse_align16 calls uc2_unimpl "#GP misaligned").
 *
 * MMX (R39): MMi is physical x87 register i: bytes 0-7 of ctx->st[i]
 * (whatever TOP is), read and written with memcpy, never as a long double.
 * A write also sets bytes 8-9 (sign and exponent) to 0xFFFF. Every MMX
 * instruction (any instruction with an MMX register operand) sets TOP = 0
 * and tags all registers valid (uc2_mmx_enter); emms tags them all empty
 * and, as the host (AMD) does, sets TOP = 0. The integer operations run as
 * SSE2 intrinsics on the low 64 bits of an XMM value (uc2_mm_v/uc2_mm_q):
 * host MMX instructions would clobber the host x87 stack that the x87
 * lifting computes on. */

/* XMM register values. */
static inline __m128 uc2_xmm_ld(const GuestContext *c, uint32_t i) {
  return _mm_loadu_ps(c->xmm[i].f);
}
static inline void uc2_xmm_st(GuestContext *c, uint32_t i, __m128 v) {
  _mm_storeu_ps(c->xmm[i].f, v);
}
/* Guest memory operands as XMM values: 128 bits (any alignment), 32 bits
 * into lane 0 and 64 bits into lanes 0-1 (the other lanes zero). */
static inline __m128 uc2_ld128(uint32_t a) {
  return _mm_loadu_ps((const float *)(const void *)(uc2_mem + a));
}
static inline __m128 uc2_ld32ps(uint32_t a) {
  return _mm_castsi128_ps(_mm_cvtsi32_si128((int)M32(a)));
}
static inline __m128 uc2_ld64ps(uint32_t a) {
  return _mm_castsi128_ps(_mm_cvtsi64_si128((long long)M64(a)));
}
static inline uc2_xmm uc2_ldx(uint32_t a) {
  uc2_xmm v;
  memcpy(&v, uc2_mem + a, 16);
  return v;
}
static inline void uc2_stx(uint32_t a, uc2_xmm v) {
  memcpy(uc2_mem + a, &v, 16);
}
static inline void uc2_sse_align16(GuestContext *c, uint32_t addr, uint32_t a) {
  if (__builtin_expect(a & 15u, 0)) uc2_unimpl(c, addr, "#GP misaligned");
}

static inline void uc2_sse_ldmxcsr(GuestContext *c, uint32_t addr, uint32_t v) {
  if (__builtin_expect(v & 0xFFFF0000u, 0)) {
    uc2_unimpl(c, addr, "ldmxcsr #GP");
    return;
  }
  c->mxcsr = v;
  uc2_set_host_mxcsr(v);
}
static inline uint32_t uc2_sse_stmxcsr(void) {
  return _mm_getcsr();
}

/* uc2_sse_<insn>(d, s): the instruction with destination d and source s;
 * scalar forms keep d's lanes 1-3. */
#define UC2_SSE_OP(insn)                                                 \
  static inline __m128 uc2_sse_##insn(__m128 d, __m128 s) {              \
    __asm__ volatile(#insn " %1, %0" : "+x"(d) : "x"(s));                \
    return d;                                                            \
  }
UC2_SSE_OP(addps) UC2_SSE_OP(addss) UC2_SSE_OP(subps) UC2_SSE_OP(subss)
UC2_SSE_OP(mulps) UC2_SSE_OP(mulss) UC2_SSE_OP(divps) UC2_SSE_OP(divss)
UC2_SSE_OP(maxps) UC2_SSE_OP(maxss) UC2_SSE_OP(minps) UC2_SSE_OP(minss)
UC2_SSE_OP(sqrtps) UC2_SSE_OP(sqrtss) UC2_SSE_OP(rcpps) UC2_SSE_OP(rcpss)
UC2_SSE_OP(rsqrtps) UC2_SSE_OP(rsqrtss)
#undef UC2_SSE_OP

/* cmpps/cmpss with predicate imm & 7 (EQ LT LE UNORD NEQ NLT NLE ORD); the
 * switch folds away for a constant imm. */
#define UC2_SSE_CMP(insn)                                                          \
  static inline __m128 uc2_sse_##insn(__m128 d, __m128 s, uint32_t imm) {          \
    switch (imm & 7u) {                                                            \
    case 0: __asm__ volatile(#insn " $0, %1, %0" : "+x"(d) : "x"(s)); break;       \
    case 1: __asm__ volatile(#insn " $1, %1, %0" : "+x"(d) : "x"(s)); break;       \
    case 2: __asm__ volatile(#insn " $2, %1, %0" : "+x"(d) : "x"(s)); break;       \
    case 3: __asm__ volatile(#insn " $3, %1, %0" : "+x"(d) : "x"(s)); break;       \
    case 4: __asm__ volatile(#insn " $4, %1, %0" : "+x"(d) : "x"(s)); break;       \
    case 5: __asm__ volatile(#insn " $5, %1, %0" : "+x"(d) : "x"(s)); break;       \
    case 6: __asm__ volatile(#insn " $6, %1, %0" : "+x"(d) : "x"(s)); break;       \
    default: __asm__ volatile(#insn " $7, %1, %0" : "+x"(d) : "x"(s)); break;      \
    }                                                                              \
    return d;                                                                      \
  }
UC2_SSE_CMP(cmpps) UC2_SSE_CMP(cmpss)
#undef UC2_SSE_CMP

/* comiss/ucomiss d, s: ZF, PF, CF as EFLAGS bits 6, 2, 0 (OF SF AF are 0). */
#define UC2_SSE_COMI(insn)                                                         \
  static inline uint32_t uc2_sse_##insn(__m128 d, __m128 s) {                      \
    uint8_t z, p, cf;                                                              \
    __asm__ volatile(#insn " %4, %3\n\tsetz %0\n\tsetp %1\n\tsetc %2"              \
                     : "=q"(z), "=q"(p), "=q"(cf) : "x"(d), "x"(s) : "cc");        \
    return ((uint32_t)z << 6) | ((uint32_t)p << 2) | (uint32_t)cf;                 \
  }
UC2_SSE_COMI(comiss) UC2_SSE_COMI(ucomiss)
#undef UC2_SSE_COMI

/* Conversions. The packed integer forms run cvtps2dq/cvttps2dq/cvtdq2ps on
 * the two lanes with lanes 2-3 zeroed (which convert exactly, raising
 * nothing): the host's cvtps2pi & co. would write an MMX register. */
static inline int32_t uc2_sse_cvtss2si(__m128 s) {
  int32_t r;
  __asm__ volatile("cvtss2si %1, %0" : "=r"(r) : "x"(s));
  return r;
}
static inline int32_t uc2_sse_cvttss2si(__m128 s) {
  int32_t r;
  __asm__ volatile("cvttss2si %1, %0" : "=r"(r) : "x"(s));
  return r;
}
static inline __m128 uc2_sse_cvtsi2ss(__m128 d, int32_t v) {
  __asm__ volatile("cvtsi2ssl %1, %0" : "+x"(d) : "r"(v));
  return d;
}
static inline uint64_t uc2_sse_cvtps2pi(__m128 s) {
  __m128i r, lo = _mm_move_epi64(_mm_castps_si128(s));
  __asm__ volatile("cvtps2dq %1, %0" : "=x"(r) : "x"(lo));
  return (uint64_t)_mm_cvtsi128_si64(r);
}
static inline uint64_t uc2_sse_cvttps2pi(__m128 s) {
  __m128i r, lo = _mm_move_epi64(_mm_castps_si128(s));
  __asm__ volatile("cvttps2dq %1, %0" : "=x"(r) : "x"(lo));
  return (uint64_t)_mm_cvtsi128_si64(r);
}
/* cvtpi2ps: lanes 0-1 := the two int32 of v, lanes 2-3 from d. */
static inline __m128 uc2_sse_cvtpi2ps(__m128 d, uint64_t v) {
  __m128 r;
  __asm__ volatile("cvtdq2ps %1, %0" : "=x"(r) : "x"(_mm_cvtsi64_si128((long long)v)));
  return _mm_shuffle_ps(r, d, 0xE4);
}

/* MMX registers. */
static inline uint64_t uc2_mm_get(const GuestContext *c, uint32_t i) {
  uint64_t v;
  memcpy(&v, &c->st[i], 8);
  return v;
}
static inline void uc2_mm_set(GuestContext *c, uint32_t i, uint64_t v) {
  static const uint8_t ones[2] = {0xFF, 0xFF};
  memcpy(&c->st[i], &v, 8);
  memcpy((uint8_t *)&c->st[i] + 8, ones, 2);
}
static inline void uc2_mmx_enter(GuestContext *c) {
  c->ftop = 0;
  c->ftw = 0xFF;
}
static inline void uc2_mmx_emms(GuestContext *c) {
  c->ftop = 0;
  c->ftw = 0;
}
/* A 64-bit MMX value as the low half of an XMM integer value and back. */
static inline __m128i uc2_mm_v(uint64_t v) {
  return _mm_cvtsi64_si128((long long)v);
}
static inline uint64_t uc2_mm_q(__m128i v) {
  return (uint64_t)_mm_cvtsi128_si64(v);
}
/* pack*: d's elements saturated into the low half, s's into the high half. */
static inline __m128i uc2_mmx_packsswb(__m128i d, __m128i s) {
  __m128i x = _mm_unpacklo_epi64(d, s);
  return _mm_packs_epi16(x, x);
}
static inline __m128i uc2_mmx_packssdw(__m128i d, __m128i s) {
  __m128i x = _mm_unpacklo_epi64(d, s);
  return _mm_packs_epi32(x, x);
}
static inline __m128i uc2_mmx_packuswb(__m128i d, __m128i s) {
  __m128i x = _mm_unpacklo_epi64(d, s);
  return _mm_packus_epi16(x, x);
}
/* punpckh*: interleave the high halves of the 64-bit d and s. */
static inline __m128i uc2_mmx_punpckhbw(__m128i d, __m128i s) {
  return _mm_srli_si128(_mm_unpacklo_epi8(d, s), 8);
}
static inline __m128i uc2_mmx_punpckhwd(__m128i d, __m128i s) {
  return _mm_srli_si128(_mm_unpacklo_epi16(d, s), 8);
}
static inline __m128i uc2_mmx_punpckhdq(__m128i d, __m128i s) {
  return _mm_srli_si128(_mm_unpacklo_epi32(d, s), 8);
}
/* maskmovq: the bytes of v whose byte in m has its top bit set, to guest
 * address a. */
static inline void uc2_mmx_maskmovq(uint32_t a, uint64_t v, uint64_t m) {
  for (uint32_t k = 0; k < 8; k++)
    if ((m >> (8 * k + 7)) & 1u) M8(a + k) = (uint8_t)(v >> (8 * k));
}

#ifdef __cplusplus
}
#endif

#endif /* UC2RT_GUEST_H */
