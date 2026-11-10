#include "mem/xbe_loader.h"

#include <sys/mman.h>

#include <cstring>

#include <uc2rt/guest.h>

#include "log.h"
#include "mem/guest_memory.h"

namespace uc2rt::mem {

uint32_t load_xbe(const Uc2Xbe *x, PhysAlloc &phys) {
  Uc2XbeInfo info;
  uc2xbe_info(x, &info);
  uint32_t len = 0;
  const uint8_t *img = uc2xbe_image(x, &len);
  if (!img || len == 0) {
    log("load_xbe: no image");
    return UNMAPPED;
  }
  const uint64_t span = (uint64_t(len) + PAGE_SIZE - 1) & ~uint64_t(PAGE_SIZE - 1);
  if (info.base % PAGE_SIZE || uint64_t(info.base) + span > KERNEL_WINDOW) {
    log("load_xbe: image 0x%08X+0x%llx is outside the user range", info.base,
        (unsigned long long)span);
    return UNMAPPED;
  }
  // Low first, so the image sits at the bottom of physical RAM (page 0 is a guard).
  uint32_t pa = phys.alloc(uint32_t(span), 0, phys_bytes(), PAGE_SIZE);
  if (pa == UNMAPPED) {
    log("load_xbe: not enough physical memory for 0x%llx bytes", (unsigned long long)span);
    return UNMAPPED;
  }
  map(info.base, pa, uint32_t(span), PROT_READ | PROT_WRITE);
  std::memcpy(uc2_mem + info.base, img, len);
  std::memset(uc2_mem + info.base + len, 0, span - len);
  log("xbe image mapped at 0x%08X, %llu bytes, physical 0x%08X", info.base,
      (unsigned long long)span, pa);
  return info.base + uint32_t(span);
}

}  // namespace uc2rt::mem
