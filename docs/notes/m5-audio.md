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

## Still open

- Voices that ran out of data stay "on" (about 95 in a match), and DirectSound
  forces their stops after its timeout (`stops forced` in the 5 s line). They
  are silent; reporting idle voices needs the front-end trap (see
  m5-performance.md).
- No DSP effects (reverb).
