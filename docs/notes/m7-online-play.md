# Online play: System Link over the lobby relay

UC2's own System Link mode, carried over the internet. The game's network
library (the XNET section) is unchanged: it drives an emulated network card,
and the card's Ethernet frames travel through the lobby server's UDP relay.
Discovery, session handshakes, encryption and in-game voice all stay the
game's own.

## Pieces

| piece | where |
|---|---|
| network card (nForce MCP Ethernet at 0xFEF00000, line 4 / vector 0x34) | runtime/src/hw/nic.cpp |
| relay client (UDP to the lobby server) | runtime/src/net/relay.cpp |
| link state, per-player MAC | runtime/src/kernel/hal.cpp (PhyGetLinkState, ExQueryNonVolatileSetting 0x101 / 0xFF) |
| DES / 3DES (XcKeyTable, XcBlockCrypt, XcBlockCryptCBC) | runtime/src/kernel/des.cpp |
| Diffie-Hellman (XcModExp) | runtime/src/kernel/bignum.cpp |
| lobby session to the game (UC2_NET_SERVER / TOKEN / VADDR) | launcher/src/LobbyClient.cpp, GameRunner.cpp |
| relay of whole frames (1,514 bytes) | server/uc2_lobby_server.py 1.1.0 |

## The card, as the game's driver programs it

Read from the driver (XNET 0x31bdef, 0x31be8a, 0x31c046, 0x31c19f,
0x31c2b5, 0x31c68a, 0x31c8xx):

- Registers: 0x000 interrupt status (write 1 to clear; the runtime keeps its
  own copy, since stores reach memory before the MMIO hook), 0x004 mask
  (the driver masks in its ISR and restores 0x5F after its DPC), 0x100 / 0x104
  transmit / receive ring, 0x108 ring sizes with **both counts minus one**
  (the driver writes 0x000A for an 11-slot transmit ring and fills slot 10),
  0x144 control (0x10 reset; 0x04 then waits for 0x08 idle; 0x01 transmit
  kick; 0x02 receive restart), 0x0A8 / 0x0AC MAC.
- Descriptors: buffer address, then flags | length. Transmit pieces are
  `0x80000000 | 0x00010000 (last piece) | (length - 1)`; a frame across a page
  boundary uses two, the second carrying "last". Receive buffers are handed
  over as 0x800007FD (2,046 bytes); the card writes `0x00010000 | length`.
- Link: the driver asks the kernel (PhyGetLinkState), not the PHY. Online the
  runtime reports 0x0B (active, 100 Mbit, full duplex); offline 0, no cable,
  so single-player behaves as before.

## Addressing

A player's MAC is 00:50:F2 (the Xbox prefix) and the low three bytes of their
lobby address: 10.a.b.c is 00:50:F2:a:b:c. A frame's destination MAC names
the member it goes to; broadcast and multicast go to the whole lobby. The
relay header carries ports 0 (whole frames). Down packets have a **20-byte**
header (the source address replaces the 8-byte token).

## What the game sends

DHCP discovers at boot (no server answers; XNet carries on without an
address, src 0.0.0.1), then System Link on UDP 3074: a client's search is a
91-byte broadcast once a second for 9 seconds; a host in its pre-match screen
answers each with a 303-byte broadcast (shown as "Liandri Corporation — CTF —
Aqueduct — 1/4"). After the join the two exchange 74-106-byte unicast frames
continuously.

Found along the way:

- The XNET checksum (0x3259xx) is an unrolled `adc` loop entered through a
  jump table stored after its code in reverse, which discovery did not take
  for a switch: its 15 targets are profile `extra_entries`, with allow
  entries for their fall-through splits and live-in carry (`and` clears CF
  just before the indirect jump; lifted code keeps flags in ctx).
- XONLINE's switch at 0x348c3e bounds its index with `push 9; pop edi; cmp
  eax, edi; ja`. Discovery only knew `cmp reg, imm`, so it read the table
  unbounded and took the function's own epilogue (`c9 c2 04 00`) for an
  entry at index -1. crates/xrecomp/src/discover/switch.rs now follows a
  register loaded with a constant.

## Playing

Everyone joins one lobby in the launcher's Online tab, then presses Play
online. In the game: Networked Combat; one player hosts a System Link game
and waits in the pre-match screen; the others choose Join and pick it. The
join screen searches once when opened: open it after the host is waiting.

Cheats are launcher settings only and never reach an online game.

## Diagnostics

`UC2_NET_LOG=1`: one log line per frame (first 2,000 each way: MACs,
EtherType, IPv4 addresses and ports) and the transmit ring's state when a
kick finds nothing to send.

Tested 2026-11-16: two runtimes on one machine, through a local server and
through 62.3.24.62, hosted and joined a CTF match on Aqueduct and played it.
