// DirectSound's audio-DSP plumbing (interim, until M5 replaces DirectSound).
#include "cpu/time.h"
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

// Hook on entry to DirectSound's wait for a voice to stop (reference XBE
// 0x002FC900, thiscall on the voice object). Its stop (0x2fca08) sends
// VOICE_OFF, records the time at [this+0x78], and this loop then polls until
// the hardware reports the voice idle, or forces the stop itself (0x2fbbaf:
// pause the voice processor, unlink the voice, service it) once 0.5 s have
// passed (counted at 0x313388). The emulated voice processor stops a voice
// the moment it gets VOICE_OFF and has no idle report, so every such stop
// cost a 0.5 s spin on the game's thread: hundreds per match, which made it
// slower the longer it ran. The recorded time is moved back past the
// timeout, so the first poll takes DirectSound's own forced path.
UC2_HLE(DsoundStopWait) {
  const uint32_t voice = c.r[ECX];
  if (voice < 0x80000000u || voice >= 0x84000000u) return;  // kernel window only
  const uint16_t flags = M16(voice + 0x12);
  if ((flags & 0x8001) != 0x8001) return;  // not a pending stop waiting on the timeout
  constexpr int64_t kTimeout = 5000000;    // 0.5 s in 100 ns units (0x2fbcc1)
  M64(voice + 0x78) = uint64_t(clock::system_time() - kTimeout - 1);
}
