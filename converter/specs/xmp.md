# Modules: the PSXM song layout for every console

A module is a song file (`.xmp`: patterns, instruments, sample headers),
which stays in the player's memory, and a sample file (`.smp`), which the
player uploads or keeps where its sound hardware reads samples. The PS1
format is nugget's `xmplayer` format, specified field by field in nugget's
`players/xmplayer/xmplayer.h` (`struct XMSongHeader`, `XMPatternEntry`,
`XMInstrument`, `XMSample`, `XMReverb`) and written by pcsx-redux's
`xm-convert` (`converter/pcsx-redux/src/supportpsx/xm-convert.cc`). Every
other console uses the same layout with its own magic and sample encodings.

## What every console shares

- The song file layout of version 1 (`headerSize` 64), as xm-convert writes it:
  channels, flags (bit 0 linear frequencies), speed, BPM, order list, packed XM
  patterns, instruments (keymap, volume and pan envelopes, vibrato, fadeout),
  samples (32-byte records; `adsr` is 0).
- The player runs FastTracker 2's effects and envelopes. Channel n plays on
  voice n.
- `XMSample`: `spuOffset` is the byte offset of the sample in the sample file,
  `spuLength` its size there, `length`, `loopStart` and `loopLength` are in
  sample points at the converted rate (a ping-pong loop is unfolded into a
  forward one of twice the length), `pad` the silent points written before the
  start to align the loop, `rateShift` how many times the rate was halved to
  fit, `volume`, `finetune`, `pan`, `relnote` as in FastTracker 2.
- The tick is 2.5 / BPM seconds.
- Outside the PS1 and PS2, a sample's data in the sample file is `pad`
  silent points, the points up to the loop's end, then the loop again until
  its length is a whole number of the console's loop blocks (at most 16
  copies); the data ends where the loop ends, so the loop runs from point
  `pad + loopStart` to the end of the data. A sample without a loop is padded
  with silence to a whole block.

The converter writes the module from any input as it writes `.xm` (the song
is converted to FastTracker 2's format first), so all of `.xm`'s limits apply
(32 channels, 128 instruments, 16 samples an instrument); the consoles add
theirs below.

## PS1: `PSXM`

nugget's format, unchanged, written by xm-convert (version 1): SPU ADPCM
samples uploaded to SPU RAM from 0x1010, 24 channels, 512 KiB less 0x1010 of
samples.

## PS2: `PSXM`

The same format, written by the same code. A module with at most 24 channels
whose samples fit the PS1 is byte for byte the PS1's. Otherwise it has up to 32
channels (voices 0-23 on core 0, 24-31 on core 1) and up to about 1.7 MiB of
samples (SPU2 RAM from 0x5010, less both cores' effect areas and `--reverb`),
uploaded to SPU2 RAM from 0x5010; the PS1 player rejects it. The PS2 player
plays the samples at 44.1 kHz as on the PS1.

## Dreamcast: `DCXM`

- Samples are uploaded to AICA RAM at the player's sample area (the
  converter assumes 0x20000 and 2 MiB less that, for the limit).
- `XMSample.flags` bits 6-7 give the encoding: 0 Yamaha ADPCM (two points a
  byte, low nibble first), 1 signed 8-bit PCM, 2 signed 16-bit PCM
  (little-endian). Each sample starts on a 4-byte boundary. ADPCM loops start
  and span whole bytes (2 points).
- A sample's data spans at most 65534 points (the AICA's loop registers are
  16 bits): longer samples have their rate halved (`rateShift`).
- Up to 32 channels (the AICA has 64). Bits 2-5 of `flags`, `adsr` and the
  reverb block are not used (0).

## Nintendo 64: `N6XM`

- The sample file stays in RDRAM, where the player's mixer reads it.
- `XMSample.flags` bits 6-7: 0 VADPCM, 2 signed 16-bit PCM (big-endian).
- A VADPCM sample is its book, then its frames (9 bytes for 16 points), from
  `spuOffset`: order (16-bit), predictor count (16-bit), the coefficients as
  16-bit values (order x predictors x 8), the 16 16-bit values of the decoder's
  state at the loop jump (the loop's last frame as decoded; zero without a
  loop), all big-endian, then the frames. `spuLength` covers the book and the
  frames. The book starts on an 8-byte boundary.
- VADPCM loops start and span whole 16-point frames. Samples are kept under
  twice the output rate (`--n64-rate`, default 22050) at their highest note.
- Up to 32 channels, played by the player's mixer at its output rate.
  Bits 2-5 of `flags`, `adsr` and the reverb block are not used.

## Game Boy Advance: `GBXM`

- The sample file stays in ROM or EWRAM, where the player's mixer reads it.
- Signed 8-bit PCM only (`flags` bits 6-7 = 1). Each sample is followed by
  one more point (the loop start's, or 0), for the mixer's interpolation.
- Up to 16 channels (the mixer's cost grows with them). Bits 2-5 of `flags`,
  `adsr` and the reverb block are not used. Each sample starts on a 4-byte
  boundary.

## Nintendo DS: `NDXM`

- The sample file stays in main RAM, where the sound channels read it.
- `XMSample.flags` bits 6-7: 0 IMA ADPCM (a 4-byte header, the first point
  and the step index, then two points a byte, low nibble first), 1 signed
  8-bit PCM, 2 signed 16-bit PCM (little-endian). Each sample starts on a
  4-byte boundary.
- Loops start and span whole 32-bit words (8 ADPCM points, 4 PCM8, 2 PCM16);
  the ADPCM header's state is the one at the start, and the hardware keeps the
  state at the loop start itself.
- Up to 16 channels (the DS has 16). Bits 2-5 of `flags`, `adsr` and the
  reverb block are not used.
