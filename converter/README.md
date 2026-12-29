# openmpt-conv

Convert a tracker module from the command line. The engine detects the input by
content. The output extension selects the writer, case-insensitively.

Download the [latest release](https://github.com/John-Spier/openmpt-conv/releases/latest)
for Windows x64, Linux x64 or macOS 15 and later. The universal macOS package
includes both Apple Silicon (`arm64`) and Intel (`x86_64`) code.
It uses an ad hoc signature and is not notarized by Apple.
Extract the archive and open a terminal in the extracted directory.

**Windows PowerShell**

```powershell
.\openmpt-conv.exe "song.xm" "song.it"
.\openmpt-conv.exe --compatibility "song.mptm" "portable.xm"
```

**Linux and macOS**

```sh
./openmpt-conv "song.xm" "song.it"
./openmpt-conv -c "song.it" "portable.it"
```

- Choose a new output path ending in `.mod`, `.s3m`, `.xm`, `.it` or `.mptm`.
  Other outputs are described below: PlayStation formats, `.mid` with a
  SoundFont, console sequences such as `.sq`, `.sdat` and `.ctl`, and sound
  chip formats such as `.vgm` and `.fur`.
  The converter refuses to overwrite existing files.
- Use `-c` or `--compatibility` for OpenMPT's IT and XM compatibility writers.
  These omit OpenMPT extensions and impose stricter format limits.
- Use `--` before filenames starting with a dash. Use `--help` for usage.
- [FORMATS.md](FORMATS.md) lists which inputs convert to which outputs.
- Exit status 0 means the writer succeeded, 1 indicates a conversion or file
  error, and 2 indicates invalid arguments. Diagnostics go to standard error.

## PlayStation exports

| Command arguments | Files created |
| --- | --- |
| `song.it game.hit` | HITMOD song with embedded samples |
| `--split song.mod game.hit` | HITMOD song and `game.smp` for MOD_LoadEx |
| `song.xm game.xmp` | Nugget xmplayer song and `game.smp` |
| `--psx page song.xm game.xm` | Jason Page XM2PSX track and `game.xmh` / `game.xmb` |
| `--psx packed --bank vab song.it game.xm` | Packed XM2PSX track and `game.vab` |

Use a different basename for each export. Plain `.xm` still writes a normal
XM with embedded samples. The two Page variants require external samples.
Choose `--bank xmh` (default), `vab`, `vag` or `all`. Individual VAG filenames
use zero-based instrument and sample slots, for example `game_0_0.vag`.
XM2PSX VAB banks use only the first sample of each instrument. Use VAG
or XMH/XMB to keep all samples. Fitting counts the samples being exported.
Page banks expand ping-pong loops into forward and reversed PCM before ADPCM
encoding. Use `--no-ping-pong` to encode them as forward loops only. This
option is specific to Page banks. Nugget uses its own ping-pong handling.

All PSX formats accept these options.

- `--stretch all` or `--stretch 1,3,7` targets one-based sample numbers in
  export order. It resamples selected loops for 28-frame SPU blocks and adjusts
  pitch. HIT uses modconv's note and effect rewriting and can fall back to
  rounding if transposition would go out of range.
- `--reverb 32768` or `--reverb 0x8000` reserves 32 KiB at the top of SPU RAM.
  The default is zero. The sample budget is 524288 minus 0x1010 bytes for
  system use minus the reserve. The converter counts encoded sample blocks
  including alignment and loop overhead. Set the same reserve in your player.
- `--fit` or `-f` reduces sample rates when the bank is too large. The
  converter reports final usage and fails if the bank still cannot fit.
  Rate reduction can lose high frequencies. HIT has a limited note table,
  so extreme reductions can clamp notes. Check the conversion warnings.
- `--only-if-shrunk` enables `--fit` for PlayStation exports. If fitting
  requires no sample rate reductions, the command exits successfully and
  silently, leaving all output files untouched. Errors are still reported.

```sh
./openmpt-conv --stretch all --fit --reverb 0x8000 song.it game.xmp
./openmpt-conv --psx packed --bank all --stretch 2,4 --fit song.xm battle.xm
```

The SPU has 24 voices. Unpacked Page tracks preserve up to 32 XM channels.
As in XM2PSX, packed tracks keep the channel count but omit events above
channel 24. Both Page modes warn above 24. Check player limits. HIT and Nugget
remove empty channels as needed and reject more than 24 active channels. HIT uses an intermediate MOD with
its pattern and sample limits. Nugget uses a compatibility XM. Page preserves
FastTracker 2 headers where possible. A sample bank with no orders gets a
silent order for console playback. The encoder can produce different ADPCM
bytes from the original XM2PSX application.

## OPL instruments

S3M and MPTM keep native OPL patches. For other formats the converter uses
OpenMPT's OPL emulator to sample each patch at middle C in its existing slot.
It captures one second of the held sound, finds a loop for sustained tones,
and includes a half-second release for IT. Transposing one recording cannot
reproduce every aspect of FM key scaling, dynamic timbre or release timing.
Rendered patches count toward the same PSX budget as other samples.

## MIDI input and sound banks

MIDI files (`.mid`, `.rmi`) need instruments. Pass a DLS or SoundFont bank with
`--soundfont`, as in `--soundfont gm.sf2 song.mid song.it`. Without the option,
the converter uses a bank embedded in an RMI file, or a bank with the same name
next to the MIDI file (`song.sf2`, `.sf3`, `.sf4`, `.sbk` or `.dls`). It reports
how many MIDI instruments the bank supplied. Drum notes on MIDI channel 10 take
the bank's drum kit. The result can go to any output format.

MOD, S3M, XM and IT players know only classic tempo (a tick lasts 2.5 / tempo
seconds), so a MIDI file for those outputs is imported at 4 rows a beat in
64-row patterns, with the speed (ticks a row) that makes the file's tempos
whole numbers from 33 to 255: tempo = speed x BPM / 6. MPTM output keeps
OpenMPT's modern tempo.

## Sound chip exports

These outputs go through [Furnace](https://github.com/tildearrow/furnace)'s
engine and chip emulators:

| Extension | Output |
| --- | --- |
| `.vgm` | VGM 1.71 register log with sample data blocks |
| `.fur` | Furnace module |
| `.dmf` | DefleMask module, for chips and songs DefleMask supports |
| `.s98` | S98 register log |
| `.bin` | Furnace command stream |
| `.zsm` | Commander X16 ZSM, needs `ym2151` (or VERA in Furnace input) |
| `.sap` | Atari SAP-R, needs a single POKEY (Furnace input only) |
| `.asm` | Atari 2600 TIunA, needs a TIA (Furnace input only) |
| `.tone` | iPod alarm tone, needs a PC speaker (Furnace input only) |

```sh
./openmpt-conv song.it song.vgm
./openmpt-conv --chips segapcm,ym2612 --map ch1-6=ym2612 song.s3m arcade.vgm
./openmpt-conv --alloc priority --chips c140 --prio ins1=5 song.mid song.vgm
./openmpt-conv --preview check.wav song.xm song.vgm
```

The converter plays the song with OpenMPT and records every voice on every
tick: sample, pitch, volume, panning and note starts, including New Note
Action voices. It then writes these as Furnace rows, one tick per row, with
idle ticks merged into longer rows. All tracker effects, envelopes and
tempo changes are rendered this way, so the Furnace module contains notes
with `E5xx` fine pitch, volume and `80xx` panning rather than the original
effects. The Furnace tick rate defaults to the song's first tick rate, at most
150 Hz. Set it with `--tick-rate`. A Furnace song holds at most 65536 rows.
The loop point of the tracker song becomes the VGM loop point.

`--preview FILE.wav` renders the result with Furnace's chip emulators so you
can listen to the conversion.

### Chips

`--chips` lists chips in order, separated by commas. Repeat a name for a second
chip of the same kind. VGM holds at most two of each, one RF5C68, and two C140
or C219 chips combined. Without `--chips` the converter uses SegaPCM, a second
SegaPCM in fixed mode if the song uses more than 16 sample channels, and OPL3
for AdLib instruments.

| Name | Chip |
| --- | --- |
| `segapcm` | Sega PCM, 16 PCM channels |
| `rf5c68` | Ricoh RF5C68, 8 PCM, 64 KiB RAM |
| `multipcm` | Yamaha YMW258-F MultiPCM, 28 PCM |
| `ymz280b` | Yamaha YMZ280B, 8 PCM |
| `c140`, `c219` | Namco C140, 24 PCM, and C219, 16 PCM |
| `qsound` | Capcom QSound, 16 PCM |
| `es5506` | Ensoniq ES5506, 32 PCM |
| `ym2612` | Yamaha OPN2, 6 FM. FM 6 doubles as the sample DAC |
| `ym2610b`, `ym2608` | Yamaha OPNB and OPNA, 6 FM and 1 ADPCM-B sample channel |
| `ym2203`, `ym2151` | Yamaha OPN, 3 FM, and OPM, 8 FM |
| `opl`, `opl2`, `y8950`, `opl3` | Yamaha OPL family, 9 or 18 FM |

The tests measure pitch on every PCM chip listed here in Furnace's emulation.
GA20, X1-010, K053260 and VERA are not offered because they came out silent or
out of tune. Fixed-rate channels such as YM2610 ADPCM-A cannot play pitched samples
and are not used.

### Channel assignment

`--alloc fixed` (the default) gives each pattern channel its own chip channel,
one for samples and one for AdLib instruments if it plays both. Notes still
sounding from New Note Actions are cut, as on a channel of a real chip.
Pattern channels without a free chip channel are dropped with a warning.

`--alloc priority` treats chip channels as a pool of voices. A new note takes
a free channel. Otherwise it takes over the channel of a lower priority note,
then of a released, the same pattern channel's, a quieter or the oldest note.
A note with a higher priority than every playing note is never cut, and a new
note that cannot win is dropped. `--prio SRC=N` sets the priority (default 0).

`--map SRC=TARGET` restricts where notes may play. The first matching map wins.

- `SRC` is `chN` or `chN-M` (pattern channels), `insN-M` (instruments),
  `smpN-M` (samples), `adlib`, `pcm` (all non-AdLib samples) or `all`.
  Instruments and samples are matched in priority mode only.
- `TARGET` is a chip name, optionally `#2` for the second chip of that kind and
  `:N` or `:N-M` for its channels, for example `ym2612:6` or `segapcm#2:1-8`.
  Separate several targets with commas.

### AdLib instruments

`--adlib CHIP` chooses where AdLib (OPL) instruments play. On an OPL chip the
patch is copied. On `ym2612`, `ym2610b`, `ym2608`, `ym2203` or `ym2151` the
2-operator patch becomes operators 1 and 2 of a 4-operator voice, with
envelope rates scaled for the slower OPN envelope clock. These chips only have
sine waves, so other OPL waveforms are lost with a warning. On a PCM chip such
as `segapcm`, each patch is sampled as described under [OPL instruments](#opl-instruments).

### Sample memory and hardware playback

VGM players load sample data blocks into the chip's sample RAM or ROM. The
converter puts each sample only into the memory of the chips that play it and
checks every chip's capacity, for example 64 KiB for the RF5C68. If samples do
not fit, the conversion fails. With `--fit` the converter halves the rate of
the largest sample on that chip until everything fits, keeping the pitch.
The YM2612 DAC has no sample memory and streams from the VGM data block.
Chips clamp playback rates above their maximum, which detunes notes. Measured
in Furnace's emulation, the limits are about 31 kHz for SegaPCM, 42 kHz for
C140, 44 kHz for C219 and ADPCM-B, and 88 kHz for YMZ280B. The YM2612 DAC is
kept at 26 kHz, below its measured limit. The converter resamples a sample that
is played faster than its chip allows.

### Furnace, DefleMask and FamiTracker input

Furnace (`.fur`), DefleMask (`.dmf`), FamiTracker (`.ftm`, `.dnm`) and TFM
Music Maker (`.tfm`) modules load through Furnace. Converted to a sound chip
format without chip options, they keep their own chips.

```sh
./openmpt-conv song.fur song.vgm                 # same chips
./openmpt-conv --chips segapcm song.dmf pcm.vgm  # FM and PSG as samples
./openmpt-conv song.fur song.it                  # tracker module
./openmpt-conv --opl song.fur song.s3m           # FM as S3M AdLib
./openmpt-conv song.ftm song.mid                 # MIDI and SoundFont
```

For every other output, and whenever `--chips`, `--map`, `--adlib`, `--alloc`,
`--prio`, `--tick-rate` or `--opl` is given, the converter plays the song in
Furnace and records each chip channel's note, pitch, volume and panning on
every tick. Furnace's emulators sample each chip instrument by playing C-4 on
its channel for 1.5 seconds. Loops are found in the recording and the release
is measured after key-off. Arpeggio, pitch and volume macros are left out of the
recording because they come from the capture. Duty, wave and other timbre
macros stay in it. Sample instruments keep their own samples. The result then
goes through the same steps as a tracker song: to tracker formats, to MIDI with
a SoundFont, or to any chip set with channel assignment.

- Tracker output uses one tick per row at speed 1, with idle ticks merged by
  speed commands. Pitch changes become fine and extra-fine portamento.
  Jumps larger than one semitone per tick, such as arpeggios, restart the note
  at the estimated sample position, which can click. The tick rate is limited
  to the format's tempo range (classic tempo, rate = tempo × 2 / 5).
- `--opl` turns FM instruments (OPN, OPM, OPL, OPZ) into 2-operator OPL patches
  for S3M or MPTM output, or into AdLib voices for `--adlib` on sound chip
  output. A 4-operator patch keeps its loudest carrier and strongest
  modulator, so complex algorithms lose detail.
- Songs with non-linear pitch are played with linear pitch so that the pitch
  can be read. Slides can then run at slightly different speeds.
- One recording per instrument and channel type cannot reproduce key scaling,
  chip filters or effects that change the timbre while a note plays.

### VGM input

VGM and VGZ files are read by decoding the register writes of each chip into
notes, pitch, volume, panning and instruments, sampled once per tick. The
result is a Furnace song on the same chips, which then converts like a `.fur`
file: to `.fur`, `.dmf` or `.vgm` on the original chips, to other chips with
`--chips`, or to tracker formats and MIDI.

```sh
./openmpt-conv game.vgz game.fur                   # editable Furnace module
./openmpt-conv --chips ym2151 genesis.vgm opm.vgm  # YM2612 and PSG to OPM
./openmpt-conv game.vgm game.it
```

- Tone and FM chips: SN76489, AY-3-8910/YM2149, YM2612 (with channel 3
  special mode and CSM), YM2151, YM2203, YM2608 and YM2610/YM2610B (FM, SSG, ADPCM-A,
  ADPCM-B and the YM2608 rhythm unit), YM3526, YM3812, Y8950 (with its ADPCM),
  YMF262 (with 4-operator voices), YM2413 and VRC7, NES APU with the Famicom
  Disk System, Game Boy, HuC6280, K051649/K052539 (SCC, SCC+) and POKEY (with
  AUDCTL clocks, 16-bit pairs and filters; Furnace writes the same periods,
  except that buzz periods snap to the ones Furnace allows). YM2413,
  OPL and OPL3 rhythm modes become Furnace's drum channels, and OPN CSM mode
  (timer A keying channel 3) Furnace's CSM systems with a CSM Timer channel.
- Sample chips: SegaPCM, RF5C68, RF5C164, OKIM6295, YMZ280B, C140, C219
  (ASIC 219, with noise voices), QSound (with its three ADPCM voices) and
  MultiPCM. The sample a voice plays is cut from the chip's ROM or RAM when it
  starts and becomes an instrument on the same chip, stored only in that
  chip's sample memory.
  RF5C68/RF5C164 drivers that stream audio into RAM while a voice plays are
  recorded as they play. Such recordings can exceed the chip's 64 KiB, which
  the converter reports; assign them to a chip with more memory with --chips.
- Samples written straight to a DAC become sampled notes: YM2612 register
  0x2A, NES $4011, PC Engine DDA and 32X PWM. 32X PWM goes to Furnace's
  generic PCM DAC, which VGM output cannot hold, so move it with --chips.
- FM patches are read at each key-on. Patches that differ only in carrier level
  share an instrument, and the difference becomes the note volume.
- Envelopes, length counters and sweeps of the NES and Game Boy are emulated, so
  their volume and pitch changes appear per tick. Game Boy pulse and noise
  notes use the chip's own envelope.
- Furnace names notes per system like DefleMask, so some chips play octaves
  away from the note name (SN76489 two octaves up; NES pulses, PC Engine, SCC
  and FDS one up; the Game Boy wave channel one down). The converter writes
  the notes that sound at the original pitch on the same chip.
- Chip clocks and the file's chip volumes (VGM 1.70 extra header) carry over.
- Not converted: QSound echo and filters. Other chips in the file are listed in
  a warning and left out.
- The tick rate is the most common wait between register writes, usually 60 or
  50 Hz, and at least 50 Hz. --tick-rate overrides it.
The register layouts and frequency formulas follow the chip datasheets and
[vgm-conv](https://github.com/digital-sound-antiques/vgm-conv) by Mitsutaka
Okazaki, which converts VGM files between chips at register level.

### Console music rips

NSF, NSFE, GBS, HES, KSS, NSD, SGC and ZXAY files are played by
[nsf2vgm](https://github.com/John-Spier/nsf2vgm) (NEZplug++) and recorded as
VGM, then read as above. `--track N` picks a track in playlist order and
`--length SECONDS` sets the recording length. By default the file's own track
time is used, or 120 seconds. nsf2vgm maps expansion chips to VGM chips: FME7
to YM2149 and VRC7 to YM2413. Its header does not mark VRC7, so YM2413 preset
patches apply. N163 comes out as RF5C164 voices looping its waveforms, MMC5
PCM as 32X PWM, FDS as the NES APU's FDS channel, and VRC6 as Game Boy
channels.

```sh
./openmpt-conv --track 3 game.nsf track3.vgm
./openmpt-conv --track 2 --length 90 game.gbs track2.it
```
### SPC, SID, SAP and GYM

SPC files (SNES APU snapshots) are played with the SPC-700 and S-DSP emulation
of [game-music-emu](https://github.com/libgme/game-music-emu). Every DSP
register write is recorded, and BRR samples are cut from audio RAM when a voice
keys on. The result is a Furnace song on Furnace's SNES chip: one instrument
per sample and key-on envelope (ADSR or gain), with volume, panning, phase
inversion, echo, noise, pitch modulation and later envelope changes as
effects. The ID666 length is used unless `--length` is given.

PSID and RSID tunes are played with
[libsidplayfp](https://github.com/libsidplayfp/libsidplayfp) on its C64
emulation (SIDLite engine), and every SID register write is recorded. Each SID
becomes a Furnace C64 system (6581 or 8580 and PAL or NTSC from the tune's
header): notes from the gate bit, an instrument per waveform, envelope, ring
modulation, sync and filter routing at gate-on, and waveform, envelope, pulse
width, filter and volume changes as effects. Pitch keeps following a voice
after its gate closes while its release can still be heard. `--track N` picks a
subtune (default: the tune's start song); the length is 120 seconds unless
`--length` is given. Samples played through the volume register (digis) are not
converted and give a warning.

SAP files (Atari 8-bit, one or two POKEYs) are played with game-music-emu's
6502 and POKEY emulation and every POKEY write is recorded as a VGM, then read
as above. `--track N` picks a song (default: the file's DEFSONG) and the TIME
tag gives the length unless `--length` is given. Volume-only output (samples)
is not converted.

GYM register logs (Genesis YM2612 and SN76489, raw or GYMX, packed or not)
become a VGM with the GYMX loop point and are read as above.

```sh
./openmpt-conv --length 90 song.spc song.fur
./openmpt-conv --track 2 tune.sid tune.it
./openmpt-conv --track 2 tune.sap tune.vgm
./openmpt-conv song.gym song.vgm
```
### PSF, PSF2, SSF, DSF, 2SF and NCSF

PSF (PlayStation) and PSF2 (PlayStation 2) files, including miniPSF sets with
their `_lib` files, are played with the core of
[PSF SPU Player](https://github.com/John-Spier/PSF-SPU-Player): Audio
Overload's emulation with a high-level BIOS and IOP, so no console BIOS is
needed, and the PeOPS SPU and SPU2. SSF (Saturn) and DSF (Dreamcast) files are
played with [Highly Theoretical](https://github.com/kode54/Highly_Theoretical)
(68000 or ARM7 with the SCSP or AICA). 2SF (Nintendo DS) files are played with the
DeSmuME core of [in_xsf](https://github.com/CyberBotX/in_xsf) (ARM9 and ARM7
with a high-level BIOS and the SPU), and NCSF (Nitro Composer songs) with its
SSEQ player. [psflib](https://github.com/kode54/psflib) loads SSF, DSF, 2SF and
NCSF sets.

Every key-on is recorded with its sample, cut from sound RAM as the chip
would play it: SPU ADPCM blocks up to the end flag with the loop the block
flags and loop address give, or SCSP/AICA PCM and ADPCM up to the loop end
with forward, backward or ping-pong loops, or DS PCM8, PCM16 and IMA ADPCM,
with PSG square and noise channels as looped samples. The chip's voices are read every 32
samples, and the result is captured like a chip song: one pattern channel per
hardware voice, with the hardware envelope, volume and panning in the volume
and pan of each tick and pitch slides between ticks. So any output works:
tracker modules, MIDI with a SoundFont, sound chips and the console formats.
The tick rate is twice the driver's rate (up to 150 Hz; `--tick-rate` with
chip output sets it). The length and fade tags give the recording length
unless `--length` is given.

Not converted: reverb and DSP effects (conversions are dry), SPU noise and
pitch modulation, the SCSP/AICA noise source, SCSP FM, the AICA filter and LFOs
faster than 15 Hz. Each gives a warning.

```sh
./openmpt-conv "01 Title.minipsf" title.it
./openmpt-conv --chips es5506 song.psf2 song.vgm
./openmpt-conv --length 90 stage1.minissf stage1.mid
./openmpt-conv boss.dsf boss.xm
./openmpt-conv "03 Field.mini2sf" field.vgm
```

### GSF and USF

GSF (Game Boy Advance) files are played with the VBA-M core of
[in_xsf](https://github.com/CyberBotX/in_xsf). The four Game Boy channels
become voices like the chips above; the two Direct Sound FIFOs, which games
fill with their own software mix, become one long sample each, at the FIFO
timer's rate. USF (Nintendo 64) files are played with
[lazyusf2](https://github.com/derselbst/lazyusf2). The N64 mixes every voice
in software on its RSP, so the conversion holds the recording: left and right
as two long samples. Songs that VGMTrans reads (most GSF use MP2k) become
sequences instead, see below.

### VGMTrans formats

[VGMTrans](https://github.com/vgmtrans/vgmtrans) finds sequences, instruments
and samples in rips and raw data: PSF (Square's AKAO, FFT, Sony SEQ/VAB,
Konami, Heartbeat, Tamsoft, ...), PSF2 (Sony BQ/HD/BD, Square BGM/WD), SSF
(Sega), GSF (MP2k), 2SF and NCSF (Nitro Composer), SPC and RSN (many SNES
drivers), and MAME ROM set zips (CPS1/2/3, Konami). Such a song becomes a MIDI
file with VGMTrans's SF2 bank (DLS with `--midi-bank dls`): `.mid` output
writes both, other outputs read them like MIDI with a SoundFont.

For PSF-family files and SPC, VGMTrans is tried before the emulator; other
files are given to VGMTrans when nothing else reads them. A rip plays one
song: if VGMTrans finds several, the one named after the rip's title tag is
used, else the rip is played by its emulator. `--track N` converts VGMTrans's
Nth song instead, and `--emulate` always plays the rip. When VGMTrans's result
has no notes or lacks most of the song's instruments, the rip is played too.
VGMTrans's sequences keep notes, programs and controllers but not every
envelope and effect, so the emulator often sounds closer.

```sh
./openmpt-conv "01 Title.minigsf" title.it
./openmpt-conv --emulate "01 Title.minigsf" title.it
./openmpt-conv --track 3 game.spc song3.mid
./openmpt-conv sfa3.zip sfa3.it
./openmpt-conv "02 Peach's Castle.miniusf" castle.it
```
### N64 ROMs

Nintendo 64 ROM images (`.z64`, `.v64` and `.n64` byte orders) are read with
the code of SubDrag's N64 Soundbank Tool
([N64-Tools](https://github.com/jombo23/N64-Tools)), which knows where
hundreds of games keep their sound banks and sequences. The song becomes a
MIDI file with a DLS bank of the game's instruments, read like VGMTrans's
results above; N64 sequences have no drum channel, so MIDI channel 10 plays
an instrument like the others. The tool's game list (`gameconfig.ini`,
`gameconfigsound.ini` and `gameconfigmidi.ini`) is read from next to the
executable.

The game is found from the ROM's internal name, region and version and the
file name: every word of a game's name must be in them, and its region must
match. When no game or several fit, the candidates are listed; `--game NAME`
names one (its full name or a unique part of it). `--track N` picks the Nth
song of the game (default 1); songs without notes, such as silence and some
sound effects, or without instruments give an error. USF rips of N64 games are emulated instead, see
above.

```sh
./openmpt-conv "Mario Kart 64 (USA).z64" mk64.it
./openmpt-conv --track 5 "GoldenEye 007 (USA).z64" depot.mid
./openmpt-conv --game "Turok 2 - Seeds of Evil (U)" --track 3 turok2.n64 t2.it
```
## MIDI export

A `.mid` output also writes a bank of the song's samples with the same name:
a SoundFont 2 (`.sf2`) by default, or DLS with `--midi-bank dls`. Load both into
a SoundFont or DLS synthesizer.

```sh
./openmpt-conv song.it song.mid          # song.mid and song.sf2
./openmpt-conv --midi-bank dls song.xm song.mid
```

Each sample becomes a preset (bank 0 holds the first 128 samples, bank 1 the
next 128). Each note plays on a MIDI channel of its own with pitch bend set to
±12 semitones, so slides, vibrato, volume (CC 11) and panning (CC 10) follow
the tracker effects tick by tick. Fifteen MIDI channels are used, leaving
channel 10 for drums. `--alloc` and `--prio` work as for chips. Fixed mode maps
pattern channel N to MIDI channel N modulo 15. AdLib patches are sampled.
Ping-pong loops are unrolled into forward loops. Loop markers `loopStart` and
`loopEnd` mark the song's loop.

## Console sequence exports

These outputs write a song in a console's own sequence and instrument bank
formats, for the console's sound driver to play. Any input works: a MIDI file
uses its own events and its bank (`--soundfont`, an RMI's DLS, or an SF2/DLS
next to the file), and tracker songs, chip songs and rips become MIDI and a
bank first. The extension picks the format:

| Output | Files | Plays on | Samples |
| --- | --- | --- | --- |
| `.seq` | `.seq` and `.vab` (`--split`: `.vh` and `.vb`) | PS1 libsnd | SPU ADPCM |
| `.sq` | `.sq`, `.hd`, `.bd` | PS2 CSL (modmidi, modhsyn) | SPU2 ADPCM |
| `.ton` | `.ton`, `.seq`, `.map` | Sega Saturn SGL driver | PCM16 (`--pcm8`) |
| `.s` | one GNU assembler file | GBA MP2k (m4a) | 8-bit PCM |
| `.sdat` | one SDAT | Nintendo DS Nitro Composer | IMA ADPCM (`--pcm8`, `--pcm16`) |
| `.mlt` | `.mlt`, `.msb`, `.mpb` | Dreamcast Manatee | Yamaha ADPCM (`--pcm8`, `--pcm16`) |
| `.txt` | MML text and a folder of `.brr` | SNES AddMusicK | BRR |
| `.ctl` | `.ctl`, `.tbl`, `.sbk` | N64 SDK ALCSPlayer | VADPCM (`--pcm16`) |

```sh
./openmpt-conv --soundfont gm.sf2 song.mid song.sq     # song.sq, song.hd, song.bd
./openmpt-conv song.it song.sdat
./openmpt-conv --fit song.mid song.txt                # lower sample rates to fit ARAM
```

Each bank holds only the instruments, zones and samples the song plays.
Velocity, volume, expression and pan are converted to each driver's own
curves, measured on its real code in an emulator, so that the song keeps
General MIDI's balance. `--fit` lowers sample rates until the bank fits the
sound RAM where the console has a fixed amount (PS1, PS2, Saturn, SNES);
without it a bank that does not fit is an error. `--reverb` keeps sound RAM
free for the reverb work area on the PS1 and PS2. A flag that does not apply
to the chosen format is an error.

Notes for each format:

- `.txt` (AddMusicK): the song text goes in AddMusicK's `music` folder and the
  folder of samples in its `samples` folder. The SNES has eight channels, so
  notes beyond eight at once are cut or dropped; repeated passages become
  label loops to save ARAM. Releases are the DSP's own.
- `.ctl` (N64): the bank is tuned for the game's synthesizer output rate,
  22050 Hz unless `--n64-rate HZ` gives another (8000 to 48000; the bank's
  sample rate field holds it). The SDK's ALCSPlayer does not adjust pitch for
  another rate (measured: a bank for 32000 Hz plays 6.4 semitones low in a
  22050 Hz game), so give the game's own rate. Games give their sequence player
  a fixed buffer, so long songs may need a game or program that allows a
  bigger one.
- `.s` (MP2k): the symbol names come from the file name; assemble it into the
  game with the MP2k engine.
- `.mlt` (Manatee): the MLT puts the MSB and MPB at the start of AICA RAM; the
  `.msb` and `.mpb` are also written alone.

## Nugget formats

[Nugget](https://github.com/pcsx-redux/nugget), pcsx-redux's PS1 SDK, has
three music players: `xmplayer` (modules), `psmplayer` (sequences) and
`spdplayer` (register dumps). The converter writes all three, and an
equivalent of each for the PS2, Dreamcast, Nintendo 64, Game Boy Advance and
Nintendo DS. `--console` picks the console (default `ps1`); the extension
picks the kind:

| Output | Files | What it is |
| --- | --- | --- |
| `.xmp` | `.xmp` and `.smp` | A FastTracker 2 module with the console's samples; the player runs the effects |
| `.psm` | `.psm` and the bank | PSM events with the console's own bank: PS1/PS2 `.vab`, Dreamcast `.mpb`, N64 `.ctl` and `.tbl`, GBA `.m4b`, DS `.sbnk` and `.swar` |
| `.spd` | `.spd` | Register writes at a tick rate (`--tick-rate`, default 240 Hz), with the samples |

```sh
./openmpt-conv --soundfont gm.sf2 song.mid song.psm              # song.psm, song.vab
./openmpt-conv --console ds song.it song.xmp                     # NDXM song and samples
./openmpt-conv --console dc --pcm16 song.mid song.spd
./openmpt-conv --length 120 game.minipsf game.spd                # the game's own SPU writes
```

A PS1 PSF with `.spd` output is recorded with PSF SPU Player's converter: the
PSF plays in its core, and its SPU writes and SPU RAM become the dump. Other
input for `.spd` becomes a `.psm` sequence and bank first, which the converter
then plays with a simulation of the console's PSM player. Encodings: SPU
ADPCM on the PS1 and PS2; Yamaha ADPCM, `--pcm8` or `--pcm16` on the Dreamcast;
VADPCM or `--pcm16` on the N64; 8-bit PCM on the GBA; IMA ADPCM, `--pcm8` or
`--pcm16` on the DS. A PS2 file that fits the PS1's limits is written in the
PS1 format, so both consoles play it. The formats are specified in
[specs/](specs/README.md).

The PS1 files play in nugget's players as they are. Measured with the
players built unchanged and run in the PSF core, against OpenMPT's render of
the source MIDI file (crash-09, 30 s): `.psm` 0.90 spectrum, 0.92 notes; `.spd`
0.86 / 0.90; `.xmp` 0.83 / 0.92; a PSF recorded as `.spd` 0.99 / 0.99 against the
PSF itself. The other consoles' players are planned; until then their files are
checked with a reference renderer of the register dumps (`.spd` 0.88-0.92
spectrum, 0.97-0.98 notes for the same song).

## What to expect

This build uses the libopenmpt engine from OpenMPT 1.32.13.00 with saving enabled.
The public libopenmpt API does not expose the module writers. The CLI shares
OpenMPT's format conversion code and does not require the tracker GUI.

The input loaders include tracker modules, ZIP and gzip containers, WAV, MIDI
and UAX, plus the Furnace formats above. The converter writes modules, console
banks, MIDI with sound banks and sound chip formats. It does not mix the song
down to audio, except for `--preview`. It does not instantiate plugins or load
external samples or instruments from disk. Songs relying on these can be silent
or incomplete. In particular, ITP project files may depend on external instruments.

Keep the source file. Warnings describe many potential losses, but successful
conversion does not guarantee identical playback. MOD and S3M convert instruments
to samples and resize patterns to 64 rows, truncating longer patterns. MOD keeps
only 31 samples. Channels above the writer's limit can be dropped.

## Build and test

The executable incorporates GPL-2.0-or-later code from
[PCSX-Redux](https://github.com/pcsx-redux/pcsx-redux) and
[Furnace](https://github.com/tildearrow/furnace), including the libraries and
chip emulators Furnace bundles, MIT-licensed
[nsf2vgm](https://github.com/John-Spier/nsf2vgm) with NEZplug++, LGPL-2.1-licensed
[game-music-emu](https://github.com/libgme/game-music-emu) and GPL-2.0-or-later
[libsidplayfp](https://github.com/libsidplayfp/libsidplayfp),
[PSF SPU Player](https://github.com/John-Spier/PSF-SPU-Player) (with Audio
Overload's BSD-licensed PSF code and the GPL PeOPS plugins), GPL-3.0
[Highly Theoretical](https://github.com/kode54/Highly_Theoretical), which makes
the executable as a whole GPL-3.0, MIT-style
[psflib](https://github.com/kode54/psflib), the GPL-2.0-or-later DeSmuME and VBA-M
cores of [in_xsf](https://github.com/CyberBotX/in_xsf), GPL-2.0-or-later
[lazyusf2](https://github.com/derselbst/lazyusf2) (Mupen64Plus) and zlib-licensed
[VGMTrans](https://github.com/vgmtrans/vgmtrans) with its MIT-licensed fmt, spdlog,
mio and nlohmann-json and LGPL-3.0 unarr, and public-domain (Unlicense)
[N64-Tools](https://github.com/jombo23/N64-Tools) code, copied into
`converter/n64tools`. See the bundled licenses. The release's `-source.tar.gz` archive includes the pinned dependencies.
GitHub's automatic source ZIP omits submodules. For a Git clone, initialize
only the required submodules from the repository root.

```sh
git submodule update --init converter/pcsx-redux
git -C converter/pcsx-redux submodule update --init third_party/args third_party/fmt
git submodule update --init converter/furnace
git -C converter/furnace submodule update --init extern/fmt extern/adpcm extern/YM2414-LLE
git submodule update --init converter/nsf2vgm
git submodule update --init converter/game-music-emu
git submodule update --init converter/libsidplayfp
git submodule update --init converter/PSF-SPU-Player
git submodule update --init converter/Highly_Theoretical
git submodule update --init converter/psflib
git submodule update --init converter/in_xsf
git submodule update --init converter/lazyusf2
git submodule update --init converter/vgmtrans
git -C converter/vgmtrans submodule update --init lib/fmt lib/spdlog
```

The build compiles modconv and the XM conversion library directly. CMake
adapts the SPU limit and widens a MOD byte counter in the build directory.
The PCSX-Redux checkout remains unchanged. Furnace's engine is built as a
library from a copy of its CMake script in the build directory, without the
GUI or audio output, and OpenMPT's DLS and SoundFont reader is compiled from a
copy without its tracker-only guard. The checkouts remain unchanged.

Use CMake 3.20 or newer, Ninja and a C++20 compiler. On Windows use a
Visual Studio x64 Native Tools prompt.

```text
cmake -S converter -B bin/conv -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build bin/conv
```

On Linux and macOS run `python3 converter/test.py bin/conv/openmpt-conv`.
On Windows run `python converter/test.py bin/conv/openmpt-conv.exe`.

Run `converter/test_psx.py` the same way for PSX and OPL regression tests.
An optional second argument points to the original XM2PSX `dsb_example` folder.
Those reference files are not distributed with the project.

Run `converter/test_chips.py` the same way for MIDI, SoundFont, DLS and sound
chip tests. It needs NumPy (`python -m pip install numpy`). It renders each
result with `--preview` and measures pitch and timing in the audio.

Python 3 is needed only for the tests. The suite converts fixtures and generated
inputs, checks format signatures, opens the results again, and checks error
handling and overwrite protection.

## Publish a release

Pushing a stable version tag such as `v1.2.3` runs the
[release workflow](https://github.com/John-Spier/openmpt-conv/actions/workflows/converter-release.yml).
The workflow builds the tagged source and tests each extracted archive on
Windows x64, Linux x64 and Intel macOS. It also checks both architectures
and the signature of the universal macOS executable.
After all three jobs pass, the workflow creates the release or updates its
matching downloads and publishes `SHA256SUMS.txt`.

To rebuild an existing version, select **Run workflow** on `master` and enter
the existing tag. This replaces the matching archives and checksums while
preserving the tag, release notes and unrelated assets.
