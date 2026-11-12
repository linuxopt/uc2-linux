# A match that got slower the longer it ran

Symptom: a CTF match started at 60 fps and fell to 15–25 fps after a few
minutes of fighting. The CPU time per frame grew while the draws per frame
stayed between 90 and 155.

## Finding it

- `UC2_PROFILE=start,seconds` (runtime/src/profiler.cpp) samples the
  interrupted thread's instruction pointer every millisecond of CPU time.
  `scripts/profile-report.py` maps the samples to modules and functions.
  - 97% of the time was on the game's main thread.
  - About 50% was in `kernel::call` itself: on a closer look, the guard's
    `fnstenv`/`fldenv`.
  - 25% was in the vDSO clock.
- `UC2_KERNEL_STATS=1` counts kernel calls by export and call site. Late in
  the match, `KeQuerySystemTime` from 0x2fbcaa ran about 11 million times a
  second.
- That call is inside DirectSound's wait for a voice to stop (0x2fc900 ->
  0x2fbc98).
  - The stop (0x2fca08) sends VOICE_OFF, records the time at
    `[voice+0x78]`, and waits.
  - On the console, the setup engine reports the idle voice through a
    front-end trap. The trap (ISTS bit 4, `FEDECMETH` 0x8000 =
    SE2FE_IDLE_VOICE, `FEDECPARAM` = the voice) reaches 0x2f9baf ->
    0x2f956e -> 0x2fb9d3.
  - Without that report, DirectSound waits 0.5 s and then forces the stop
    (0x2fbbaf). It counts the forced stops at 0x313388: hundreds per match.
- `UC2_DPC_LOG=1` lists the DPC routines run. The audio DPC is 0x2f9b88.

## The fixes

- **Stop wait** (hle/dsound.cpp, profile hook `DsoundStopWait`). On entry to
  0x2fc900, a pending stop that is waiting for the timeout gets its recorded
  time moved back past 0.5 s. DirectSound's own forced stop then runs at the
  first poll. The emulated voice processor stops a voice the moment it gets
  VOICE_OFF, so nothing is lost.
  - Reporting idle voices with the trap was tried and dropped. On the console
    a pending trap halts the front end, so DirectSound can't free a voice
    before its handler runs. Without that halt, a trap could arrive for a
    voice that had just been freed, and the handler faulted on the empty
    entry in its per-voice table (`driver+0x88`).
- **FPU guard** (cpu/fpu_guard.h). Every kernel call and hook saved and
  restored the full x87 environment, about 45% of the CPU in that match. The
  guard now reads FCW, FSW and MXCSR and changes only what differs from the
  runtime defaults. It falls back to the full restore when runtime code
  changed the x87 status, or when a handler asked for the saved environment.
  - The guest's pending x87 flags stay set (all masked) while runtime code
    runs. The tests check both paths.
- **Front-end sync** (hw/apu.cpp). DirectSound's sync at the start of each
  notification pass (0x2f9311) waited up to 100 µs every time. A write to
  `FESEMDATA` (0x1334) is now stored at `FESEMADDR` (0x1324), as the front
  end does.
- **Clock reads** (cpu/time.cpp). `KeQuerySystemTime`,
  `KeQueryPerformanceCounter` and `KeStallExecutionProcessor` with interrupt
  work pending, below DISPATCH_LEVEL, hand the token over when they return,
  as `KfLowerIrql` does.

Measured on the same 4.5-minute scripted match with movement and firing:

| | Before | After |
| --- | --- | --- |
| Frame rate | 60, falling to 12–24 fps | 52–60 fps throughout |
| Kernel calls per 10 s (late in the match) | 50–120 million | about 1.5 million |
| Stops | half a second each | 1,075 forced at once |

## Frame pacing and visibility results

Flips are paced to `[display] fps_limit` (default 60) after the command lock
is released (gpu/pfifo.cpp). The flipped frame's visibility counts are
collected after that wait (`render::collect_reports`), while the GPU draws,
not at the flip. Waiting there made the CPU and GPU take turns.

## Stutter at a steady 60 fps

Symptom: the frame rate read 60, but movement stuttered. The vblank log
(`display: vblanks with 0/1/2/3+ flips`, every 10 s, hw/mmio.cpp) showed
33–108 of 600 vblanks with no new frame and as many with two, single gaps of
30–60 ms, and a frame dropped at the window about every 20 s.

- **Two clocks.** Flips were paced by their own 60 Hz timer, the game's
  vblank interrupt by another, and the monitor ran at 59.95 Hz. Flips landed
  on either side of a vblank, and the window's FIFO queue filled up and lost a
  frame. Now, with the 60 fps limit, a flip waits for the next vblank of the
  game's own vblank clock (`hw::wait_vblank_after`), as the console's flip
  does. That clock runs at the monitor's refresh rate when it is within
  58–62 Hz (`display::refresh_hz`). Other limits keep the timer.
- **CPU time in the renderer** (line-level profile with `-g`). It fell from
  54% to 18% of the samples in a busy match, and the frames' spare time from
  0–7 ms to 9–13 ms:
  - Vertices were converted for every index that used them (about 6 times
    each in a triangle list), 256 bytes each time. Each vertex is now
    converted once and the draw uses a 32-bit index buffer. An indexed
    draw whose indices span a compact range converts that range.
  - The method counter was a `std::map` lookup for every NV2A method; it is
    a flat array now.
  - Indirect calls binary-searched the function table; a direct-mapped
    cache of atomic words now sits in front of the search.
  - The per-frame texture content hash runs four lanes at once.

## What reaches the screen

- `display: on screen` (every 600 frames, gpu/display.cpp) counts frames that
  reached the screen a refresh or more after the one before. It uses
  `VK_KHR_present_id` and `VK_KHR_present_wait`, with a thread that waits for
  each present in turn. On X11 with a compositor, a windowed present
  completes when the compositor has the frame, not at scan-out.
- The launcher's `[display] mode` (borderless by default, fullscreen,
  windowed) is now applied; `UC2_WINDOW_MODE` overrides it, and Alt+Enter or
  F11 toggles it while playing. Fullscreen lets xfwm4 (and other compositors
  that unredirect fullscreen windows) get out of the way, a common source of
  judder for windowed Vulkan games.
- The guest's clocks (`KeQueryPerformanceCounter`, rdtsc,
  `KeQuerySystemTime`) all read the host's monotonic clock, so the game's
  frame times follow the paced flips.
