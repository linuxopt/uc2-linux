// DirectSound's audio-DSP plumbing (interim, until M5 replaces DirectSound).
#include "cpu/time.h"
#include "hle/registry.h"
#include "hw/apu.h"
#include "kernel/objects.h"
#include "log.h"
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
  auto pending = [voice] { return (M16(voice + 0x12) & 0x8001) == 0x8001; };
  if (!pending()) return;  // not a pending stop waiting on the timeout
  static uint64_t answered = 0, forced = 0;
  if (hw::apu::idle_reports()) {
    // The idle report comes with the APU's interrupt. On the console that
    // interrupt breaks into this spin; here the caller runs at
    // DISPATCH_LEVEL and holds the CPU token, so the DPC thread can't
    // deliver it and every stop cost the full 0.5 s (a frozen frame). The
    // interrupt is taken right here instead, as often as it takes for the
    // voice processor to report this voice (one idle voice per interrupt).
    for (int i = 0; i < 32 && pending(); i++) {
      if (!kernel::service_interrupt_here(c, hw::apu::vector())) break;
      if (!pending()) break;
      if (!hw::apu::trap_pending() && i >= 3) {
        // Nothing left to report: one more pass lets a stop queued behind
        // the last report reach the voice processor.
        kernel::service_interrupt_here(c, hw::apu::vector());
        break;
      }
    }
    if (!pending()) {
      if (++answered % 100 == 1)
        log("dsound: stopped voices answered at once: %llu (forced %llu)", (unsigned long long)answered,
            (unsigned long long)forced);
      return;
    }
  }
  // DirectSound's own forced stop, now rather than after 0.5 s.
  if (++forced % 20 == 1)
    log("dsound: stopped voices forced: %llu (answered %llu)", (unsigned long long)forced, (unsigned long long)answered);
  constexpr int64_t kTimeout = 5000000;  // 0.5 s in 100 ns units (0x2fbcc1)
  M64(voice + 0x78) = uint64_t(clock::system_time() - kTimeout - 1);
}

// XACT's "is a packet of this stream voice still in flight" (reference XBE
// 0x00362D65, thiscall on the voice's stream state; eax = 1 if so). Each
// voice has two 0x20-byte packet slots at this+0x10: +0 the packet status
// (0x8000000A: not yet played), +8 the slot state (0xAAAA: read issued,
// 0xDEAD: past the end of the data), +0xC the read's status (0x103 while it
// runs). For a slot whose read was issued, the original sets the status to
// pending while the read runs and to done (0) once it has finished.
//
// When a voice runs out of data, XACT asks this from 0x003698E6 (returning to
// 0x00369C08) and ends the stream if nothing is in flight. On the console a
// read is still running at that point. The runtime finishes reads before they
// return, so a packet that was read but not yet handed to DirectSound counted
// as done, the stream was ended and the packet dropped: streamed sounds such
// as the music stopped after their first packets. At that one call such a
// slot keeps its pending status, and XACT hands the packet over the next time
// it services the voice. Other callers, which free a voice's buffers once
// nothing is in flight, get the original answer. (Found by the uc2-recomp
// project, github.com/ClydeyEXE/uc2-recomp, docs/HISTORY.md item 20.)
UC2_HLE(XactStreamInFlight) {
  constexpr uint32_t kEosReturn = 0x00369C08u, kPending = 0x8000000Au;
  constexpr uint32_t kReading = 0xAAAAu, kEnd = 0xDEADu, kStatusPending = 0x103u;
  const bool at_eos = M32(c.r[ESP]) == kEosReturn;
  uint32_t result = 0;
  for (uint32_t i = 0, slot = c.r[ECX] + 0x10; i < 2; i++, slot += 0x20) {
    const uint32_t state = M32(slot + 8);
    if (state == kEnd) continue;
    if (state == kReading) {
      if (M32(slot + 12) == kStatusPending)
        M32(slot) = kPending;
      else if (!at_eos)
        M32(slot) = 0;
    }
    if (M32(slot) == kPending) {
      result = 1;
      break;
    }
  }
  hle::hle_return(c, result, 0);
}
