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

## What to expect

This build uses the libopenmpt engine from OpenMPT 1.32.13.00 with saving enabled.
The public libopenmpt API does not expose the module writers. The CLI shares
OpenMPT's format conversion code and does not require the tracker GUI.

The input loaders include tracker modules, ZIP and gzip containers, WAV, MIDI
and UAX. The converter writes editable modules. It does not render audio.
It does not instantiate plugins, load external samples or instruments from
disk, or assign a MIDI sound bank. Songs relying on these can be silent or
incomplete. In particular, ITP project files may depend on external instruments.

Keep the source file. Warnings describe many potential losses, but successful
conversion does not guarantee identical playback. MOD and S3M convert instruments
to samples and resize patterns to 64 rows, truncating longer patterns. MOD keeps
only 31 samples. Channels above the writer's limit can be dropped.

## Build and test

Use a C++20 compiler, CMake and Ninja. All source dependencies are in this
repository. Run these commands from the repository root. On Windows use a
Visual Studio x64 Native Tools prompt.

```text
cmake -S converter -B bin/conv -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build bin/conv
```

On Linux and macOS run `python3 converter/test.py bin/conv/openmpt-conv`.
On Windows run `python converter/test.py bin/conv/openmpt-conv.exe`.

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
