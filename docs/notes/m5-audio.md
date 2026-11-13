# M5 audio: streams that stopped after two packets

Symptom: no music in the menus for a whole hour, and long sounds cut short in
matches. Short effects played.

## Finding it

- `UC2_APU_LOG=2` logs every voice on/off, every stream packet list (SSL A/B)
  and every notification (`UC2_APU_LOG=1` only the first few).
- `UC2_IO_LOG=1` logs every `NtReadFile`. The music bank (`M_NuBattle.xwb`) is
  read whole into memory at the menu load, so the disc was not the cause.
- `UC2_AUDIO_WAV=path` captures the mix; a per-second peak of the capture shows
  where it goes silent.
- Each stream voice was given two packets (SSL A and B, 16384 samples each) when
  it started, played them, reported the lists done, and was never given a
  third. The music voice therefore stopped after 0.74 s.

## The fixes

- **Sample-limit interrupt** (hw/apu.cpp). DirectSound programs the setup
  engine's sample limit (`SSL`, 0x2008) to 2048 samples, resets the sample
  counter (`XGSCNT`, 0x200C), enables ISTS bit 3 in `IEN` and services its
  streams on that interrupt: that is where a voice gets its next packets. The
  mixer now counts samples while `SECTL`'s XCNTMODE runs the sequencer, exposes
  the count in `XGSCNT`, and raises the interrupt each time it reaches the
  limit (about every 43 ms). The xboxrecomp toolkit's APU
  (github.com/sp00nznet/xboxrecomp, src/apu/apu_core.c, MIT) pointed at it.
- **XACT packets in flight** (hle/dsound.cpp, profile hle
  `XactStreamInFlight`, 0x362d65). When a voice runs out of data, XACT ends
  the stream unless a packet is still being read. The runtime finishes reads
  before they return, so a packet that had been read but not yet handed over
  counted as done and was dropped. At that call (returning to 0x369c08) such a
  packet now counts as in flight, as it would be on the console. This is
  uc2-recomp's fix #20 (github.com/ClydeyEXE/uc2-recomp, docs/HISTORY.md),
  checked against the same instructions in this build.

Measured on the menu and the attract-mode match after it: before, sound for
about one second at the menu and then silence; after, sound every second of a
70 s capture apart from the cut between the menu and the match.

## Round two: sound that died in a match

Symptom: about three minutes into a match the sound stopped for good, with 96
voices "playing" (DirectSound's 64 2D + 32 3D voices, all taken), and the menu
music still played only its first 0.74 s.

- **The interrupt thread was starved** (gpu/pfifo.cpp). Direct3D's GPU
  interrupt DPC resumes PGRAPH after a trap, and the runtime then runs the push
  buffer on that thread, flip pacing included: about 16 ms of waiting per frame,
  frame after frame. The DPC thread services every device's interrupt, so the
  APU's ran 22 times in 46 s instead of about 26 times a second, and
  DirectSound's notification DPC never ran. A flip made on the DPC thread now
  leaves its pacing wait to the game thread's next kick-off. Measured: APU
  interrupts 257 per 10 s, the notification DPC 27 per 10 s, frame pacing
  unchanged (0/600/0/0).
- **Four notifiers a voice** (hw/apu.cpp). A voice's notifiers are at
  FENADDR + 16 * (2 + 4 * voice + n) (DirectSound's 0x2fc566 is called with
  voice * 4 + 2); the runtime used 2 a voice and wrote into other voices'
  slots. DirectSound re-arms a notifier with status 0x80 once it has handled it.
- **Idle-voice reports** (hw/apu.cpp, kernel/dpc.cpp). The hardware links a
  voice into a list at VOICE_ON (at the top of 2D/3D/MP by FEAV bits 16-17, or
  after FEAV's antecedent voice; the link is TAR_PITCH_LINK's low half). Right
  before the APU interrupt routine runs (a new per-vector prologue on the DPC
  thread, CPU token held), one inactive voice still linked in a list is
  reported: FECTL trapped, FEDECMETH 0x8000, FEDECPARAM the voice, ISTS bit 4.
  DirectSound's routine (0x2f9baf) unlinks and frees it and resumes the front
  end (FECTL); methods written meanwhile wait and run then. The forced-stop
  shortcut (DsoundStopWait) is off while reports are on (`UC2_APU_IDLE_TRAP=0`
  turns reports off).

Measured on a 7-minute scripted CTF-Aqueduct match: 5-23 voices playing
(never more), 2,446 idle reports, 8 forced stops; the capture has no silent
second, no 10 ms dropout and no clipped sample. The menu music's packets hold
new audio each time (checksums differ), 180 packets in 10 s.

## Half-second freezes when a sound stopped

A played session showed single frames of exactly 500 ms, a few a match.
DirectSound's stop (0x2fc900) spins until the voice processor reports the
voice idle, else forces the stop after 0.5 s. The report comes with the
APU's interrupt, which on the console breaks into the spin; here the
spinning thread runs at DISPATCH_LEVEL holding the CPU token, so the DPC
thread could not deliver it until the timeout. The stop-wait hook now takes
the interrupt in place (`kernel::service_interrupt_here`: the prologue and
the service routine on the calling thread at the interrupt's IRQL) until the
voice is reported, and falls back to DirectSound's own forced stop.
Measured on an 8-minute scripted match: no frame of 500 ms (longest 56 ms),
no forced stop.

## Full-screen movies

The attract loop (and story cutscenes, through the same player) stalled on
their first frame with silent audio. The movie player (0x2c5e0a) pauses its
audio streams with DSSTREAMPAUSE_SYNCHPLAYBACK (2) and starts them all with
DirectSound's SynchPlayback (0x2f664d -> 0x2f9823, which unpauses each voice
through VOICE_PAUSE), but only once Direct3D reports an even display field
(GetDisplayFieldStatus, 0x382610). D3D's vblank handler (0x38cef8) reads the
field from bit 5 of MCPX PM port 0x80C0, which the runtime returned constant:
the field never changed and the movie never started. Bit 5 now alternates
with the vblank count (cpu/ports.cpp). The attract movie plays, with sound.

## Still open

- No DSP effects (reverb).
- The boot logos are still skipped (profile `SkipMovie`), which also keeps
  the boot short.
