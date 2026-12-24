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
  The converter refuses to overwrite existing files.
- Use `-c` or `--compatibility` for OpenMPT's IT and XM compatibility writers.
  These omit OpenMPT extensions and impose stricter format limits.
- Use `--` before filenames starting with a dash. Use `--help` for usage.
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

## What to expect

This build uses the libopenmpt engine from OpenMPT 1.32.13.00 with saving enabled.
The public libopenmpt API does not expose the module writers. The CLI shares
OpenMPT's format conversion code and does not require the tracker GUI.

The input loaders include tracker modules, ZIP and gzip containers, WAV, MIDI
and UAX. The converter writes modules and console banks. It does not mix the song down to audio.
It does not instantiate plugins, load external samples or instruments from
disk, or assign a MIDI sound bank. Songs relying on these can be silent or
incomplete. In particular, ITP project files may depend on external instruments.

Keep the source file. Warnings describe many potential losses, but successful
conversion does not guarantee identical playback. MOD and S3M convert instruments
to samples and resize patterns to 64 rows, truncating longer patterns. MOD keeps
only 31 samples. Channels above the writer's limit can be dropped.

## Build and test

The executable incorporates GPL-2.0-or-later code from
[PCSX-Redux](https://github.com/pcsx-redux/pcsx-redux). See the bundled
licenses. The release's `-source.tar.gz` archive includes the pinned dependencies.
GitHub's automatic source ZIP omits submodules. For a Git clone, initialize
only the required submodules from the repository root.

```sh
git submodule update --init converter/pcsx-redux
git -C converter/pcsx-redux submodule update --init third_party/args third_party/fmt
```

The build compiles modconv and the XM conversion library directly. CMake
adapts the SPU limit and widens a MOD byte counter in the build directory.
The PCSX-Redux checkout remains unchanged.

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
