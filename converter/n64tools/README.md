# N64 Soundbank Tool code

Parts of [jombo23/N64-Tools](https://github.com/jombo23/N64-Tools) by SubDrag
and contributors, at commit e01e984f253ca7887da0ca87cfb8fe7850fe1811
(2026-12-21). N64-Tools is public domain (the Unlicense, `LICENSE`). The
repository is about 470 MB with its binaries, so only what the converter
builds is copied here:

| Folder | From | Built |
| --- | --- | --- |
| `N64SoundLibrary` | `N64SoundListToolUpdated/N64SoundLibrary` | yes, in namespace `n64sound` |
| `N64SoundToolReader` | `N64SoundListToolUpdated/N64SoundToolReader` | yes, `n64sound` |
| `N64MidiLibrary` | `N64MidiTool/N64MidiLibrary` | yes, in namespace `n64midi` |
| `N64MidiToolReader` | `N64MidiTool/N64MidiToolReader` | yes, `n64midi` |
| `N64SoundbankTool/vgmtrans2009` | the same | yes, `n64sound` (the DLS writer) |
| `N64SoundbankTool` | the dialog and MIDI player | no: `make_export.py` copies the dialog's export methods into `n64_export_methods.inc` and the player's release-time table into `n64_ead_release.inc` |
| `config` | `N64SoundbankTool/Release/gameconfig*.ini` | copied next to the executable |

`vendor.py CHECKOUT` refreshes the copies, then run `make_export.py`. The
libraries' dialogs (`KonamiADSRDlg`), resources and project files are left
out. vendor.py changes the copies only in these ways:

- includes get forward slashes and the files' real case;
- `long long` and `__int64` become `INT64`/`UINT64`, and `long int` becomes
  `long` (the same types on Windows; see below);
- `std::sort` becomes `std::stable_sort`, so notes that start together keep
  their order and the MIDI files are the same with every C++ library;
- a few lines in its `patches` list: `typename` where standard C++ needs it,
  a test for old MSVC (`_MSC_VER < 1400`) that other compilers took as true,
  and one of two `toDWORD` functions made `static`.

The converter's own files: `n64_prelude.h` (included first by every wrapper
n64.cmake generates: the system headers, `mfc_compat/` or MFC, message boxes
as warnings), `n64_export.cpp` (the Soundbank Tool's export code driven
without its window), `api/n64_in.h` (the interface the converter uses), and
`mfc_compat/`.

`mfc_compat/` stands in for the parts of MFC the tools use (`CString`,
`AfxExtractSubString`, ...) and is the default on every system. On Windows
the Win32 API is the real one; elsewhere `mfc_compat/posix/` stands in for
it too, and starting external programs (the tools' compressors, used only
when writing) fails. With MSVC, `-DCONV_N64_MFC=ON` builds against
Microsoft's MFC instead (needs Visual Studio's C++ MFC component).

The tools assume Windows' 32-bit `long`. Where `long` has 64 bits (Linux and
macOS), `n64_prelude.h` defines `long` as `int` after every system header, so
only the tools' code sees it.