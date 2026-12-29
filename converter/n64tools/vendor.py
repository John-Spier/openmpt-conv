"""Copy the parts of jombo23/N64-Tools that the converter builds into this
folder: vendor.py CHECKOUT

N64-Tools is public domain (the Unlicense) and about 470 MB with its
binaries, so only these sources and the game configuration files are kept
here instead of a submodule. Includes are rewritten with forward slashes and
the file names' real case, so the copies also build off Windows; the 64-bit
types get one spelling and sorts are stable (see types), and the few lines in
patches are fixed. Nothing else is changed.
Record the upstream commit in README.md after an update.
"""
import os
import re
import shutil
import sys

src = sys.argv[1]
here = os.path.dirname(os.path.abspath(__file__))
folders = {
    'N64SoundLibrary': 'N64SoundListToolUpdated/N64SoundLibrary',
    'N64SoundToolReader': 'N64SoundListToolUpdated/N64SoundToolReader',
    'N64MidiLibrary': 'N64MidiTool/N64MidiLibrary',
    'N64MidiToolReader': 'N64MidiTool/N64MidiToolReader',
    'N64SoundbankTool': 'N64SoundbankTool',
    'N64SoundbankTool/vgmtrans2009': 'N64SoundbankTool/vgmtrans2009',
}
# Dialogs, resources and the DirectMusic player are not built (the exporter in
# n64_export.cpp takes what it needs from the Soundbank Tool's dialog).
skip = re.compile(r'(KonamiADSRDlg|\.rc$|\.vcproj|\.vcxproj|\.sln|ReadMe\.txt|stdafx\.cpp|resource\.h|Resource\.h)', re.I)
keep_tool = {'N64SoundbankToolDlg.cpp', 'N64SoundbankToolDlg.h', 'MidiPlayer.cpp', 'MidiPlayer.h', 'VGMExports.h', 'stdafx.h', 'targetver.h'}
for dst, rel in folders.items():
    out = os.path.join(here, dst)
    if os.path.isdir(out):
        for name in os.listdir(out):
            if os.path.isfile(os.path.join(out, name)):
                os.remove(os.path.join(out, name))
    os.makedirs(out, exist_ok=True)
    for name in os.listdir(os.path.join(src, rel)):
        path = os.path.join(src, rel, name)
        if not os.path.isfile(path) or not re.search(r'\.(cpp|h)$', name, re.I) or skip.search(name):
            continue
        if dst == 'N64SoundbankTool' and name not in keep_tool:
            continue
        shutil.copyfile(path, os.path.join(out, name))
config = os.path.join(here, 'config')
os.makedirs(config, exist_ok=True)
for name in ('gameconfig.ini', 'gameconfigsound.ini', 'gameconfigmidi.ini'):
    shutil.copyfile(os.path.join(src, 'N64SoundbankTool/Release', name), os.path.join(config, name))
shutil.copyfile(os.path.join(src, 'LICENSE'), os.path.join(here, 'LICENSE'))

# Fix include paths: forward slashes and the real case of the file name.
names = {}
for dst in folders:
    for name in os.listdir(os.path.join(here, dst)):
        names.setdefault(name.lower(), []).append((dst, name))
include = re.compile(r'(#\s*include\s*")([^"]+)(")')
for dst in folders:
    folder = os.path.join(here, dst)
    for name in os.listdir(folder):
        path = os.path.join(folder, name)
        if not os.path.isfile(path):
            continue
        text = open(path, encoding='latin-1', newline='').read()

        def fix(m):
            inc = m.group(2).replace('\\', '/')
            base = os.path.basename(inc)
            prefix = inc[:len(inc) - len(base)]
            target = os.path.normpath(os.path.join(folder, prefix))
            for d, real in names.get(base.lower(), []):
                if os.path.normpath(os.path.join(here, d)) == target:
                    return m.group(1) + prefix + real + m.group(3)
            return m.group(1) + inc + m.group(3)
        new = include.sub(fix, text)
        if new != text:
            open(path, 'w', encoding='latin-1', newline='').write(new)
# The 64-bit types as Windows' INT64 and UINT64, and "long int" as "long":
# the same types on Windows. Off Windows long is 64 bits, and the tools
# assume 32, so n64_prelude.h defines long as int there; these spellings
# would not survive that.
types = [
    (re.compile(r'\bunsigned\s+long\s+long\b'), 'UINT64'),
    (re.compile(r'\blong\s+long\b'), 'INT64'),
    (re.compile(r'\bunsigned\s+__int64\b'), 'UINT64'),
    (re.compile(r'\b__int64\b'), 'INT64'),
    (re.compile(r'\blong\s+int\b'), 'long'),
    # Notes that start together keep their order: std::sort leaves them in
    # an order that differs between C++ libraries, and so did the tracks
    # overlapping notes go to.
    (re.compile(r'\bstd::sort\('), 'std::stable_sort('),
]
for dst in folders:
    folder = os.path.join(here, dst)
    for name in os.listdir(folder):
        path = os.path.join(folder, name)
        if not os.path.isfile(path) or not re.search(r'\.(cpp|h)$', name, re.I):
            continue
        text = open(path, encoding='latin-1', newline='').read()
        new = text
        for pattern, replacement in types:
            new = pattern.sub(replacement, new)
        if new != text:
            open(path, 'w', encoding='latin-1', newline='').write(new)

# Standard C++ that MSVC's permissive mode does not need (typename before
# dependent types), and a test for old MSVC that other compilers fail.
patches = {
    'N64SoundbankTool/vgmtrans2009/helper.h': [
        ('for (list<T*>::iterator', 'for (typename list<T*>::iterator'),
        ('for (hash_map<T1,T2*>::iterator', 'for (typename hash_map<T1,T2*>::iterator'),
        ('for (map<T1,T2*>::iterator', 'for (typename map<T1,T2*>::iterator'),
    ],
    # yay0.cpp and yaz0.cpp both define toDWORD, for unsigned int and unsigned
    # long: one function once long is int.
    'N64SoundLibrary/yaz0.cpp': [('unsigned long toDWORD(unsigned long d)', 'static unsigned long toDWORD(unsigned long d)')],
    'N64MidiLibrary/yaz0.cpp': [('unsigned long toDWORD(unsigned long d)', 'static unsigned long toDWORD(unsigned long d)')],
    # Errors in clang: a member declared with its class's name, and pointers
    # cut to int before subtracting.
    'N64MidiLibrary/MidiParse.h': [('BOOL CMidiParse::hiddenExec (PTSTR pCmdLine, CString currentDirectory, HANDLE out);', 'BOOL hiddenExec (PTSTR pCmdLine, CString currentDirectory, HANDLE out);')],
    'N64SoundLibrary/DecompressClayfighter.cpp': [('return (int)pbVar5 - (int)output;', 'return (int)(pbVar5 - output);')],
    'N64SoundbankTool/vgmtrans2009/DLSFile.cpp': [
        ('#if _MSC_VER < 1400', '#if defined(_MSC_VER) && _MSC_VER < 1400'),
    ],
}
for rel, edits in patches.items():
    path = os.path.join(here, rel)
    text = open(path, encoding='latin-1', newline='').read()
    for old, new in edits:
        if old not in text:
            sys.exit(f'{rel}: patch target not found: {old}')
        text = text.replace(old, new)
    open(path, 'w', encoding='latin-1', newline='').write(text)
print('vendored from', src)
