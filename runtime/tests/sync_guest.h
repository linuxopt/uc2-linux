/* Hand-written "lifted" guest functions for test_sync (sync_guest.c), in the
 * style of thread_guest.c: guest memory through M32, the safepoint poll at
 * every function entry and loop header, kernel calls through
 * uc2_kernel_call with the return address pushed.
 *
 * sg_run(script) interprets a script the test writes into guest memory, so
 * each test can make a guest thread perform its own sequence of kernel calls.
 * A script is an array of SG_REC-byte records:
 *   +0  op (SG_*)        +4  kernel ordinal
 *   +8  number of args | (indirection mask << 8): arg i is read from guest
 *       memory at args[i] when bit i is set (handles written by an earlier call)
 *   +12 args[0..7]       +44 result address (0: none)
 */
#ifndef UC2RT_SYNC_GUEST_H
#define UC2RT_SYNC_GUEST_H
#include <uc2rt/guest.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  SG_END = 0,
  SG_KCALL = 1,    /* stdcall kernel call; EAX -> result */
  SG_KCALL64 = 2,  /* same; EAX -> result, EDX -> result + 4 */
  SG_KFAST = 3,    /* fastcall: ECX = args[0], EDX = args[1], the rest on the stack */
  SG_SPIN = 4,     /* args[0] iterations of guest memory work (a loop with a poll) */
  SG_STORE = 5,    /* M32(args[0]) = args[1] */
  SG_INC = 6,      /* M32(args[0]) += 1 */
  SG_WAITFLAG = 7, /* loop (with a poll) until M32(args[0]) != 0 */
  SG_COPY = 8,     /* M32(args[1]) = M32(args[0]) */
};
enum { SG_REC = 48, SG_R_OP = 0, SG_R_ORD = 4, SG_R_N = 8, SG_R_ARGS = 12, SG_R_RES = 44 };

extern uint32_t sg_scratch; /* guest address of a word SG_SPIN increments */

/* sg_run(script): stdcall, 1 arg. */
void sg_run(GuestContext *ctx);
/* DPC routine: stdcall (Dpc, DeferredContext, SystemArgument1, SystemArgument2).
 * DeferredContext points at a record: +0 count, +4 Dpc, +8 Arg1, +12 Arg2,
 * +16 KPCR.Irql, +20 KPCR.DpcRoutineActive, +24 TSC (64-bit), +32 KTHREAD. */
void sg_dpc(GuestContext *ctx);
/* User APC routine: stdcall (NormalContext, SystemArgument1, SystemArgument2).
 * NormalContext: +0 count, +4 Arg1, +8 Arg2, +12 KTHREAD it ran on. */
void sg_apc(GuestContext *ctx);
/* KeSynchronizeExecution routine: stdcall (Context); Context: +0 count,
 * +4 KPCR.Irql. Returns TRUE. */
void sg_sync_routine(GuestContext *ctx);

enum { A_SG_RUN = 0x12000, A_SG_DPC = 0x12010, A_SG_APC = 0x12020, A_SG_SYNC = 0x12030 };

#ifdef __cplusplus
}
#endif
#endif
