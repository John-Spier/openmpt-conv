# Nugget formats and their console equivalents

Nugget (pcsx-redux's PS1 SDK) has three music formats, each with a player:

| Kind | Nugget file | Player | What the console does |
| --- | --- | --- | --- |
| Module | `.xmp` song + `.smp` samples | `xmplayer` | runs the tracker's effects and writes the voices |
| Sequence | `.psm` events + `.vab` bank | `psmplayer` | allocates voices, computes pitch and volume |
| Register dump | `.spd` | `spdplayer` | replays register writes at a tick rate |

The converter writes all three for the PS1 and an equivalent of each for the
PS2, Dreamcast, Nintendo 64, Game Boy Advance and Nintendo DS. These
documents are the specifications. The PS1 formats are Nugget's own,
described in [ps1dev/standards](https://github.com/ps1dev/standards)
(`PSM.md`, `SPUDUMP.md`) and in nugget's `xmplayer.h`; the documents here say
what the converter writes in them and define the other consoles' formats.

- [psm.md](psm.md): sequences. One event stream for every console (PSM
  version 1); each console's bank is its SDK's own format.
- [spd.md](spd.md): register dumps. The SPUDUMP packet stream for every
  console; each console has its own magic, register space and sample data.
- [xmp.md](xmp.md): modules. The PSXM song layout for every console; each
  console has its own magic and sample encodings.

## Files and options

| Console | `--console` | Module | Sequence | Register dump |
| --- | --- | --- | --- | --- |
| PS1 | `ps1` (default) | `.xmp` + `.smp` (`PSXM`) | `.psm` + `.vab` | `.spd` (`PSXSPUDUMPv1r1`) |
| PS2 | `ps2` | `.xmp` + `.smp` (`PSXM`, up to 32 channels) | `.psm` + `.vab` | `.spd` (`PS2SPUDUMPv1r1`) |
| Dreamcast | `dc` | `.xmp` + `.smp` (`DCXM`) | `.psm` + `.mpb` | `.spd` (`DCAICADUMPv1r1`) |
| Nintendo 64 | `n64` | `.xmp` + `.smp` (`N6XM`) | `.psm` + `.ctl` + `.tbl` | `.spd` (`N64AUDDUMPv1r1`) |
| Game Boy Advance | `gba` | `.xmp` + `.smp` (`GBXM`) | `.psm` + `.m4b` | `.spd` (`GBASNDDUMPv1r1`) |
| Nintendo DS | `ds` | `.xmp` + `.smp` (`NDXM`) | `.psm` + `.sbnk` + `.swar` | `.spd` (`NDSSNDDUMPv1r1`) |

The output extension picks the kind and `--console` the console. Sample
encodings follow the other console outputs: the console's hardware ADPCM by
default, `--adpcm`, `--pcm8` and `--pcm16` where the console has a choice:

| Console | Encodings (first is the default) |
| --- | --- |
| PS1, PS2 | SPU ADPCM |
| Dreamcast | Yamaha ADPCM, PCM8, PCM16 |
| Nintendo 64 | VADPCM, PCM16 |
| Game Boy Advance | PCM8 |
| Nintendo DS | IMA ADPCM, PCM8, PCM16 |

`--n64-rate HZ` gives the Nintendo 64 player's output rate (default 22050).

## What reads them

- PS1: nugget's `xmplayer`, `psmplayer` and `spdplayer` play the PS1 files
  as they are (tested with the players built unchanged and run in the
  converter's PSF core).
- PS2: the PS2 player (an IOP module, planned) plays the PS2 files and the
  PS1 files. A PS2 file that fits the PS1's limits (24 voices, 512 KiB of SPU
  RAM) is written in the PS1 format, so the PS1 players play it too.
- Dreamcast, Nintendo 64, Game Boy Advance, Nintendo DS: players are planned.
  Their descriptions and specifications will be written before they are
  built. Until then, the files are checked by the converter's tests and by a
  reference renderer of the register dumps, not on the consoles' emulators.
- [players.md](players.md) lists SDKs, decompilations and homebrew players
  that can help build the planned players.

## Common rules

- Little-endian, except inside the Nintendo 64's SDK files (`.ctl`, `.tbl`)
  and N64 sample data, which are big-endian as on the console.
- Every file of a set has the output's name with its own extension. Existing
  files are never overwritten.
- Times are in ticks of the file's tick rate, a 16.16 fixed-point rate in Hz
  (65536 = 1 Hz), as in Nugget's formats.
