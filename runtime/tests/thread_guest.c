/* Guest functions for test_threads; see thread_guest.h. */
#include "thread_guest.h"

uint32_t tg_base, tg_tls_index_addr, tg_tls_bytes, tg_nthreads, tg_spin_ticks;

#define D(off) M32(tg_base + (off))
#define FAKE_RET 0x00011FF0u
/* The safepoint poll xrecomp emits at every function entry and loop header
 * (R11b). */
#define POLL(ctx) \
  if (__builtin_expect((ctx)->preempt, 0)) uc2_safepoint(ctx)

/* Kernel ordinals used here. */
enum {
  O_KeDelayExecutionThread = 99, O_KeQueryPerformanceCounter = 126, O_KeRaiseIrqlToDpcLevel = 129,
  O_KfLowerIrql = 161, O_NtYieldExecution = 238, O_PsTerminateSystemThread = 258,
  O_FscGetCacheSize = 35 /* the stress export (test handler) */
};

static void push(GuestContext *ctx, uint32_t v) {
  ctx->r[ESP] -= 4u;
  M32(ctx->r[ESP]) = v;
}
/* stdcall `ret 4*n` */
static void ret_n(GuestContext *ctx, uint32_t n) {
  ctx->eip = M32(ctx->r[ESP]);
  ctx->r[ESP] += 4u + 4u * n;
}
static uint32_t arg(GuestContext *ctx, uint32_t i) { return M32(ctx->r[ESP] + 4u + 4u * i); }

static uint32_t kcall0(GuestContext *ctx, uint32_t ord) {
  push(ctx, FAKE_RET);
  uc2_kernel_call(ctx, ord);
  return ctx->r[EAX];
}
static uint32_t kcall1(GuestContext *ctx, uint32_t ord, uint32_t a0) {
  push(ctx, a0);
  return kcall0(ctx, ord);
}
static uint32_t kcall3(GuestContext *ctx, uint32_t ord, uint32_t a0, uint32_t a1, uint32_t a2) {
  push(ctx, a2);
  push(ctx, a1);
  push(ctx, a0);
  return kcall0(ctx, ord);
}
static void kfast1(GuestContext *ctx, uint32_t ord, uint32_t ecx) {
  ctx->r[ECX] = ecx;
  kcall0(ctx, ord);
}
static void yield(GuestContext *ctx) { kcall0(ctx, O_NtYieldExecution); }

/* Lifted-style busy work: n iterations of a guest memory increment (a loop
 * with only register and flag updates would be folded by the compiler). */
static void spin(GuestContext *ctx, uint32_t n) {
  POLL(ctx);
  ctx->r[ECX] = n;
L:;
  POLL(ctx);
  D(D_SCRATCH + 0x80) = D(D_SCRATCH + 0x80) + 1u;
  {
    uint32_t a = ctx->r[ECX], r = a - 1u;
    ctx->r[ECX] = r;
    ctx->zf = r == 0;
  }
  if (!ctx->zf) goto L;
}

/* Waits (yielding) until every one of tg_nthreads threads arrived. */
static void barrier(GuestContext *ctx) {
  POLL(ctx);
  D(D_ARRIVED) = D(D_ARRIVED) + 1u;
L:;
  POLL(ctx);
  ctx->zf = D(D_ARRIVED) == tg_nthreads;
  if (ctx->zf) return;
  yield(ctx);
  goto L;
}

/* create_join: 1000 non-atomic increments, a yield between each. D_INSIDE
 * counts threads inside the read-modify-write; anything but 1 is a
 * violation of the single-runner property. */
void tg_inc_worker(GuestContext *ctx) {
  POLL(ctx);
  for (uint32_t i = 0; i < 1000; i++) {
    POLL(ctx);
    uint32_t in = D(D_INSIDE) + 1u;
    D(D_INSIDE) = in;
    if (in != 1u) D(D_VIOL) = D(D_VIOL) + 1u;
    uint32_t v = D(D_COUNT);
    spin(ctx, 20);
    D(D_COUNT) = v + 1u;
    D(D_INSIDE) = D(D_INSIDE) - 1u;
    yield(ctx);
  }
  ret_n(ctx, 1);
}

/* spinner_preempted: spins on D_FLAG with no kernel calls, counting in
 * D_BCOUNT. */
void tg_spin_flag(GuestContext *ctx) {
  POLL(ctx);
L:;
  POLL(ctx);
  D(D_BCOUNT) = D(D_BCOUNT) + 1u;
  {
    uint32_t a = D(D_FLAG);
    ctx->zf = a == 0;
  }
  if (ctx->zf) goto L;
  D(D_ORDER) = D(D_ORDER) * 10u + 1u;
  ret_n(ctx, 1);
}

/* spinner_preempted: KeDelayExecutionThread(10 ms), then sets D_FLAG. */
void tg_delay_then_set(GuestContext *ctx) {
  POLL(ctx);
  ctx->r[ESP] -= 8u;
  const uint32_t iv = ctx->r[ESP];
  M64(iv) = (uint64_t)(int64_t)-100000; /* 10 ms, relative */
  D(D_C0) = D(D_BCOUNT);
  kcall3(ctx, O_KeDelayExecutionThread, 0, 0, iv);
  D(D_C1) = D(D_BCOUNT); /* the spinner ran while this thread slept */
  ctx->r[ESP] += 8u;
  D(D_FLAG) = 1u;
  D(D_ORDER) = D(D_ORDER) * 10u + 2u;
  ret_n(ctx, 1);
}

/* irql/cli tests, thread B: counts until D_STOP. */
void tg_counter_spin(GuestContext *ctx) {
  POLL(ctx);
L:;
  POLL(ctx);
  D(D_BCOUNT) = D(D_BCOUNT) + 1u;
  {
    uint32_t a = D(D_STOP);
    ctx->zf = a == 0;
  }
  if (ctx->zf) goto L;
  ret_n(ctx, 1);
}

static void wait_bcount_above(GuestContext *ctx, uint32_t v) {
  POLL(ctx);
L:;
  POLL(ctx);
  {
    uint32_t a = D(D_BCOUNT);
    ctx->zf = a <= v;
  }
  if (ctx->zf) goto L;
}

static void spin_ticks(GuestContext *ctx, uint32_t ticks) {
  POLL(ctx);
  uint64_t t0 = uc2_rdtsc(ctx);
L:;
  POLL(ctx);
  ctx->zf = uc2_rdtsc(ctx) - t0 < ticks;
  if (ctx->zf) goto L;
}

/* irql_blocks_preemption, thread A. */
void tg_irql_holder(GuestContext *ctx) {
  POLL(ctx);
  wait_bcount_above(ctx, 0); /* B has run (A was preempted for it) */
  uint32_t old = kcall0(ctx, O_KeRaiseIrqlToDpcLevel);
  D(D_OLDIRQL) = old;
  D(D_IRQL_SEEN) = M8(ctx->fs_base + 0x24u);
  uint32_t c0 = D(D_BCOUNT);
  spin_ticks(ctx, tg_spin_ticks);
  uint32_t c1 = D(D_BCOUNT);
  D(D_C0) = c0;
  D(D_C1) = c1;
  kfast1(ctx, O_KfLowerIrql, old);
  D(D_IRQL_AFTER) = M8(ctx->fs_base + 0x24u);
  wait_bcount_above(ctx, c1); /* B runs again once A is preemptible */
  D(D_B_AFTER) = 1u;
  D(D_STOP) = 1u;
  ret_n(ctx, 1);
}

/* cli_blocks_preemption, thread A. */
void tg_cli_holder(GuestContext *ctx) {
  POLL(ctx);
  wait_bcount_above(ctx, 0);
  uc2_privileged(ctx, 0x00011050u, "Cli");
  D(D_IF_SEEN) = uc2_eflags_get(ctx) & 0x200u; /* what pushfd would push */
  uint32_t c0 = D(D_BCOUNT);
  spin_ticks(ctx, tg_spin_ticks);
  uint32_t c1 = D(D_BCOUNT);
  D(D_C0) = c0;
  D(D_C1) = c1;
  uc2_privileged(ctx, 0x00011051u, "Sti");
  D(D_IF_AFTER) = uc2_eflags_get(ctx) & 0x200u;
  wait_bcount_above(ctx, c1);
  D(D_B_AFTER) = 1u;
  D(D_STOP) = 1u;
  ret_n(ctx, 1);
}

/* runtime_preemption_stress: guest busy work between kernel calls whose
 * handler allocates; every other call goes through uc2_call_indirect with
 * the export's sentinel address. */
void tg_stress_worker(GuestContext *ctx) {
  POLL(ctx);
  for (uint32_t i = 0; i < 10000; i++) {
    POLL(ctx);
    spin(ctx, 2000 + (i & 1023)); /* guest work comparable to the handler's */
    if (i & 1) {
      push(ctx, FAKE_RET);
      uc2_call_indirect(ctx, 0xFFFE0000u + O_FscGetCacheSize * 4u);
    } else {
      kcall0(ctx, O_FscGetCacheSize);
    }
  }
  D(D_DONE) = D(D_DONE) + 1u;
  ret_n(ctx, 1);
}

/* tls_copy: reads the TLS block the way the game does (fs:[4] + index * 4)
 * and copies it out to the result slot at the start context. */
void tg_tls_reader(GuestContext *ctx) {
  POLL(ctx);
  const uint32_t r = arg(ctx, 0);
  const uint32_t idx = M32(tg_tls_index_addr);
  const uint32_t sb = M32(ctx->fs_base + 0x04u);
  const uint32_t p = M32(sb + idx * 4u);
  M32(r + 0) = p;
  M32(r + 4) = M32(M32(ctx->fs_base + 0x28u) + 0x28u); /* KTHREAD.TlsData */
  M32(r + 8) = sb;
  for (uint32_t i = 0; i < tg_tls_bytes; i++) M8(r + 16 + i) = M8(p + i);
  M32(p) = r; /* scribble on our own block: other threads must not see it */
  barrier(ctx);
  M32(r + 12) = M32(p);
  ret_n(ctx, 1);
}

/* tls_copy, PsCreateSystemThreadEx path: TlsData, StackBase and the number
 * of non-zero bytes in the TlsDataSize area (tg_tls_bytes). */
void tg_tls_kernel(GuestContext *ctx) {
  POLL(ctx);
  const uint32_t r = arg(ctx, 0);
  const uint32_t kt = M32(ctx->fs_base + 0x28u);
  const uint32_t tls = M32(kt + 0x28u);
  M32(r + 0) = tls;
  M32(r + 4) = M32(ctx->fs_base + 0x04u);
  uint32_t nz = 0;
  for (uint32_t i = 0; i < tg_tls_bytes; i++) nz += M8(tls + i) != 0;
  M32(r + 8) = nz;
  M32(tls) = 0xA5A5A5A5u;
  barrier(ctx);
  ret_n(ctx, 1);
}

/* hooks test, thread B: counts and yields until D_STOP. */
void tg_yield_counter(GuestContext *ctx) {
  POLL(ctx);
L:;
  POLL(ctx);
  D(D_BCOUNT) = D(D_BCOUNT) + 1u;
  yield(ctx);
  {
    uint32_t a = D(D_STOP);
    ctx->zf = a == 0;
  }
  if (ctx->zf) goto L;
  ret_n(ctx, 1);
}

void tg_nop(GuestContext *ctx) { ret_n(ctx, 0); }

/* hooks test, thread A: with pending_yield forced before each hook call, the
 * hook's exit must hand the token to B (B's count moves). */
void tg_hooks_pending(GuestContext *ctx) {
  POLL(ctx);
L:; /* yield until B has run once (no timer preemption in this test) */
  yield(ctx);
  ctx->zf = D(D_BCOUNT) == 0;
  if (ctx->zf) goto L;
  uint32_t mask = 0, c0;
#define PROBE(bit, call)       \
  c0 = D(D_BCOUNT);            \
  tg_set_pending();            \
  call;                        \
  if (D(D_BCOUNT) != c0) mask |= (bit);
  PROBE(H_KERNEL_CALL, kcall0(ctx, O_KeQueryPerformanceCounter));
  PROBE(H_CALL_INDIRECT_KERNEL,
        (push(ctx, FAKE_RET), uc2_call_indirect(ctx, 0xFFFE0000u + O_KeQueryPerformanceCounter * 4u)));
  PROBE(H_JUMP_INDIRECT_KERNEL,
        (push(ctx, FAKE_RET), uc2_jump_indirect(ctx, 0xFFFE0000u + O_KeQueryPerformanceCounter * 4u)));
  PROBE(H_CALL_INDIRECT_GUEST, (push(ctx, FAKE_RET), uc2_call_indirect(ctx, A_NOP)));
  PROBE(H_CPUID, (ctx->r[EAX] = 0, uc2_cpuid(ctx)));
  PROBE(H_RDTSC, (void)uc2_rdtsc(ctx));
  PROBE(H_PRIVILEGED, uc2_privileged(ctx, 0x000110A0u, "Wbinvd"));
  PROBE(H_SET_IF, uc2_set_if(ctx, 0x000110A1u, 1));
  PROBE(H_STORE_TABLE, uc2_store_table(ctx, 0x000110A2u, tg_base + D_SCRATCH, 0));
  PROBE(H_INTERRUPT, (ctx->r[EAX] = 2, uc2_interrupt(ctx, 0x000110A3u, 0x2D)));
#undef PROBE
  D(D_HOOKMASK) = mask;
  D(D_STOP) = 1u;
  ret_n(ctx, 1);
}

/* R9: PsTerminateSystemThread two guest frames deep. */
static void deep2(GuestContext *ctx) {
  POLL(ctx);
  kcall1(ctx, O_PsTerminateSystemThread, 0x1234u);
  D(D_AFTER_TERM) = 1u; /* never reached */
}
static void deep1(GuestContext *ctx) {
  POLL(ctx);
  deep2(ctx);
  D(D_AFTER_TERM) = 2u;
}
void tg_terminate_deep(GuestContext *ctx) {
  POLL(ctx);
  deep1(ctx);
  D(D_AFTER_TERM) = 3u;
  ret_n(ctx, 1);
}

void tg_set_flag(GuestContext *ctx) {
  POLL(ctx);
  D(D_FLAG) = arg(ctx, 0);
  ret_n(ctx, 1);
}

/* KPCR fields as guest code sees them, written to the start context. */
void tg_kpcr_probe(GuestContext *ctx) {
  POLL(ctx);
  const uint32_t r = arg(ctx, 0), f = ctx->fs_base;
  uint16_t fcw;
  __asm__ volatile("fnstcw %0" : "=m"(fcw));
  M32(r + 0x00) = M32(f + 0x00);
  M32(r + 0x04) = M32(f + 0x04);
  M32(r + 0x08) = M32(f + 0x08);
  M32(r + 0x0C) = M32(f + 0x18);
  M32(r + 0x10) = M32(f + 0x1C);
  M32(r + 0x14) = M32(f + 0x20);
  M32(r + 0x18) = M8(f + 0x24);
  M32(r + 0x1C) = M32(f + 0x28);
  M32(r + 0x20) = M32(f + 0x58);
  M32(r + 0x24) = ctx->r[ESP];
  M32(r + 0x28) = uc2_eflags_get(ctx);
  M32(r + 0x2C) = ctx->fcw;
  M32(r + 0x30) = fcw;
  M32(r + 0x34) = _mm_getcsr();
  M32(r + 0x38) = M32(f + 0x278); /* XAPI's debug-monitor pointer (Prcb + 0x250) */
  M32(r + 0x3C) = f;
  ret_n(ctx, 1);
}

/* An XAPI-style SystemRoutine(StartRoutine, StartContext): calls the start
 * routine, then PsTerminateSystemThread(0x77) (as XapiThreadStartup does). */
void tg_system_routine(GuestContext *ctx) {
  POLL(ctx);
  const uint32_t start = arg(ctx, 0), context = arg(ctx, 1);
  push(ctx, context);
  push(ctx, FAKE_RET);
  uc2_call_indirect(ctx, start);
  kcall1(ctx, O_PsTerminateSystemThread, 0x77u);
  uc2_interrupt(ctx, 0x000110F0u, 3); /* the int3 after it: never reached */
}

/* delays_overlap: KeDelayExecutionThread(start context, in ms). */
void tg_delay_arg(GuestContext *ctx) {
  POLL(ctx);
  const int64_t ms = arg(ctx, 0);
  ctx->r[ESP] -= 8u;
  const uint32_t iv = ctx->r[ESP];
  M64(iv) = (uint64_t)(-ms * 10000);
  kcall3(ctx, O_KeDelayExecutionThread, 0, 1, iv);
  ctx->r[ESP] += 8u;
  ret_n(ctx, 1);
}

/* rmw_not_split: 100000 times `inc dword [D_COUNT]` (no lock prefix): one
 * guest instruction, so no poll between its load and its store. The extra
 * guest-memory work inside it widens the window a preemption at an
 * arbitrary host instruction would hit. */
void tg_rmw_worker(GuestContext *ctx) {
  POLL(ctx);
  ctx->r[ECX] = 100000;
L:;
  POLL(ctx);
  {
    uint32_t a = D(D_COUNT);
    for (uint32_t k = 0; k < 64; k++) D(D_SCRATCH + 0x84) = D(D_SCRATCH + 0x84) + 1u;
    uint32_t r = a + 1u;
    D(D_COUNT) = r;
    ctx->zf = r == 0;
  }
  {
    uint32_t a = ctx->r[ECX], r = a - 1u;
    ctx->r[ECX] = r;
    ctx->zf = r == 0;
  }
  if (!ctx->zf) goto L;
  D(D_DONE) = D(D_DONE) + 1u;
  ret_n(ctx, 1);
}
