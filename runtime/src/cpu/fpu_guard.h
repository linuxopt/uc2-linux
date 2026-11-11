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

namespace uc2rt {

class FpuGuard {
 public:
  static constexpr uint16_t kRuntimeFcw = 0x037F;
  static constexpr uint32_t kRuntimeMxcsr = 0x1F80;

  FpuGuard() {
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
  }
  FpuGuard(const FpuGuard &) = delete;
  FpuGuard &operator=(const FpuGuard &) = delete;

 private:
  alignas(4) uint8_t env_[28];
  uint32_t mxcsr_;
};

}  // namespace uc2rt
