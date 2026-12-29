"""Exercise OpenMPT's module writers and reload their output."""
from pathlib import Path
import subprocess
import sys
import tempfile
import wave
import zipfile

exe = Path(sys.argv[1]).resolve()
fixtures = Path(__file__).resolve().parents[1] / "test"


def run(*args, expected=0):
    proc = subprocess.run([exe, *args], capture_output=True, timeout=15)
    if proc.returncode != expected:
        raise AssertionError((args, proc.returncode, proc.stderr))


with tempfile.TemporaryDirectory() as folder:
    work = Path(folder)
    run("--help")
    sources = [fixtures / ("test." + ext) for ext in ("mod", "xm", "s3m", "mptm")]
    it = work / "input.it"
    run(sources[1], it)
    sources.append(it)
    wav = work / "input.wav"
    with wave.open(str(wav), "wb") as stream:
        stream.setparams((1, 1, 8000, 0, "NONE", "NONE"))
        stream.writeframes(bytes(range(256)) * 32)
    sources.append(wav)
    midi = work / "notes.mid"
    midi.write_bytes(bytes.fromhex(
        "4d546864 00000006 0000 0001 0060 4d54726b 0000000c "
        "00903c60 60803c00 00ff2f00"))
    sources.append(midi)
    archive = work / "archive.zip"
    with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as z:
        z.write(sources[0], "test.mod")
    sources.append(archive)

    for source in sources:
        for ext in ("mod", "xm", "s3m", "it", "mptm"):
            dest = work / f"converted ü {source.name}.{ext.upper()}"
            run(source, dest)
            data = dest.read_bytes()
            offset, signature = {
                "xm": (0, b"Extended Module: "), "it": (0, b"IMPM"),
                "mptm": (0, b"IMPM"), "s3m": (44, b"SCRM"), "mod": (1080, None),
            }[ext]
            assert len(data) > offset + 4
            if signature:
                assert data.startswith(signature, offset)
            else:
                magic = data[offset:offset + 4]
                assert magic in (b"M.K.", b"M!K!") or magic.endswith((b"CHN", b"CH"))
                if source == midi:
                    assert magic == b"1CHN"
                    assert any(data[1084:1084 + 64 * 4])
            if ext in ("it", "mptm"):
                version = int.from_bytes(data[40:42], "little")
                assert (0x0888 <= version < 0x1000) == (ext == "mptm")
            run(dest, work / (dest.name + ".it"))
            if ext in ("it", "xm"):
                compat = work / ("compat" + dest.name)
                run("-c" if ext == "it" else "--compatibility", source, compat)
                assert compat.read_bytes() != data
                run(compat, work / (compat.name + ".it"))

    before = it.read_bytes()
    run(it, it, expected=1)
    run(sources[0], it, expected=1)
    assert it.read_bytes() == before
    run("--bad", expected=2)
    run(it, work / "bad.ext", expected=2)
    run("-c", it, work / "bad.mod", expected=2)
    bad = work / "bad.input"
    bad.write_bytes(b"invalid")
    run(bad, work / "bad.it", expected=1)
    assert not (work / "bad.it").exists()
    if sys.platform == "win32":
        # A crash ends the process with exit code 3, without Windows Error
        # Reporting holding it.
        import os
        for kind in ("segv", "abort", "stack", "terminate"):
            env = dict(os.environ, CONV_CRASH_TEST=kind)
            proc = subprocess.run([exe, it, work / "crash.it"], capture_output=True, timeout=15, env=env)
            assert proc.returncode == 3 and b"crashed" in proc.stderr, (kind, proc.returncode, proc.stderr)
print("Converter tests passed.")
