// KeSaveFloatingPointState / KeRestoreFloatingPointState (R10).
//
// The guest FP state is split: the GuestContext holds FCW (mirror), C0-C3,
// TOP, the tags and the registers; the host FPU holds the sticky x87
// exception flags and MXCSR, which FpuGuard saved on entry to the kernel
// call (R8). Save composes the guest environment from both into the caller's
// KFLOATING_SAVE (nxdk xboxkrnl.h: 8 ULONGs), Restore puts it back, and the
// guard's destructor reloads the host part. The buffer is opaque to the
// caller (only Restore reads it):
//   +0  ControlWord   FCW
//   +4  StatusWord    FSW (flags, C0-C3, TOP; B = ES), as fnstsw would see it
//   +8  ErrorOffset, +12 ErrorSelector, +16 DataOffset, +20 DataSelector: 0
//       (the lifting keeps no instruction or operand pointers; fnstenv also
//       stores 0)
//   +24 Cr0NpxState   the x87 tag byte (ctx.ftw: bit p = register p in use)
//   +28 Spare1        MXCSR, sticky flags included
// The x87 register contents are not saved: a DPC (DSOUND's caller, see the
// fs:[58h] note in thread.h) runs on its own guest thread with its own
// registers, so it cannot clobber the interrupted thread's.
#include "cpu/fpu_guard.h"
#include "kernel/dispatch.h"

using namespace uc2rt;

namespace {
FpuGuard &guard() {
  FpuGuard *g = FpuGuard::current();
  if (!g) fatal(77, "KeSave/RestoreFloatingPointState outside a kernel call");
  return *g;
}
}  // namespace

UC2_KERNEL(KeSaveFloatingPointState) {
  FpuGuard &g = guard();
  const uint32_t buf = a[0];
  uint32_t fsw = ((c.fsw | g.saved_fsw()) & 0xFFu) | (c.fsw & UC2_FSW_CC) | ((c.ftop & 7u) << 11);
  if (fsw & UC2_FSW_ES) fsw |= UC2_FSW_B;
  M32(buf + 0) = g.saved_fcw();
  M32(buf + 4) = fsw;
  M32(buf + 8) = 0;
  M32(buf + 12) = 0;
  M32(buf + 16) = 0;
  M32(buf + 20) = 0;
  M32(buf + 24) = c.ftw & 0xFFu;
  M32(buf + 28) = g.saved_mxcsr();
  return 0;  // STATUS_SUCCESS
}

UC2_KERNEL(KeRestoreFloatingPointState) {
  FpuGuard &g = guard();
  const uint32_t buf = a[0];
  // As fldcw/fldenv: the reserved FCW bits read as the CPU keeps them.
  const uint16_t fcw = uint16_t((M16(buf + 0) & 0x1F3Fu) | 0x40u);
  c.fcw = fcw;
  g.set_saved_fcw(fcw);
  const uint16_t fsw = M16(buf + 4);
  c.fsw = fsw;  // flags and C0-C3; the host's flags are cleared (fldenv)
  c.ftop = (fsw >> 11) & 7u;
  g.set_saved_fsw(uint16_t(g.saved_fsw() & ~0x00FFu));
  c.ftw = uint16_t(M32(buf + 24) & 0xFFu);
  // Bits 16-31 would make the guard's ldmxcsr fault; a buffer from Save never has them.
  const uint32_t mxcsr = M32(buf + 28) & 0xFFFFu;
  c.mxcsr = mxcsr;
  g.set_saved_mxcsr(mxcsr);
  return 0;
}
