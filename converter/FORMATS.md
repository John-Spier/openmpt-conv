# What converts to what

Every input becomes one of three intermediate songs, and every output can be
written from each of them. So almost every input converts to almost every
output. The exceptions are listed in [Restrictions](#restrictions). Details
of each format are in [README.md](README.md).

| Intermediate | Made from |
| --- | --- |
| Tracker song (OpenMPT) | Tracker modules |
| MIDI and a sound bank | MIDI files, VGMTrans results, N64 ROMs |
| Chip song (Furnace or a voice recording) | Furnace-family modules, register logs, emulated rips |

## Inputs

The input is detected by content, not by extension.

| Group | Formats | Read by |
| --- | --- | --- |
| Tracker modules | `mptm`, `mod` (ProTracker, ChipTracker, TCB Tracker), `s3m`, `xm`, `it`, `667`, `669`, `amf` (ASYLUM, DSMI), `ams` (Extreme's Tracker, Velvet Studio), `c67`, `cba`, `dbm`, `digi`, `dmf` (X-Tracker, DSMI Compact), `dsm` (DSIK, Dynamic Studio), `dsym`, `dtm`, `etx`, `far`, `fc`, `fc13`, `fc14`, `smod`, `fmt`, `fst`, `ftm` (Face The Music), `imf`, `ims`, `ice`, `itp`, `j2b`, `m15`, `mdl`, `med`, `mms`, `mt2`, `mtm`, `mus` (Karl Morton), `nst`, `okt`, `plm`, `psm` (Epic MASI), `pt36`, `ptm`, `puma`, `rtm`, `sfx`, `sfx2`, `st26`, `stk`, `stm`, `stx`, `stp`, `symmod`, `tcb`, `gmc`, `gtk`, `gt2`, `ult`, `unic`, `wow`, `xmf`, `gdm`, `mo3`, `oxm`; compressed `mdz`, `mdr`, `s3z`, `xmz`, `itz`, `mptmz`; ZIP and gzip containers, WAV, UAX | libopenmpt 1.32 |
| MIDI | `mid`, `rmi`, `smf`, with a DLS, SF2 or SF3 bank (`--soundfont`, the RMI's bank, or a bank with the same name next to the file) | libopenmpt |
| Furnace family | Furnace `fur`, DefleMask `dmf`, FamiTracker `ftm` and `dnm`, TFM Music Maker `tfm` | Furnace |
| Register logs | `vgm`, `vgz`, `gym` | the converter's chip decoders |
| 8-bit rips | `nsf`, `nsfe`, `gbs`, `hes`, `kss`, `nsd`, `sgc`, `zxay` (recorded as VGM) | nsf2vgm (NEZplug++) |
| SNES and Atari | `spc`; `sap` (recorded as VGM) | game-music-emu |
| C64 | `sid` (PSID, RSID) | libsidplayfp |
| PlayStation | `psf`, `minipsf`, `psf2`, `minipsf2` | PSF SPU Player's core |
| Saturn and Dreamcast | `ssf`, `minissf`, `dsf`, `minidsf` | Highly Theoretical |
| Nintendo DS | `2sf`, `mini2sf`, `ncsf`, `minincsf` | in_xsf (DeSmuME, SSEQ player) |
| Game Boy Advance | `gsf`, `minigsf` | in_xsf (VBA-M) |
| Nintendo 64 rips | `usf`, `miniusf` (two long samples, left and right) | lazyusf2 |
| Sequenced rips | Sequences in PSF, PSF2, SSF, GSF, SNSF, 2SF, NCSF and SPC rips, RSN archives, MAME ROM set zips (CPS1/2/3, Konami), PS2 `sq` with `hd` and `bd`, raw data. They become MIDI and an SF2 or DLS bank (`--emulate` plays the rip instead) | VGMTrans |
| Nintendo 64 ROMs | `z64`, `v64`, `n64`. A song becomes MIDI and a DLS bank | N64 Soundbank Tool code |

## Outputs

The output extension picks the writer.

| Group | Extension | Files written |
| --- | --- | --- |
| Tracker modules | `.mod`, `.s3m`, `.xm`, `.it`, `.mptm` | the module (`-c` gives OpenMPT's compatibility IT and XM) |
| PlayStation modules | `.hit` | HITMOD (`--split`: and `.smp`) |
| | `.xm` with `--psx page` or `--psx packed` | XM2PSX track and `.xmh`/`.xmb`, `.vab` or `.vag` files (`--bank`) |
| MIDI | `.mid` | `.mid` and `.sf2` (`--midi-bank dls`: `.dls`) |
| Console sequences | `.seq` | PS1 libsnd `.seq` and `.vab` (`--split`: `.vh` and `.vb`) |
| | `.sq` | PS2 CSL `.sq`, `.hd`, `.bd` |
| | `.ton` | Saturn SGL `.ton`, `.seq`, `.map` |
| | `.s` | GBA MP2k (m4a) assembler file |
| | `.sdat` | Nintendo DS Nitro Composer SDAT |
| | `.mlt` | Dreamcast Manatee `.mlt`, `.msb`, `.mpb` |
| | `.txt` | SNES AddMusicK MML and a folder of `.brr` |
| | `.ctl` | N64 SDK `.ctl`, `.tbl`, `.sbk` (ALCSPlayer) |
| Nugget formats (`--console ps1`, `ps2`, `dc`, `n64`, `gba`, `ds`) | `.xmp` | module and `.smp` |
| | `.psm` | event stream and the console's bank: `.vab` (PS1, PS2), `.mpb` (DC), `.ctl` and `.tbl` (N64), `.m4b` (GBA), `.sbnk` and `.swar` (DS) |
| | `.spd` | register dump |
| Sound chips (Furnace) | `.vgm` | VGM 1.71 |
| | `.fur`, `.dmf` | Furnace or DefleMask module |
| | `.s98` | S98 register log |
| | `.bin` | Furnace command stream |
| | `.zsm` | Commander X16 ZSM |
| | `.sap` | Atari SAP-R |
| | `.asm` | Atari 2600 TIunA |
| | `.tone` | iPod alarm tone |
| | `--preview FILE.wav` with any chip output | a WAV render of the result |

## Matrix

Yes means the conversion works. A number refers to a note under
[Restrictions](#restrictions).

| Input | Tracker, `.hit`, XM2PSX | `.mid` | Console sequences | Nugget `.xmp` `.psm` `.spd` | `.vgm` `.fur` `.s98` `.bin` | `.dmf` | `.zsm` | `.sap` | `.asm` | `.tone` |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Tracker modules | yes | yes | yes | yes | yes | 2 | 3 | no | no | no |
| MIDI | 1 | 1 | 1 | 1 | 1 | 1, 2 | 1, 3 | no | no | no |
| Furnace family | yes | yes | yes | yes | yes | 2 | 3 | 4 | 5 | 6 |
| VGM, VGZ, GYM | yes | yes | yes | yes | yes | 2 | 3 | 4 | no | no |
| 8-bit rips | yes | yes | yes | yes | yes | 2 | 3 | no | no | no |
| SPC, SID | yes | yes | yes | yes | yes | 2 | 3 | no | no | no |
| SAP | yes | yes | yes | yes | yes | 2 | 3 | 4 | no | no |
| PSF, PSF2 | yes | yes | yes | 7 | yes | 2 | 3 | no | no | no |
| SSF, DSF, 2SF, NCSF | yes | yes | yes | yes | yes | 2 | 3 | no | no | no |
| GSF, USF | 8 | 8 | 8 | 8 | 8 | 2, 8 | 3, 8 | no | no | no |
| VGMTrans results | yes | yes | yes | yes | yes | 2 | 3 | no | no | no |
| N64 ROMs | yes | yes | yes | yes | yes | 2 | 3 | no | no | no |

## Restrictions

1. MIDI input needs a DLS or SoundFont bank for its instruments.
2. `.dmf` takes only chips that DefleMask supports and at most four effect
   columns per channel.
3. `.zsm` needs a YM2151 (`--chips ym2151`) or a VERA. Only Furnace-family
   input can have a VERA.
4. `.sap` needs exactly one POKEY and no other chip. This comes from a
   Furnace-family song, a VGM or a SAP file with one POKEY.
5. `.asm` needs an Atari 2600 TIA, which only Furnace-family input has.
6. `.tone` needs a PC speaker, which only Furnace-family input has.
7. A PS1 PSF to `.spd` records the game's own SPU writes. All other input to
   `.spd` is written as a `.psm` sequence first and played by a simulation of
   the console's PSM player.
8. The GBA's Direct Sound and all USF audio are software mixes. They convert
   as long recorded samples, not as notes. GSF songs that VGMTrans reads
   (most use MP2k) become notes and instruments instead.

Other rules:

- `--opl` works only with chip input (Furnace family, register logs, rips) and
  S3M, MPTM or sound chip output.
- `-c` (`--compatibility`) applies only to `.it` and `.xm` output.
- `.mod` and `.s3m` turn instruments into samples and cut patterns to 64 rows.
  `.mod` keeps 31 samples. Channels above a format's limit are dropped with a
  warning.
- Console banks must fit the console's sound RAM where it has a fixed amount
  (PS1, PS2, Saturn, SNES, and chip sample memory for `.vgm`). `--fit` lowers
  sample rates until they fit. Otherwise a bank that does not fit is an error.
- Sample encodings by console: PS1 and PS2 SPU ADPCM; Saturn PCM16 or `--pcm8`;
  Dreamcast Yamaha ADPCM, `--pcm8` or `--pcm16`; N64 VADPCM or `--pcm16`; GBA
  8-bit PCM; DS IMA ADPCM, `--pcm8` or `--pcm16`; SNES BRR.
