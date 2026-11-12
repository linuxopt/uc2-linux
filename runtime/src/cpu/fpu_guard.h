// Brackets runtime (C++) code that runs between guest instructions.
//
// The lifted code keeps the guest x87 control word, the sticky x87 exception
// flags and the SSE control/status register in the host registers (see the
// x87/SSE helper section of guest.h). Runtime code needs the host defaults
// (FCW 0x037F, MXCSR 0x1F80), so the guard saves the guest state, installs the
// defaults, and on destruction restores the guest state exactly, including the
// pending guest FSW exception flags and the sticky MXCSR flags. The guest's
// pending x87 flags stay set while runtime code runs (all are masked).
#pragma once
#include <xmmintrin.h>

#include <cstdint>
#include <cstring>

namespace uc2rt {

class FpuGuard {
 public:
  static constexpr uint16_t kRuntimeFcw = 0x037F;
  static constexpr uint32_t kRuntimeMxcsr = 0x1F80;

  // The innermost live guard of the calling thread (nullptr outside runtime
  // code). Handlers such as KeSaveFloatingPointState / KeRestoreFloatingPointState
  // use it to read and change the *guest's* FP state, which the guard holds
  // while the handler runs with the runtime defaults.
  static FpuGuard *current() { return slot(); }
  // Forgets the calling thread's guards: for a guest thread whose frames were
  // abandoned by thread_exit (R9).
  static void reset_thread() { slot() = nullptr; }
  // Makes `g` the innermost guard again: for frames abandoned by a C++
  // exception continuation (cpu/eh.cpp), whose guards never ran their
  // destructors.
  static void set_current(FpuGuard *g) { slot() = g; }

  // The saved guest x87 environment: the 28-byte fnstenv image (FCW at byte 0,
  // FSW at 4, tag word at 8). The destructor restores whatever is in it.
  // Taken on first use (runtime code doesn't touch the x87 stack, so the
  // tags and TOP are still the guest's then).
  uint8_t *x87_env() {
    if (!full_) {
      __asm__ volatile("fnstenv %0" : "=m"(env_) : : "memory");
      std::memcpy(env_, &fcw_, 2);
      std::memcpy(env_ + 4, &fsw_, 2);
      static const uint16_t fcw = kRuntimeFcw;
      __asm__ volatile("fldcw %0" : : "m"(fcw) : "memory");  // fnstenv masked everything
      full_ = true;
    }
    return env_;
  }
  uint16_t saved_fcw() const {
    uint16_t v = fcw_;
    if (full_) std::memcpy(&v, env_, 2);
    return v;
  }
  void set_saved_fcw(uint16_t v) {
    fcw_ = v;
    if (full_) std::memcpy(env_, &v, 2);
  }
  uint16_t saved_fsw() const {
    uint16_t v = fsw_;
    if (full_) std::memcpy(&v, env_ + 4, 2);
    return v;
  }
  void set_saved_fsw(uint16_t v) {
    fsw_ = v;
    if (full_) std::memcpy(env_ + 4, &v, 2);
  }
  // The saved guest MXCSR (sticky flags included).
  uint32_t saved_mxcsr() const { return mxcsr_; }
  void set_saved_mxcsr(uint32_t v) { mxcsr_ = v; }

  // Every kernel call and hook passes through here, so the common case is
  // cheap: the guest's FCW, FSW and MXCSR are read, and only what differs
  // from the runtime defaults is changed. (fnstenv/fldenv on every call cost
  // about 45% of the CPU in a long match, with the game asking the kernel
  // for the time for each of its sounds.) The guest state still comes back
  // exactly: FCW and MXCSR always, and the full environment whenever the
  // runtime changed the x87 status (flags, condition codes, TOP) or a
  // handler edited the saved environment.
  FpuGuard() {
    prev_ = slot();
    slot() = this;
    __asm__ volatile("fnstcw %0\n\tfnstsw %1" : "=m"(fcw_), "=m"(fsw_) : : "memory");
    mxcsr_ = _mm_getcsr();
    if (fcw_ != kRuntimeFcw) {
      static const uint16_t fcw = kRuntimeFcw;
      __asm__ volatile("fldcw %0" : : "m"(fcw) : "memory");
    }
    if (mxcsr_ != kRuntimeMxcsr) _mm_setcsr(kRuntimeMxcsr);
  }
  ~FpuGuard() {
    _mm_setcsr(mxcsr_);  // always: runtime code raises sticky SSE flags (inexact)
    if (!full_) {
      uint16_t fsw_now;
      __asm__ volatile("fnstsw %0" : "=m"(fsw_now) : : "memory");
      if (fsw_now == fsw_) {
        if (fcw_ != kRuntimeFcw) __asm__ volatile("fldcw %0" : : "m"(fcw_) : "memory");
        slot() = prev_;
        return;
      }
      x87_env();  // the runtime changed the status: restore all of it
    }
    // fnclex drops whatever the runtime raised; fldenv re-raises exactly the
    // guest's flags and restores FCW, C0-C3, TOP and the tags.
    __asm__ volatile("fnclex\n\tfldenv %0" : : "m"(env_) : "memory");
    slot() = prev_;
  }
  FpuGuard(const FpuGuard &) = delete;
  FpuGuard &operator=(const FpuGuard &) = delete;

 private:
  static FpuGuard *&slot() {
    static thread_local FpuGuard *p = nullptr;
    return p;
  }
  FpuGuard *prev_;
  alignas(4) uint8_t env_[28];
  uint32_t mxcsr_;
  uint16_t fcw_ = 0, fsw_ = 0;  // the guest's, at entry
  bool full_ = false;           // env_ holds the full saved environment
};

}  // namespace uc2rt
