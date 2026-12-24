"""Binary layout and sample tests. Optional second argument is the dsb_example folder."""
from pathlib import Path
import math
import struct
import subprocess
import sys
import tempfile
import wave

exe = Path(sys.argv[1]).resolve()
fixtures = Path(__file__).resolve().parents[1] / "test"


def run(*args, expected=0):
    r = subprocess.run([exe, *args], capture_output=True, timeout=45)
    assert r.returncode == expected, (args, r.returncode, r.stderr, r.stdout[-400:])
    return r.stderr


def u16(data, offset):
    return struct.unpack_from("<H", data, offset)[0]


def u32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def decode(data):
    """Independent SPU decoder, returning only the loop body."""
    coefs = [(0, 0), (60, 0), (115, -52), (98, -55), (122, -60)]
    pcm = [0, 0]
    start = None
    for pos in range(0, len(data), 16):
        control, flags = data[pos:pos + 2]
        if flags & 4:
            start = len(pcm)
        a, b = coefs[control >> 4]
        for pair in data[pos + 2:pos + 16]:
            for nibble in (pair & 15, pair >> 4):
                delta = (((nibble ^ 8) - 8) << 12) >> (control & 15)
                value = delta + ((a * pcm[-1] + b * pcm[-2] + 32) >> 6)
                pcm.append(max(-32768, min(32767, value)))
        if flags & 1:
            assert start is not None and flags & 2
            return pcm[start:]
    raise AssertionError("No loop end")


def page_check(work, source, index, original, label):
    """Compare decoded forward and reverse phases against the XM waveform."""
    for expand in (True, False):
        track = work / f"{label}-{expand}.xm"
        flags = [] if expand else ["--no-ping-pong"]
        run("--psx", "page", "--bank", "all", *flags, source, track)
        sizes = struct.unpack("<256H", track.with_suffix(".xmh").read_bytes())
        body = track.with_suffix(".xmb").read_bytes()
        assert sizes[0] == 0 and 8 * sum(sizes) == len(body)
        vab = track.with_suffix(".vab").read_bytes()
        assert vab[:4] == b"pBAV" and u32(vab, 12) == len(vab) - 512
        assert vab[2592:] == track.with_suffix(".xmh").read_bytes() + body
        vag = (work / f"{track.stem}_{index}_0.vag").read_bytes()
        assert vag[:4] == b"VAGp" and int.from_bytes(vag[12:16], "big") == len(vag) - 48
        pos = 8 * sum(sizes[:index + 1])
        assert vag[48:] == body[pos:pos + 8 * sizes[index + 1]]
        decoded = decode(vag[48:])
        period = original + original[::-1] if expand else original
        assert abs(len(decoded) - len(period)) <= 27
        expected = (period * (1 + len(decoded) // len(period)))[:len(decoded)]
        if label == "tiny":  # The loop flag covers the one-frame attack too.
            expected = [18 * 256] + expected[:-1]
        error = sum((a-b)**2 for a, b in zip(expected, decoded))
        power = sum(a*a for a in expected)
        assert power and math.sqrt(error/power) < 0.25, (label, expand, error, power)
        if label == "dsb":
            assert track.read_bytes() == (source.parent / "track.xm").read_bytes()
            if not expand:
                assert track.with_suffix(".xmh").read_bytes() == (source.parent / "default.xmh").read_bytes()
                assert len(body) == 98912
                assert vab[:3104] == (source.parent / "xm.vab").read_bytes()[:3104]


def run_tests(work):
    # The repository fixture has an 8-bit ping-pong loop at frame 1, length 7.
    xm = fixtures / "test.xm"
    page_check(work, xm, 0, [18*256]*5 + [0]*2, "tiny")
    s3m = fixtures / "test.s3m"
    for source in (fixtures / "test.mod", xm, s3m, fixtures / "test.mptm"):
        for kind, ext in (("hit", "hit"), ("nugget", "xmp"), ("page", "xm"), ("packed", "xm")):
            path = work / f"{source.stem}-{source.suffix[1:]}-{kind}.{ext}"
            args = ["--psx", kind, "--stretch", "all", "--fit", "--reverb", "0x8000"]
            if kind == "hit":
                args += ["--split"]
            log = run(*args, source, path)
            data = path.read_bytes()
            bank = path.with_suffix(".smp" if kind in ("hit", "nugget") else ".xmb")
            size = bank.stat().st_size
            assert f"SPU samples: {size} / 487408".encode() in log
            if source == s3m:
                assert b"OPL sample 4" in log
            if kind == "hit":
                assert data[1080:1083] == b"HIT" or data[1080:1082] == b"HM"
                assert sum(struct.unpack_from(">H", data, 42+30*i)[0] for i in range(31)) == size
            elif kind == "nugget":
                assert data[:4] == b"PSXM" and u32(data, 24) == size
            else:
                assert u16(data, 58) == (0x104 if kind == "page" else 0xddba)
                assert sum(struct.unpack("<256H", path.with_suffix(".xmh").read_bytes())) * 8 == size

    # Force real reduction and verify that failing before publication leaves no files.
    for kind, ext in (("hit", "hit"), ("nugget", "xmp"), ("page", "xm"), ("packed", "xm")):
        dest = work / f"fit-{kind}.{ext}"
        bank = dest.with_suffix(".smp" if kind in ("hit", "nugget") else ".xmb")
        opts = ["--psx", kind, "--stretch", "1,4", "--reverb", str(520176 - 3200)]
        if kind == "hit":
            opts += ["--split"]
        run(*opts, s3m, dest, expected=1)
        assert not dest.exists() and not bank.exists()
        skip = [exe, "--only-if-shrunk", "--psx", kind, s3m, dest]
        result = subprocess.run(skip, capture_output=True, timeout=45)
        assert (result.returncode, result.stdout, result.stderr) == (0, b"", b""), result
        assert not list(work.glob(dest.stem + ".*"))
        run(*opts, "--only-if-shrunk", s3m, dest)
        before = dest.read_bytes(), bank.read_bytes()
        assert not run(*skip[1:])
        assert before == (dest.read_bytes(), bank.read_bytes())
        assert 0 < bank.stat().st_size <= 3200

    for ext in ("s3m", "mptm", "it", "xm", "mod"):
        dest = work / f"opl.{ext}"
        log = run(s3m, dest)
        assert (b"OPL sample 4" in log) == (ext not in ("s3m", "mptm"))
        data = dest.read_bytes()
        if ext == "s3m":
            header = 16 * u16(data, 96 + u16(data, 32) + 6)
            assert data[header] == 2 and data[header+76:header+80] == b"SCRI"
        if ext == "it":
            header = u32(data, 192 + u16(data, 32) + u16(data, 34)*4 + 12)
            assert data[header:header+4] == b"IMPS" and u32(data, header+48) > 8000
            assert data[header+18] & 32  # sustain loop
        if ext == "mod":
            assert int.from_bytes(data[132:134], "big") > 3000
        if ext == "mptm":
            assert b"OPL sample 4" in run(dest, work / "roundtrip.it")

    empty = bytearray(s3m.read_bytes())
    empty[96:96 + u16(empty, 32)] = bytes([255]) * u16(empty, 32)
    bank_file = work / "no-orders.s3m"
    bank_file.write_bytes(empty)
    for ext in ("hit", "xmp"):
        assert b"silent pattern" in run(bank_file, work / ("no-orders." + ext))

    # Converting the MOD word count to bytes must not wrap at 65536.
    long_sample = work / "long.wav"
    with wave.open(str(long_sample), "wb") as wav:
        wav.setparams((1, 1, 8363, 0, "NONE", "NONE"))
        wav.writeframes(bytes(range(256)) * 300)
    run("--split", long_sample, work / "long.hit")
    assert (work / "long.smp").stat().st_size > 40000
    run(long_sample, work / "combined.hit")
    assert (work / "combined.hit").read_bytes() == (work / "long.hit").read_bytes() + (work / "long.smp").read_bytes()

    locked = work / "locked.smp"
    locked.write_bytes(b"keep")
    run(xm, locked.with_suffix(".xmp"), expected=1)
    assert locked.read_bytes() == b"keep" and not locked.with_suffix(".xmp").exists()
    run("--only-if-shrunk", xm, work / "bad.xm", expected=2)
    run("--reverb", "520176", xm, work / "bad.hit", expected=2)
    run("--no-ping-pong", xm, work / "bad.xmp", expected=2)
    run("--stretch", "0", xm, work / "bad.hit", expected=1)
    if len(sys.argv) > 2:
        ref = Path(sys.argv[2])
        for title in ("africa", "afloblue", "confusion", "CYT_DORA", "ff3_24", "h-s-remx", "ISLAM2", "JAZZTECH", "JimthePriest"):
            folder = ref.parents[1] / title
            if not folder.is_dir():
                continue
            for kind, name in (("page", "unpacked"), ("packed", "packed")):
                track = work / f"{title}-{name}.xm"
                run("--psx", kind, "--bank", "vab", folder.with_suffix(".xm"), track)
                assert track.read_bytes() == (folder / (name + ".xm")).read_bytes()
                bank = track.with_suffix(".vab").read_bytes()
                manual = (folder / "xm.vab").read_bytes()
                assert bank[:3104] == manual[:3104] and len(bank) == len(manual)
                assert bank[3105::16] == manual[3105::16]
            forward = folder / "xm-nopingpong.vab"
            if forward.exists():
                track = work / f"{title}-forward.xm"
                run("--psx", "page", "--bank", "vab", "--no-ping-pong", folder.with_suffix(".xm"), track)
                bank = track.with_suffix(".vab").read_bytes()
                manual = forward.read_bytes()
                assert bank[:3104] == manual[:3104] and bank[3105::16] == manual[3105::16]
        odd = ref.parents[1] / "JimthePriest.XM"
        if odd.is_file():
            for kind in ("page", "packed"):
                run("--psx", kind, odd, work / f"odd-{kind}.xm")
        source = ref / "deep sea brawl.XM"
        data = source.read_bytes()
        # The final instrument has 39780 delta-coded 16-bit frames and loop type 3.
        assert data[-79560-26] == 0x13
        pcm = []
        acc = 0
        for delta, in struct.iter_unpack("<h", data[-79560:]):
            acc = (acc + delta + 32768) % 65536 - 32768
            pcm.append(acc)
        page_check(work, source, 14, pcm, "dsb")
        packed = work / "packed.xm"
        run("--psx", "packed", source, packed)
        assert packed.read_bytes() == (ref / "packed_track.xm").read_bytes()


with tempfile.TemporaryDirectory() as folder:
    run_tests(Path(folder))
print("PSX and OPL tests passed.")
