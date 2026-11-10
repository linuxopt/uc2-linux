/* Lifted difftest runner (x86-64): runs each case's lifted C function
 * (uc2dt_case_fns[index], generated into cases.c) on a GuestContext loaded
 * from the same state the native runner starts from, and writes the same
 * result format (see difftest.h).
 *
 * FXSAVE image <-> GuestContext:
 *   FCW/FSW: bytes 0/2. ctx->fsw keeps the whole FSW; its TOP field is
 *     ignored on output, ctx->ftop (= (FSW >> 11) & 7) is authoritative.
 *     The output FSW is uc2_x87_fsw(ctx): the host's exception flags folded
 *     in (the host FSW is cleared before the case runs).
 *   FTW: byte 4 is the abridged tag byte (bit p set <=> physical register p
 *     is non-empty); ctx->ftw holds exactly that byte (upper 8 bits zero)
 *     and is written back unchanged in encoding.
 *   ST(i): bytes 32+16i (10 significant bytes) in logical order;
 *     ctx->st[(ftop + i) & 7] = ST(i), as bytes into a zeroed long double
 *     (never through the host x87).
 *   MMp is physical register p: bytes 0-7 of ctx->st[p] (guest.h, R39), so
 *     MMX state is loaded and stored with ST(i), FTW and TOP.
 *   MXCSR: byte 24; the output is the host MXCSR after the case (guest.h:
 *     the host accumulates the sticky exception flags). XMMi: bytes 160+16i.
 * Other image bytes are copied from the input unchanged. */
#define _GNU_SOURCE
#include "difftest.h"
#include <uc2rt/guest.h>

extern const uc2_fn uc2dt_case_fns[];
extern const uint32_t uc2dt_case_count;

static void load_ctx(GuestContext *ctx, const dt_cpu *c) {
  memset(ctx, 0, sizeof *ctx);
  memcpy(ctx->r, c->regs, sizeof ctx->r);
  /* IF (bit 9): user-mode code runs with IF=1 and popfd cannot clear it,
   * so the native guest sees it in pushfd images. */
  uc2_eflags_set(ctx, c->eflags | 0x200u);
  const uint8_t *fx = c->fx;
  memcpy(&ctx->fcw, fx + 0, 2);
  memcpy(&ctx->fsw, fx + 2, 2);
  ctx->ftw = fx[4];
  ctx->ftop = (ctx->fsw >> 11) & 7;
  for (uint32_t i = 0; i < 8; i++) {
    /* Bytes only: a long double assignment would go through the host x87
     * (fldt/fstpt) and could raise or record FP exceptions. */
    const uint8_t *slot = fx + 32 + 16 * i;
    uint32_t p = (ctx->ftop + i) & 7;
    memset(&ctx->st[p], 0, sizeof ctx->st[p]);
    memcpy(&ctx->st[p], slot, 10);
  }
  memcpy(&ctx->mxcsr, fx + 24, 4);
  for (int i = 0; i < 8; i++) memcpy(&ctx->xmm[i], fx + 160 + 16 * i, 16);
}

static void store_ctx(dt_cpu *out, const GuestContext *ctx, const dt_cpu *in) {
  memcpy(out->regs, ctx->r, sizeof out->regs);
  out->eflags = uc2_eflags_get(ctx);
  uint8_t *fx = out->fx;
  memcpy(fx, in->fx, 512);
  memcpy(fx + 0, &ctx->fcw, 2);
  uint16_t fsw = (uint16_t)((ctx->fsw & ~0x3800u) | ((ctx->ftop & 7u) << 11));
  memcpy(fx + 2, &fsw, 2);
  fx[4] = (uint8_t)ctx->ftw;
  for (uint32_t i = 0; i < 8; i++) {
    uint8_t *slot = fx + 32 + 16 * i;
    memset(slot, 0, 16);
    memcpy(slot, &ctx->st[(ctx->ftop + i) & 7], 10);
  }
  memcpy(fx + 24, &ctx->mxcsr, 4);
  for (int i = 0; i < 8; i++) memcpy(fx + 160 + 16 * i, &ctx->xmm[i], 16);
}

static void run(const dt_case *c, uint32_t index, dt_result *r) {
  if (index >= uc2dt_case_count) {
    fprintf(stderr, "difftest: case %u has no lifted function\n", index);
    _exit(3);
  }
  uint8_t *data = uc2_mem + DT_DATA, *stack = uc2_mem + DT_STACK, *code = uc2_mem + DT_CODE;
  static dt_snapshot snap;
  dt_setup_memory(data, stack, code, c, &snap);
  static GuestContext ctx;
  load_ctx(&ctx, &c->cpu);
  ctx.fs_base = c->fs_base;
  uc2_set_host_fcw(ctx.fcw);
  uc2_set_host_mxcsr(ctx.mxcsr);
  /* The host FSW accumulates the case's exception flags (guest.h, x87
   * helpers): start it clear, fold it into the result FSW afterwards. */
  uc2_fpu_fnclex();
  uc2dt_case_fns[index](&ctx);
  ctx.fsw = uc2_x87_fsw(&ctx);
  ctx.mxcsr = _mm_getcsr();
  store_ctx(&r->cpu, &ctx, &c->cpu);
  dt_record_diffs(r, data, stack, &snap);
}

int main(int argc, char **argv) {
  void *base = mmap(NULL, 1ull << 32, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (base == MAP_FAILED) dt_die("reserve guest space");
  uc2_mem = base;
  uint32_t pages[3] = {DT_DATA, DT_STACK, DT_CODE};
  for (int i = 0; i < 3; i++)
    if (mprotect(uc2_mem + pages[i], DT_PAGE, PROT_READ | PROT_WRITE) != 0) dt_die("mprotect");
  return dt_main(argc, argv, run);
}
