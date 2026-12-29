# Building players for the Nugget formats

The PS1 `.xmp`, `.psm` and `.spd` files already play in nugget's
`xmplayer`, `psmplayer` and `spdplayer`. The PS2, Dreamcast, Nintendo 64,
Game Boy Advance and Nintendo DS players are planned. This page lists SDKs,
decompilations, homebrew players, documents and emulators that can help
build them.

Licences: the open SDKs below (nugget, ps2sdk, KallistiOS, libdragon,
BlocksDS, devkitPro, maxmod) can be built on and shipped. Decompilations and
official SDKs (Sony's, Sega's Katana and Manatee, Nintendo's libultra,
AGB SDK and NitroSDK) contain copyrighted console code. Use them only to see
how a driver works.

## All consoles

- [nugget](https://github.com/pcsx-redux/nugget): the source of `xmplayer`,
  `psmplayer` and `spdplayer`, the players to port.
- [ps1dev/standards](https://github.com/ps1dev/standards): `PSM.md` and
  `SPUDUMP.md`, and [psm.md](psm.md), [spd.md](spd.md) and [xmp.md](xmp.md)
  here for the other consoles' files.
- [libxm](https://github.com/Artefact2/libxm): a portable C XM player, a base
  for `.xmp` players.
- The converter's own PSM player simulation (used for `.spd` output) and
  the tests' register-dump renderer, to compare a new player against.

## PlayStation (already playing)

- [nugget](https://github.com/pcsx-redux/nugget) and
  [pcsx-redux](https://github.com/grumpycoders/pcsx-redux) for testing.

## PlayStation 2

The planned player is an IOP module that plays both the PS2 and the PS1
files.

| Kind | Resource | Use |
| --- | --- | --- |
| SDK | [ps2sdk](https://github.com/ps2dev/ps2sdk) | Open SDK. The IOP modules `libsd` and `sdrdrv` drive the SPU2 voices; `audsrv` streams audio |
| Guide | [ps2build.dev audio](https://ps2build.dev/pt-br/guide/architecture/audio) | How audio works on the IOP and over SIF |
| Reimplementation | [OpenGOAL](https://github.com/open-goal/jak-project) | Jak & Daxter port with a C++ reimplementation of Sony's 989snd sound system |
| Player | [989snd-clef](https://github.com/ahigerd/989snd-clef) | 989snd sequence player built on OpenGOAL's code: voice allocation on the SPU2 |
| Format notes | [VGMTrans discussion #392](https://github.com/vgmtrans/vgmtrans/discussions/392) | PS2 CSL `.sq`, `.hd`, `.bd` compared with PS1 `.seq`, `.vh`, `.vb` |
| Emulator | [PCSX2](https://github.com/PCSX2/pcsx2) | Testing |

## Dreamcast

| Kind | Resource | Use |
| --- | --- | --- |
| SDK | [KallistiOS](https://github.com/KallistiOS/KallistiOS) | Permissive SDK with an AICA ARM sound driver. Custom ARM code needs the `arm-eabi` toolchain |
| Player | [DreamcastAicaSoundDriver](https://github.com/Aurelien34/DreamcastAicaSoundDriver) | Plays S3M on the AICA's ARM without the SH4, close to what `.xmp` needs |
| Port | [oot-dc](https://github.com/jnmartin84/oot-dc) | Ocarina of Time decompilation on the Dreamcast, playing sequences on the AICA's hardware voices: a model for `.psm` |
| Emulation | [Highly Theoretical](https://github.com/kode54/Highly_Theoretical) | AICA emulation, already in this repository |
| Emulator | [Flycast](https://github.com/flyinghead/flycast) | Testing |

## Nintendo 64

| Kind | Resource | Use |
| --- | --- | --- |
| SDK | [libdragon](https://github.com/DragonMinded/libdragon) | Open SDK with an RSP mixer and XM, WAV and YM players (`xm64`, `wav64`, `ym64`) |
| Decompilation | [ultralib](https://github.com/decompals/ultralib) | Matching libultra. Its audio library (synthesizer, ALCSPlayer) is Nintendo's original source |
| Decompilations | [sm64](https://github.com/n64decomp/sm64), [HackerSM64](https://github.com/HackerN64/HackerSM64), [oot](https://github.com/zeldaret/oot), [mm](https://github.com/zeldaret/mm) | Complete N64 sound drivers |
| Tools | [framework64-audio-container](https://github.com/matthewcpp/framework64-audio-container) | SGI's audio tools for making banks and compact sequences |
| Emulator | [ares](https://github.com/ares-emulator/ares) | Testing |

## Game Boy Advance

| Kind | Resource | Use |
| --- | --- | --- |
| SDK | [devkitPro](https://devkitpro.org) (devkitARM, libgba), [libtonc](https://github.com/devkitPro/libtonc), [maxmod](https://github.com/devkitPro/maxmod) | Toolchain, hardware access and a mixer |
| Decompilations | [pokeemerald](https://github.com/pret/pokeemerald), [pokefirered](https://github.com/pret/pokefirered), [pokeruby](https://github.com/pret/pokeruby) | Decompiled MP2k (m4a) engine, which matches `.s` and `.m4b` |
| Player | [agbplay](https://github.com/ipatix/agbplay) | MP2k player for PC |
| Documents | [GBATEK](https://problemkaputt.de/gbatek.htm) | Sound hardware |
| Emulator | [mGBA](https://github.com/mgba-emu/mgba) | Testing |

## Nintendo DS

| Kind | Resource | Use |
| --- | --- | --- |
| SDK | [BlocksDS](https://github.com/blocksds) (libnds, maxmod) or devkitPro libnds | Toolchain, ARM7 sound access and a mixer |
| Player | [SSEQPlayer](https://github.com/DS-Homebrew/SSEQPlayer) | Homebrew SSEQ, SBNK and SWAR player. It can load the `.sbnk` and `.swar` the DS `.psm` uses. The [fincs fork](https://github.com/fincs/SSEQPlayer) points to his later FSS instead |
| Decompilations | [pokeplatinum](https://github.com/pret/pokeplatinum), [pokeheartgold](https://github.com/pret/pokeheartgold), [pokediamond](https://github.com/pret/pokediamond) | Decompiled NitroSDK code. Check how much of the sound driver each has matched |
| Emulation | [in_xsf](https://github.com/CyberBotX/in_xsf) | SSEQ player, already in this repository |
| Documents | [GBATEK](https://problemkaputt.de/gbatek.htm) | DS sound hardware |
| Emulators | [melonDS](https://github.com/melonDS-emu/melonDS), [DeSmuME](https://github.com/TASEmulators/desmume) | Testing |
