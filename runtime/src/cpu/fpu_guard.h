// Brackets runtime (C++) code that runs between guest instructions.
//
// The lifted code keeps the guest x87 control word, the sticky x87 exception
// flags and the SSE control/status register in the host registers (see the
// x87/SSE helper section of guest.h). Runtime code needs the host defaults
// (FCW 0x037F, MXCSR 0x1F80), so the guard saves the guest state, installs the
// defaults, and on destruction restores the guest state exactly, including the
// pending guest FSW exception flags and the sticky MXCSR flags.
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
  uint8_t *x87_env() { return env_; }
  uint16_t saved_fcw() const { uint16_t v; std::memcpy(&v, env_, 2); return v; }
  void set_saved_fcw(uint16_t v) { std::memcpy(env_, &v, 2); }
  uint16_t saved_fsw() const { uint16_t v; std::memcpy(&v, env_ + 4, 2); return v; }
  void set_saved_fsw(uint16_t v) { std::memcpy(env_ + 4, &v, 2); }
  // The saved guest MXCSR (sticky flags included).
  uint32_t saved_mxcsr() const { return mxcsr_; }
  void set_saved_mxcsr(uint32_t v) { mxcsr_ = v; }

  FpuGuard() {
    prev_ = slot();
    slot() = this;
    // fnstenv stores FCW, FSW (exception flags, C0-C3, TOP) and the tag word,
    // then masks every x87 exception.
    __asm__ volatile("fnstenv %0" : "=m"(env_) : : "memory");
    mxcsr_ = _mm_getcsr();
    static const uint16_t fcw = kRuntimeFcw;
    __asm__ volatile("fnclex\n\tfldcw %0" : : "m"(fcw) : "memory");
    _mm_setcsr(kRuntimeMxcsr);
  }
  ~FpuGuard() {
    _mm_setcsr(mxcsr_);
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
};

}  // namespace uc2rt
