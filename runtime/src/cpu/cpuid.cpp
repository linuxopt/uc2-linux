// cpuid: the Xbox's CPU, a Pentium III (Coppermine) at 733 MHz.
#include <cstring>

#include <uc2rt/guest.h>

#include "cpu/cpu.h"

namespace uc2rt::cpu {

void cpuid(GuestContext &c) {
  uint32_t a = 0, b = 0, cx = 0, d = 0;
  switch (c.r[EAX]) {
    case 0:  // highest standard leaf, vendor "GenuineIntel" in EBX, EDX, ECX
      a = 2;
      std::memcpy(&b, "Genu", 4);
      std::memcpy(&d, "ineI", 4);
      std::memcpy(&cx, "ntel", 4);
      break;
    case 1:
      // Family 6, model 8 (Coppermine), stepping 10.
      a = 0x0000068A;
      // FPU VME DE PSE TSC MSR PAE MCE CX8 SEP MTRR PGE MCA CMOV PAT PSE36
      // MMX FXSR SSE (no APIC, no processor serial number).
      d = 0x0383F9FF;
      break;
    default:  // every other leaf (leaf 2's cache descriptors included) reads 0
      break;
  }
  c.r[EAX] = a;
  c.r[EBX] = b;
  c.r[ECX] = cx;
  c.r[EDX] = d;
}

}  // namespace uc2rt::cpu
