/* Hand-written "lifted" guest functions for test_threads (thread_guest.c):
 * `void f(GuestContext *)`, compiled as C with the generated code's flags,
 * written the way xrecomp emits code (guest memory through M32, flags stored
 * in ctx, loops as gotos, the safepoint poll at every function entry and
 * loop header). Their data lives at tg_base + D_* in guest memory. */
#ifndef UC2RT_THREAD_GUEST_H
#define UC2RT_THREAD_GUEST_H
#include <uc2rt/guest.h>

#ifdef __cplusplus
extern "C" {
#endif

extern uint32_t tg_base;           /* guest address of the shared data page */
extern uint32_t tg_tls_index_addr; /* tls_copy: guest address of the TLS index */
extern uint32_t tg_tls_bytes;      /* tls_copy: bytes of the TLS block to copy out */
extern uint32_t tg_nthreads;       /* barrier width */
extern uint32_t tg_spin_ticks;     /* irql/cli tests: TSC ticks to spin while protected */
void tg_set_pending(void);         /* test_threads.cpp: forces pending_yield on the caller */

enum {
  D_COUNT = 0x00, D_VIOL = 0x04, D_INSIDE = 0x08, D_FLAG = 0x0C, D_BCOUNT = 0x10, D_STOP = 0x14,
  D_C0 = 0x18, D_C1 = 0x1C, D_IRQL_SEEN = 0x20, D_B_AFTER = 0x24, D_IF_SEEN = 0x28,
  D_IF_AFTER = 0x2C, D_OLDIRQL = 0x30, D_IRQL_AFTER = 0x34, D_ARRIVED = 0x38, D_AFTER_TERM = 0x3C,
  D_HOOKMASK = 0x40, D_DONE = 0x44, D_ORDER = 0x48, D_SCRATCH = 0x100, D_RESULTS = 0x400,
  RESULT_STRIDE = 0x100
};

void tg_inc_worker(GuestContext *ctx);
void tg_spin_flag(GuestContext *ctx);
void tg_delay_then_set(GuestContext *ctx);
void tg_counter_spin(GuestContext *ctx);
void tg_irql_holder(GuestContext *ctx);
void tg_cli_holder(GuestContext *ctx);
void tg_stress_worker(GuestContext *ctx);
void tg_tls_reader(GuestContext *ctx);
void tg_tls_kernel(GuestContext *ctx);
void tg_yield_counter(GuestContext *ctx);
void tg_hooks_pending(GuestContext *ctx);
void tg_nop(GuestContext *ctx);
void tg_terminate_deep(GuestContext *ctx);
void tg_set_flag(GuestContext *ctx);
void tg_kpcr_probe(GuestContext *ctx);
void tg_system_routine(GuestContext *ctx);
void tg_delay_arg(GuestContext *ctx);
void tg_rmw_worker(GuestContext *ctx);

/* Guest addresses of the functions above (the test's function table). */
enum {
  A_INC_WORKER = 0x11000, A_SPIN_FLAG = 0x11010, A_DELAY_THEN_SET = 0x11020, A_COUNTER_SPIN = 0x11030,
  A_IRQL_HOLDER = 0x11040, A_CLI_HOLDER = 0x11050, A_STRESS_WORKER = 0x11060, A_TLS_READER = 0x11070,
  A_TLS_KERNEL = 0x11080, A_YIELD_COUNTER = 0x11090, A_HOOKS_PENDING = 0x110A0, A_NOP = 0x110B0,
  A_TERMINATE_DEEP = 0x110C0, A_SET_FLAG = 0x110D0, A_KPCR_PROBE = 0x110E0, A_SYSTEM_ROUTINE = 0x110F0,
  A_DELAY_ARG = 0x11100, A_RMW_WORKER = 0x11110
};

/* Hook bits of tg_hooks_pending (D_HOOKMASK): set when the other thread ran
 * across the hook call with pending_yield forced. */
enum {
  H_KERNEL_CALL = 1 << 0, H_CALL_INDIRECT_KERNEL = 1 << 1, H_JUMP_INDIRECT_KERNEL = 1 << 2,
  H_CALL_INDIRECT_GUEST = 1 << 3, H_CPUID = 1 << 4, H_RDTSC = 1 << 5, H_PRIVILEGED = 1 << 6,
  H_SET_IF = 1 << 7, H_STORE_TABLE = 1 << 8, H_INTERRUPT = 1 << 9, H_ALL = (1 << 10) - 1
};

#ifdef __cplusplus
}
#endif
#endif
