// Guest time (cpu/time.cpp): the 733 MHz performance counter / TSC, the
// system time (100-ns units since 1601), the interrupt time and KeTickCount.
#pragma once
#include <cstdint>

#include "log.h"

namespace uc2rt::clock {

constexpr uint64_t TSC_HZ = 733333333;  // KeQueryPerformanceFrequency, the P3's clock
// 100-ns intervals between 1601-01-01 and 1970-01-01.
constexpr int64_t EPOCH_1601_TO_1970 = 116444736000000000;

// Host CLOCK_MONOTONIC in ns since the runtime started.
UC2RT_API uint64_t mono_ns();
// mono_ns() * TSC_HZ / 1e9: KeQueryPerformanceCounter and rdtsc.
UC2RT_API uint64_t tsc();
// KeQuerySystemTime: host CLOCK_REALTIME plus the NtSetSystemTime offset.
UC2RT_API int64_t system_time();
// Offset added by NtSetSystemTime (100-ns units).
UC2RT_API int64_t system_time_offset();

}  // namespace uc2rt::clock
