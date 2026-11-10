#pragma once
#include <cstdint>

#include <uc2rt/uc2fs.h>

#include "mem/phys_alloc.h"

namespace uc2rt::mem {

// Maps the XBE's flat image (headers, sections, zero fill) at its base VA,
// taking physical pages from `phys` low first. Returns the image's end VA
// (page-rounded), or 0xFFFFFFFF on failure (logged).
uint32_t load_xbe(const Uc2Xbe *x, PhysAlloc &phys);

}  // namespace uc2rt::mem
