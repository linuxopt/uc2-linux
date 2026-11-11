// DirectSound's audio-DSP plumbing (interim, until M5 replaces DirectSound).
#include "hle/registry.h"
#include "hw/mmio.h"

using namespace uc2rt;

// Hook on entry to DirectSound's "send a command to the GP DSP" routine
// (reference XBE 0x002F8D05, thiscall). It copies the command's data into
// the DSP's memory, posts the command to the dword at [[[this+8]+0x10]] + 0x810 and
// spins until the DSP firmware clears it; the runtime has no DSP, so the
// mailbox is registered and acknowledged by hw::tick().
UC2_HLE(DspCommandMailbox) {
  const uint32_t mgr = M32(c.r[ECX] + 8);
  const uint32_t ref = mgr ? M32(mgr + 0x10) : 0;
  const uint32_t block = ref ? M32(ref) : 0;
  // The block is contiguous memory the DSP reads (kernel window).
  if (block >= 0x80000000u && block < 0x84000000u) hw::add_dsp_mailbox(block + 0x810);
}
