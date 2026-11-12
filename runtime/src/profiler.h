// A built-in sampling profiler (UC2_PROFILE=start,seconds): see profiler.cpp.
#pragma once

namespace uc2rt::profiler {

// Arms the profiler when UC2_PROFILE is set; otherwise does nothing.
void start();

}  // namespace uc2rt::profiler
