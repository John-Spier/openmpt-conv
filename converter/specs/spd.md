# Register dumps: SPUDUMP for every console

A register dump is a stream of sound register writes and waits that a player
replays at a fixed tick rate, with the samples uploaded first. The PS1 format
is SPUDUMP v1r1 as specified in
[ps1dev/standards SPUDUMP.md](https://github.com/ps1dev/standards/blob/main/SPUDUMP.md),
with the extension packets 0x2C-0x2F of PSF SPU Player's converter
(`converter/PSF-SPU-Player/source/SPUDUMP_CONVERTER.md`). Every other console
uses the same packets, byte for byte, with its own magic, register space and
sample data. A player of one console rejects another console's magic.

## Magic

| Console | Magic (16 bytes) |
| --- | --- |
| PS1 | `PSXSPUDUMPv1r1\0\0` |
| PS2 | `PS2SPUDUMPv1r1\0\0` |
| Dreamcast | `DCAICADUMPv1r1\0\0` |
| Nintendo 64 | `N64AUDDUMPv1r1\0\0` |
| Game Boy Advance | `GBASNDDUMPv1r1\0\0` |
| Nintendo DS | `NDSSNDDUMPv1r1\0\0` |

The packet header (24-bit length in words, 8-bit type), the packet types and
their payloads are SPUDUMP's. What changes from console to console is what a
register write word's offset and value mean (packet 0x00 and macros 0x13),
what a sample data packet's address means (0x21), and the voice count's range
(0x45). The inline wait (offset 0xEFFF) and macro invocations (0xF000-0xFFFF)
are the same everywhere.

## What the converter writes

One song, one pattern:

1. Magic, title (0x40), comment (0x43, the converter's name and version),
   tick rate (0x30), voice count (0x45).
2. Sample data (0x21): the song's samples, each packet padded to 64 bytes.
3. Order table (0x10): one entry, pattern 0; loop flag set when the song
   loops. Pattern header (0x11).
4. The pattern: writes that put the sound hardware in a known state, trace
   begin (0x04), the song's writes with inline waits, a loop point (0x03) at
   the song's loop start with the state at that point written again, end of
   pattern (0x02).

The tick rate is 240 Hz unless `--tick-rate HZ` says otherwise (1 to 1000).
Writes are batched a tick at a time in one 0x00 packet, key-offs before
key-ons, with the wait to the next tick as inline waits. An event goes to the
tick it falls in. After the end of a song that does not loop, its notes release
for 2 seconds (consoles with software envelopes: until they are silent, at
most 30 seconds). The simulated players use no reverb: `CC_REVERB` is
ignored and the effect registers stay off.

Where the writes come from:

- A PSF (PS1) input with `.spd` output for the PS1: the PS1's own writes,
  recorded by running the PSF in PSF SPU Player's core, as PSF SPU Player's
  `psf2spudump` does in its single mode (SPU RAM as written by the game in
  0x21 packets, RAM changes during playback as patch packets 0x2C/0x2D,
  `--length` for the play time).
- Anything else: the song becomes a PSM sequence and bank for the console
  (see [psm.md](psm.md)), and the converter plays it with a simulation of the
  console's PSM player, recording the register values that player would
  write. The PSM player's rules apply: voice allocation, gain, pan, pitch.
  On consoles without hardware envelopes (Nintendo 64, Game Boy Advance,
  Nintendo DS), the simulation runs the envelope and writes the volume each
  tick it changes.

## PS1

SPUDUMP v1r1 unchanged: offsets 0x000-0x1FF from 0x1F801C00, sample data at
SPU RAM addresses in 8-byte units. The converter's samples start at 0x1010
(the VAB's layout); voice count up to 24.

## PS2

The SPU2's registers, two cores of 24 voices.

- Offsets 0x000-0x7FF are byte offsets from the SPU2 base (0xBF900000 on the
  IOP): core 0 at 0x000-0x3FF, core 1 at 0x400-0x7FF, and the shared area
  0x760-0x7FF. Values are the 16-bit register values.
- Sample data addresses are SPU2 RAM addresses in 8-byte units (up to 2 MiB).
  The converter's samples start at 0x5010 bytes, below both cores' effect
  areas.
- The prologue turns both cores on (ATTR 0xC000), routes every voice to the dry
  mix (VMIXL, VMIXR), sets MMIX 0x0FF0 (core 1 also 0x000C, core 0's output),
  the main volumes 0x3FFF and the effect volumes 0. Pitch registers are the
  VAB's at 44.1 kHz times 44100 / 48000.
- Voice count up to 48: voices 0-23 are core 0's, 24-47 core 1's.
- Macros (0x13) are written for core 0, voice 0. At invocation the player
  adds `voice * 0x10` to offsets below 0x180 (the voice parameters) and
  `voice * 0xC` to offsets 0x1C0-0x2DF (the voice addresses); for voices
  24-47 it uses `voice - 24` and adds 0x400.
- The PS2 player also plays PS1 dumps (magic `PSXSPUDUMPv1r1`): it maps each
  PS1 register to core 0's equivalent (voice registers, the address registers
  in halfwords instead of 8-byte units, key on/off, the main and reverb
  volumes) and the PS1 sample addresses to SPU2 RAM at 0x5010 + (address -
  0x1010). A PS2 song whose samples fit the PS1's SPU RAM is written as a PS1
  dump with 24 voices, so a PS1 plays it too; only bigger banks make a PS2
  dump, with 48 voices.

## Dreamcast

The AICA's registers, 64 channels.

- Offsets are byte offsets from the AICA register base (0x00800000 on the
  ARM7, 0x00700000 on the SH4): channel registers at `channel * 0x80`
  (0x000-0x1FFF), common registers from 0x2800. Values are the 16-bit
  register values (the registers are 32 bits wide; the top half is not used).
- Sample data addresses are AICA RAM addresses in 8-byte units. The converter's
  samples start at 0x20000; RAM below that is the player's (its ARM7 code,
  stack and work area). Start-address registers (SA, channel offsets 0x00 and
  0x04) hold absolute AICA RAM addresses.
- Voice count up to 64.
- Macros are written for channel 0; the player adds `channel * 0x80`.
- Key on: the converter writes KYONB in each channel's register 0x00 and then
  KYONEX once for the tick, as the AICA wants.

## Nintendo DS

The ARM7's sound registers, 16 channels.

- Offsets are byte offsets from 0x04000400: channel x's registers at
  `x * 0x10` (SOUNDxCNT 0x0/0x2, SOUNDxSAD 0x4/0x6, SOUNDxTMR 0x8, SOUNDxPNT
  0xA, SOUNDxLEN 0xC/0xE), SOUNDCNT at 0x100, SOUNDBIAS at 0x104. Values are
  16-bit halves; a 32-bit register is written low half first, so the start
  bit (SOUNDxCNT bit 31) is written last.
- Sample data addresses are offsets into the player's sample area, in 8-byte
  units. SOUNDxSAD writes hold such offsets in bytes; the player adds its
  sample area's address to them as it writes them.
- Voice count up to 16.
- Macros are written for channel 0; the player adds `channel * 0x10`.
- Envelopes are the simulation's: volume (SOUNDxCNT bits 0-9) and pan (bits
  16-22) are written each tick they change.

## Nintendo 64 and Game Boy Advance: virtual voices

Neither has hardware voices (the N64 mixes on its RSP, the GBA on its CPU),
so the stream drives a mixer that the player implements, through virtual
registers.

- Offsets 0x8000 + `voice * 0x20` + register, 16-bit values:

  | Register | Name | Meaning |
  | --- | --- | --- |
  | 0x00 | WAVE | wave index (a 0x22 packet entry) |
  | 0x02 | RATE_LO | playback rate in 1/256 Hz, low half |
  | 0x04 | RATE_HI | playback rate, high half (written last; applies both) |
  | 0x06 | VOL_L | left gain, 0-0x7FFF linear |
  | 0x08 | VOL_R | right gain, 0-0x7FFF linear |
  | 0x0A | RAMP | time to reach a new VOL_L/VOL_R, in 1/4 ms (0: at once) |
  | 0x0C | KEY | 1: start the wave from its beginning; 0: stop |

  A write to VOL_L or VOL_R starts a linear ramp from the current gain to the
  new one over RAMP. KEY 1 starts the voice at the gains last written, with
  no ramp.
- Voice count up to 12 on the Game Boy Advance (offsets 0x8000-0x817F, as
  many as MP2k's DirectSound mixer) and 24 on the Nintendo 64 (0x8000-0x82FF).
- Offsets below 0x8000 are reserved for the consoles' real registers (GBA:
  0x060-0x0AF from 0x04000000, the PSG and sound control), which the
  converter does not write.
- Wave table (0x22, new): 1 word, the number of waves N; then N entries of 6
  words: sample data offset in bytes, length in sample points, loop start in
  points, loop end in points (0: no loop), format (0 VADPCM, 1 PCM8 signed, 2
  PCM16 big-endian on the N64), and the offset in bytes of its VADPCM book
  within the sample data (0 for PCM). A book is order (16-bit), predictor
  count (16-bit), the coefficients as 16-bit values (order x predictors x 8),
  then the 16 16-bit loop state values of the loop start (zero without a
  loop), all big-endian as on the N64.
- Sample data addresses are offsets into the player's sample area in 8-byte
  units.
- Macros are written for voice 0; the player adds `voice * 0x20`.
- Envelopes are the simulation's: VOL_L, VOL_R and RAMP are written each tick
  they change.
