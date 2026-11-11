/* Guest functions for test_sync; see sync_guest.h. */
#include "sync_guest.h"

uint32_t sg_scratch;

#define FAKE_RET 0x00011FF0u
#define POLL(ctx) \
  if (__builtin_expect((ctx)->preempt, 0)) uc2_safepoint(ctx)

enum { O_KeQueryPerformanceCounter = 126 };

static void push(GuestContext *ctx, uint32_t v) {
  ctx->r[ESP] -= 4u;
  M32(ctx->r[ESP]) = v;
}
static uint32_t arg(GuestContext *ctx, uint32_t i) { return M32(ctx->r[ESP] + 4u + 4u * i); }
/* stdcall `ret 4*n` */
static void ret_n(GuestContext *ctx, uint32_t n) {
  ctx->eip = M32(ctx->r[ESP]);
  ctx->r[ESP] += 4u + 4u * n;
}

static void spin(GuestContext *ctx, uint32_t n) {
  POLL(ctx);
  ctx->r[ECX] = n;
L:;
  POLL(ctx);
  M32(sg_scratch) = M32(sg_scratch) + 1u;
  {
    uint32_t r = ctx->r[ECX] - 1u;
    ctx->r[ECX] = r;
    ctx->zf = r == 0;
  }
  if (!ctx->zf) goto L;
}

static void waitflag(GuestContext *ctx, uint32_t addr) {
  POLL(ctx);
L:;
  POLL(ctx);
  ctx->zf = M32(addr) == 0;
  if (ctx->zf) goto L;
}

void sg_run(GuestContext *ctx) {
  POLL(ctx);
  ctx->r[ESI] = arg(ctx, 0);
L:;
  POLL(ctx);
  {
    const uint32_t rec = ctx->r[ESI];
    const uint32_t op = M32(rec + SG_R_OP), ord = M32(rec + SG_R_ORD), nw = M32(rec + SG_R_N);
    const uint32_t n = nw & 0xFFu, ind = nw >> 8, res = M32(rec + SG_R_RES);
    uint32_t a[8];
    for (uint32_t i = 0; i < 8; i++) {
      a[i] = M32(rec + SG_R_ARGS + 4u * i);
      if (ind & (1u << i)) a[i] = M32(a[i]);
    }
    if (op == SG_END) {
      ret_n(ctx, 1);
      return;
    }
    switch (op) {
      case SG_KCALL:
      case SG_KCALL64:
      case SG_KFAST: {
        const uint32_t first = op == SG_KFAST ? 2u : 0u;
        for (uint32_t i = n; i-- > first;) push(ctx, a[i]);
        if (op == SG_KFAST) {
          ctx->r[ECX] = a[0];
          ctx->r[EDX] = a[1];
        }
        push(ctx, FAKE_RET);
        uc2_kernel_call(ctx, ord);
        if (res) {
          M32(res) = ctx->r[EAX];
          if (op == SG_KCALL64) M32(res + 4u) = ctx->r[EDX];
        }
        break;
      }
      case SG_SPIN: spin(ctx, a[0]); break;
      case SG_STORE: M32(a[0]) = a[1]; break;
      case SG_INC: M32(a[0]) = M32(a[0]) + 1u; break;
      case SG_WAITFLAG: waitflag(ctx, a[0]); break;
      case SG_COPY: M32(a[1]) = M32(a[0]); break;
      default: break;
    }
    ctx->r[ESI] = rec + SG_REC;
  }
  goto L;
}

static void tsc_to(GuestContext *ctx, uint32_t addr) {
  push(ctx, FAKE_RET);
  uc2_kernel_call(ctx, O_KeQueryPerformanceCounter);
  M32(addr) = ctx->r[EAX];
  M32(addr + 4u) = ctx->r[EDX];
}

void sg_dpc(GuestContext *ctx) {
  POLL(ctx);
  const uint32_t rec = arg(ctx, 1);
  M32(rec) = M32(rec) + 1u;
  M32(rec + 4u) = arg(ctx, 0);
  M32(rec + 8u) = arg(ctx, 2);
  M32(rec + 12u) = arg(ctx, 3);
  M32(rec + 16u) = M8(ctx->fs_base + 0x24u);
  M32(rec + 20u) = M32(ctx->fs_base + 0x58u);
  tsc_to(ctx, rec + 24u);
  M32(rec + 32u) = M32(ctx->fs_base + 0x28u);
  ret_n(ctx, 4);
}

void sg_apc(GuestContext *ctx) {
  POLL(ctx);
  const uint32_t rec = arg(ctx, 0);
  M32(rec) = M32(rec) + 1u;
  M32(rec + 4u) = arg(ctx, 1);
  M32(rec + 8u) = arg(ctx, 2);
  M32(rec + 12u) = M32(ctx->fs_base + 0x28u);
  ret_n(ctx, 3);
}

void sg_sync_routine(GuestContext *ctx) {
  POLL(ctx);
  const uint32_t rec = arg(ctx, 0);
  M32(rec) = M32(rec) + 1u;
  M32(rec + 4u) = M8(ctx->fs_base + 0x24u);
  ctx->r[EAX] = 1;
  ret_n(ctx, 1);
}
