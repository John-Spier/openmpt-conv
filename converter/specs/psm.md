# Sequences: PSM event streams and console banks

A sequence is a `.psm` event stream and an instrument bank. The event stream
is the same on every console: PSM version 1 as specified in
[ps1dev/standards PSM.md](https://github.com/ps1dev/standards/blob/main/PSM.md)
(16-byte header, 8-byte events, tick rate in 16.16 Hz). The bank is the
console SDK's own format, so `NOTE_ON`'s `program` and `toneIndex` mean an
entry of that format. This document says what the converter writes, then
what each console's bank and indices are.

## The event stream

What the converter writes, for every console:

- Header: `PSM\0`, version 1, the initial tick rate, the event count.
- Ticks are the MIDI file's ticks: the tick rate is division x 1000000 /
  tempo (microseconds a quarter) x 65536, rounded. The first event is a
  `TEMPO_CHANGE` with that rate; each tempo change of the song is one more.
- `LOOP_POINT` at the song's loop start (MIDI markers `loopStart`, CC111, as
  for the other console outputs), at tick 0 when the song has none; `END` at
  the loop end or the song's end. A player loops from `END` to `LOOP_POINT`.
- `NOTE_ON` for each note: note, velocity, the bank's program and tone that
  play it. A note that the bank cannot play is left out (with a warning). A
  note with layers in the bank gets one `NOTE_ON` for each layer the bank
  keeps.
- `NOTE_OFF` at each note's end; `CC_SUSTAIN` for CC64 (the player holds
  notes).
- `CC_VOLUME` and `CC_EXPRESSION` for CC7 and CC11 as linear levels: the
  player multiplies them, and MIDI's are General MIDI's squared ones, so v is
  written as v x v / 127. `CC_PAN`, `CC_REVERB` and `CC_MODULATION` for CC10,
  CC91 and CC1 with the MIDI values. A song that never sets CC91 gets
  `CC_REVERB` 0 on each channel at the start (players start at 40), so it is
  dry, as the other console outputs make it.
- `PITCH_BEND`: the bend in units of 1/4096 semitone (8192 = 2 semitones, as
  psmplayer reads it), so the channel's bend range (RPN 0) is applied here: a
  MIDI bend b with range r semitones is written as b x r / 2, as a signed
  16-bit value. Ranges up to 7 semitones fit (32767 is 7.99 semitones);
  wider ones are clamped with a warning.
- `PROGRAM_CHANGE` with the bank's program when a channel's program changes
  (informational: `NOTE_ON` carries the program).
- `USER` for cue points `tag:payload` (as midi2psm).
- `LONG_WAIT` for waits over 65535 ticks.

### Playback rules shared by every console

These are psmplayer's, and the other consoles' players follow them so a
song sounds the same everywhere:

- Channel defaults: volume 100, expression 127, pan 64, sustain off,
  reverb 40, bend 0.
- Gain (amplitude) = v x volume x expression x toneVolume / 127^4, where
  v = velocity^2 / 127, rounded (General MIDI's curve), and toneVolume is the
  bank tone's volume as a linear 0-127 value (each console below says where
  it comes from).
- Pan: p = channel pan + tone pan - 64, clamped to 0-127; left gain x
  (p <= 64 ? 1 : (127 - p) x 2 / 127), right gain x (p >= 64 ? 1 : p x 2 /
  127), each at most 1.
- Pitch: the tone's root (note at which the sample plays at its own rate),
  plus the bend in cents (bend x 200 / 8192). A console whose voices have a
  pitch limit plays higher notes at the limit.
- A `NOTE_ON` names one tone. The converter writes one tone a note (the
  banks keep one zone a key), so the tone index is fixed by the note.
- Voices: a free voice, else the one to steal: sustain-held first, then the
  lowest velocity, then the oldest. A stolen voice is restarted without a key
  off.
- Reverb: a voice keyed on while its channel's reverb is above 0 is sent to
  the console's reverb, if the player has one.

## PS1: `.vab`

Sony's VAB, version 7, as psmplayer reads it (header, 128 program
attributes, 16 tone attributes for each program, 256 VAG sizes in 8-byte
units, the VAG data), uploaded to SPU RAM from 0x1010 in the order of the
size table. `--split` writes `.vh` and `.vb` (`PSM_LoadBankEx`).

- `program`: VAB program index. Melodic programs first, in the order the
  song plays them, then drum kits in groups of 16 notes (the `.seq` output's
  numbering).
- `toneIndex`: the tone (0-15) whose key range holds the note.
- Tone attributes as psmplayer uses them: `center` and `shift` are the note
  at which the sample plays at 44100 Hz, as a whole note and signed cents
  (-50 to 49); `vol` is the linear gain 0-127 from the zone's attenuation;
  `pan`, `min`/`max` key range, `adsr1`/`adsr2` the SPU envelope (simulated
  from the SoundFont's envelope as for `.seq`), `vag` the size table index
  (1-based, entry 0 empty), `reserved2[0]` the sample rate / 16 (as
  midi2psm). `pbmin`/`pbmax` hold the bend range already applied to
  `PITCH_BEND`.
- Samples: SPU ADPCM with loop flags; 254 at most; the SPU's 4x pitch limit
  is kept by resampling, as for `.seq`.

## PS2: `.vab`

The PS1 format, unchanged. The PS2 player uploads the samples to SPU2 RAM
and uses 48 voices (core 0 for 0-23, core 1 for 24-47). The VAB's center notes
are for 44.1 kHz, as on the PS1, so the player scales its pitch registers by
44100 / 48000 for the SPU2. A PS2 bank may hold
up to about 1.9 MiB of samples (SPU2 RAM from 0x5010, less the two cores'
effect areas); one that fits in 512 KiB is also a PS1 bank.

## Dreamcast: `.mpb`

The Manatee program bank (`SMPB` version 2) that the `.mlt` output writes,
uploaded to AICA RAM.

- `program`: MPB program index, a program a song program (bank, program,
  drum kit) in the order the song plays them.
- `toneIndex`: the split of the program's layer 0 whose key range holds the
  note (drum kits: a split a key).
- The split's base note is the note at which its sample plays at 44100 Hz
  (whole semitones: the converter resamples so no fine tune is needed); its
  AR, D1R, D2R, RR, DL and KRS are the AICA envelope; its level byte is an
  attenuation in 0.375 dB steps; its pan is the tone pan (MPB v2's: 32-47 the
  right side, 17-31 the left, 15 steps).
- toneVolume is 127: the player sets TL to the split's level plus the gain in
  0.375 dB steps (-20 log10(gain) / 0.375), DIPAN from the two sides (the far
  side 3 dB a step lower) and DISDL 15.
- Samples: Yamaha ADPCM (default), `--pcm8`, `--pcm16`; loops in 16-bit
  sample positions.

## Nintendo 64: `.ctl` + `.tbl`

The SDK bank file (`ALBankFile`, one bank) and wave table that the `.ctl`
output writes.

- `program`: instrument index, an instrument a song program.
- `toneIndex`: the sound of the instrument whose key map holds the note and
  velocity.
- Pitch: the wave plays at its own rate at note keyBase - detune / 100; a
  note k plays at ratio 2^((k - keyBase) / 12 + detune / 1200) of the bank's
  sampleRate. The player scales by sampleRate / its output rate (libaudio's
  ALCSPlayer does not, so the bank is written for `--n64-rate`).
- toneVolume: the sound's sampleVolume x the instrument's volume / 127;
  tone pan: the sound's samplePan (64 = centre).
- Envelope: the sound's `ALEnvelope` (attack, decay, release times in
  microseconds; attack and decay volumes), linear ramps as in libaudio.
- Samples: VADPCM (default, the wave's book and loop state in the `.ctl`) or
  `--pcm16` (AL_RAW16_WAVE), big-endian.

## Game Boy Advance: `.m4b`

An MP2k voicegroup as one binary file, so a player can load it at any
address (the `.s` output writes the same data as assembler):

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 4 | magic `M4AB` |
| 4 | 2 | version (1) |
| 6 | 2 | voice count (128) |
| 8 | 4 | offset of the voice table |
| 12 | 4 | offset of the first wave |
| 16 | ... | voice table: 128 MP2k ToneData entries of 12 bytes |

ToneData is MP2k's: type (0x00/0x08 DirectSound, 0x40 key split, 0x80
rhythm), key, length/sweep, pan (0x80 | pan for a fixed pan), the wave or
sub-table pointer, attack, decay, sustain, release. Every pointer is written
as an offset from the start of the file; the player adds the address it
loaded the file at. A key split's ToneData points at its 128-entry
sub-voice table and its 128-byte key table; a rhythm voice at a 128-entry
sub-voice table. Waves are MP2k WaveData: type 0, flags (0x4000 loop),
frequency (the rate x 1024 at key 60, the zone's root and fine tune folded
in), loop start, length, then signed 8-bit points and one more point.

- `program`: the voice (0-127): a song program each, in the order the song
  plays them.
- `toneIndex`: for a key split, the sub-voice index its key table gives the
  note; for a rhythm voice, the note; otherwise 0.
- toneVolume: 127 (the zone's attenuation is in the wave's points); tone
  pan: the ToneData pan when it is fixed, else 64.
- Envelope: MP2k's, a step a frame (59.7275 Hz): attack adds `attack` up to
  255, decay multiplies by decay / 256 down to `sustain`, release multiplies
  by release / 256.
- Samples: signed 8-bit PCM only.

## Nintendo DS: `.sbnk` + `.swar`

The Nitro Composer bank and wave archive (SBNK and SWAR, as inside the
`.sdat` output's SDAT).

- `program`: SBNK instrument index, an instrument a bank program the song
  plays.
- `toneIndex`: for a single-region instrument 0; for a key split the region
  (0-7) whose top key is the first at or above the note; for a drum set the
  note minus the set's lowest note.
- Pitch, volume and envelope from the region: its SWAR wave, base note,
  attack, decay, sustain and release (Nitro's 0-127 values), pan. toneVolume
  is 127 (the converter puts the attenuation in the samples).
- The player runs the envelope in software, as Nitro's sequence player
  does, and writes the channels' volume, pan and timer registers.
- Samples: IMA ADPCM (default), `--pcm8`, `--pcm16`; loops on whole words.
