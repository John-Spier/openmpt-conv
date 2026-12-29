"""Binary layout and sample tests. Optional second argument is the dsb_example folder."""
from pathlib import Path
import math
import struct
import subprocess
import sys
import tempfile
import wave
import zlib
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

    # PS1 libsnd SEQ and VAB from a tracker song (through BuildMidi).
    mod = fixtures / "test.mod"
    seq = work / "song.seq"
    run(mod, seq)
    data, vab = seq.read_bytes(), seq.with_suffix(".vab").read_bytes()
    assert data[:4] == b"pQES" and data[4:8] == b"\0\0\0\1" and b"\xff\x2f\x00" in data
    assert vab[:4] == b"pBAV" and u32(vab, 4) == 7 and u32(vab, 12) == len(vab)
    programs, tones, vags = u16(vab, 0x12), u16(vab, 0x14), u16(vab, 0x16)
    assert programs and tones >= programs and 0 < vags <= 254
    table = 0x20 + 16 * 128 + 32 * 16 * programs
    sizes = [u16(vab, table + 2 * i) * 8 for i in range(256)]
    assert sizes[0] == 0 and sum(sizes) == len(vab) - table - 512
    first = vab[table + 512:table + 512 + sizes[1]]
    assert any(decode(first)) or any(first[16:])
    split = work / "split.seq"
    run("--split", mod, split)
    assert split.read_bytes() == data
    assert split.with_suffix(".vh").read_bytes() + split.with_suffix(".vb").read_bytes() == vab
    # VGMTrans reads the pair back (SEQ and VAB in one file).
    both = work / "both.bin"
    both.write_bytes(data + vab)
    run(both, work / "both.mid")
    assert (work / "both.mid").read_bytes()[:4] == b"MThd"
    # A MIDI file needs its bank for console sequences.
    notes = work / "notes.mid"
    notes.write_bytes(bytes.fromhex("4d546864000000060000000100604d54726b0000000c00903c6060803c0000ff2f00"))
    run(notes, work / "notes.seq", expected=2)
    run("--reverb", "0x7EF00", mod, work / "tight.seq", expected=1)
    assert not (work / "tight.seq").exists()
    run("--adpcm", mod, work / "enc.seq", expected=2)
    assert not (work / "enc.seq").exists()

    # Nintendo DS SDAT: one SSEQ, SBNK and SWAR; IMA ADPCM waves by default.
    def sdat_files(path):
        data = path.read_bytes()
        assert data[:4] == b"SDAT" and u32(data, 8) == len(data) and u16(data, 0x0E) == 4
        fat = u32(data, 0x20)
        assert data[fat:fat + 4] == b"FAT " and u32(data, fat + 8) == 3
        files = [data[u32(data, fat + 12 + 16 * i):u32(data, fat + 12 + 16 * i) + u32(data, fat + 16 + 16 * i)] for i in range(3)]
        for f, kind in zip(files, (b"SSEQ", b"SBNK", b"SWAR")):
            assert f[:4] == kind and u32(f, 8) == len(f)
        return files

    def wave_types(swar):
        count = u32(swar, 0x38)
        assert count > 0
        return {swar[u32(swar, 0x3C + 4 * i)] for i in range(count)}

    sdat = work / "song.sdat"
    run(mod, sdat)
    sseq, sbnk, swar = sdat_files(sdat)
    assert u32(sseq, 0x18) == 0x1C and sseq[0x1C] in (0xFE, 0xC7)  # opens the tracks, or one track
    assert u32(sbnk, 0x38) > 0 and wave_types(swar) == {2}
    for flag, kind in (("--pcm8", 0), ("--pcm16", 1), ("--adpcm", 2)):
        out = work / f"song{flag[2:]}.sdat"
        run(flag, mod, out)
        assert wave_types(sdat_files(out)[2]) == {kind}
    run("--split", mod, work / "split.sdat", expected=2)
    run("--pcm8", "--pcm16", mod, work / "two.sdat", expected=2)
    assert not (work / "split.sdat").exists() and not (work / "two.sdat").exists()
    # VGMTrans reads it back, and the NCSF player plays it (an NCSF holds the SDAT).
    run(sdat, work / "sdat.mid")
    assert (work / "sdat.mid").read_bytes()[:4] == b"MThd"
    program = zlib.compress(sdat.read_bytes(), 9)
    reserved = struct.pack("<I", 0)
    ncsf = work / "song.ncsf"
    ncsf.write_bytes(b"PSF\x25" + struct.pack("<III", len(reserved), len(program), zlib.crc32(program)) + reserved + program
                     + b"[TAG]length=0:05\nfade=0\n")
    run("--emulate", ncsf, work / "ncsf.it")
    assert (work / "ncsf.it").read_bytes()[:4] == b"IMPM"
    run(notes, work / "notes.sdat", expected=2)

    # PS2 CSL: SQ, HD and BD as Sony's tools write them.
    sq = work / "song.sq"
    run(mod, sq)
    data, hd, bd = sq.read_bytes(), sq.with_suffix(".hd").read_bytes(), sq.with_suffix(".bd").read_bytes()
    assert data[:8] == b"IECSsreV" and data[16:24] == b"IECSuqeS" and data[0x30:0x38] == b"IECSidiM" and u32(data, 0x1C) == len(data)
    assert hd[16:24] == b"IECSdaeH" and hd[0x50:0x58] == b"IECSigaV" and u32(hd, 0x1C) == len(hd) and u32(hd, 0x20) == len(bd)
    assert bd[:16] == bytes(16) and len(bd) % 16 == 0
    for at, kind in ((u32(hd, 0x24), b"IECSgorP"), (u32(hd, 0x28), b"IECStesS"), (u32(hd, 0x2C), b"IECSlpmS")):
        assert hd[at:at + 8] == kind
    # Every message of the sequence parses with Sony's rules (a data byte
    # with bit 7 drops the next delta; single-byte messages keep their status).
    block = 0x30 + u32(data, 0x30 + 16)
    pos, status, skip, ended = block + u32(data, block), 0, False, False
    while pos < len(data) and not ended:
        if not skip:
            while data[pos] & 0x80:
                pos += 1
            pos += 1
        if data[pos] & 0x80:
            status = data[pos]
            pos += 1
        assert status >> 4 in (0x8, 0x9, 0xB, 0xC, 0xE, 0xF), (hex(status), pos)
        if status == 0xFF:
            ended = data[pos] == 0x2F
            pos += 2 + data[pos + 1]
            skip = False
            continue
        size = 1 if status >> 4 in (0x8, 0xC) else 2
        skip = bool(data[pos + size - 1] & 0x80)
        pos += size
    assert ended
    run(sq, work / "sq.mid")
    assert (work / "sq.mid").read_bytes()[:4] == b"MThd"
    run("--split", mod, work / "split.sq", expected=2)
    run("--pcm16", mod, work / "enc.sq", expected=2)
    (work / "taken.bd").write_bytes(b"x")
    run(mod, work / "taken.sq", expected=1)
    assert not (work / "taken.sq").exists() and (work / "taken.bd").read_bytes() == b"x"

    # Sega Saturn: TON, SEQ and MAP for the SGL driver (big-endian).
    def be16(data, offset):
        return struct.unpack_from(">H", data, offset)[0]

    ton_path = work / "sat.ton"  # song.seq is the PS1 test's
    run(mod, ton_path)
    ton, seq, amap = ton_path.read_bytes(), ton_path.with_suffix(".seq").read_bytes(), ton_path.with_suffix(".map").read_bytes()
    mixer, vl, peg, plfo = (be16(ton, 2 * i) for i in range(4))
    assert vl == mixer + 0x12 and peg == vl + 10 and plfo == peg + 10
    voices = (mixer - 8) // 2
    assert voices > 0 and be16(ton, 8) == plfo + 4
    layer = be16(ton, 8) + 4
    assert ton[layer] <= ton[layer + 1] and not ton[layer + 3] & 0x10  # a key range, 16-bit PCM
    sa = (ton[layer + 3] & 0xF) << 16 | be16(ton, layer + 4)
    assert sa < len(ton) and be16(ton, layer + 8) > be16(ton, layer + 6)
    assert be16(seq, 0) == 1 and struct.unpack_from(">I", seq, 2)[0] == 6
    resolution, tempos, data_at, loop_at = struct.unpack_from(">HHHH", seq, 6)
    assert 24 <= resolution <= 960 and data_at == 8 + 8 * tempos and 8 <= loop_at < data_at
    assert seq[6 + data_at:6 + data_at + 4] == b"\xb0\x20\x01\x00" and seq[-1] == 0x83
    assert len(amap) == 7 * 8 and amap[-8:] == b"\xff" * 8 and amap[32] == 0x11 and amap[40] == 0x01
    assert int.from_bytes(amap[45:48], "big") == len(ton) and int.from_bytes(amap[37:40], "big") == len(seq)
    run("--pcm8", mod, work / "sat8.ton")
    ton8 = (work / "sat8.ton").read_bytes()
    assert ton8[be16(ton8, 8) + 4 + 3] & 0x10 and len(ton8) < len(ton)
    run("--adpcm", mod, work / "enc.ton", expected=2)
    run("--split", mod, work / "split.ton", expected=2)
    run(notes, work / "notes.ton", expected=2)
    assert not (work / "enc.ton").exists() and not (work / "split.ton").exists()

    # GBA MP2k: one assembler file; a small assembler checks the data.
    import re

    def assemble(text):
        lines, labels = [], {}
        for raw in text.splitlines():
            line = raw.split("@", 1)[0].strip()
            if line:
                lines.append(line)

        def run_pass(final):
            data = bytearray()
            for line in lines:
                if line.endswith(":"):
                    labels[line[:-1]] = len(data)
                    continue
                op, _, arg = line.partition("\t") if "\t" in line else line.partition(" ")
                arg = arg.strip()
                if op == ".byte":
                    data += bytes(int(x, 0) & 0xFF for x in arg.split(","))
                elif op == ".word":
                    for x in arg.split(","):
                        x = x.strip()
                        if re.match(r"^[A-Za-z_]", x):
                            assert not final or x in labels, x
                            data += struct.pack("<I", 0x08000000 + labels.get(x, 0))
                        else:
                            data += struct.pack("<I", int(x, 0) & 0xFFFFFFFF)
                elif op == ".align":
                    while len(data) % (1 << int(arg)):
                        data.append(0)
                else:
                    assert op in (".section", ".global", ".end", ".fill") or line.startswith(".section"), line
                    if op == ".fill":
                        count, size, value = (int(x, 0) for x in arg.split(","))
                        data += bytes([value]) * (count * size)
            return data
        run_pass(False)
        return run_pass(True), labels

    gba = work / "gba_song.s"
    run(mod, gba)
    blob, labels = assemble(gba.read_text())
    head = labels["gba_song"]
    tracks = blob[head]
    assert 1 <= tracks <= 16 and blob[head + 1] == 0
    grp = struct.unpack_from("<I", blob, head + 4)[0] - 0x08000000
    assert grp == labels["gba_song_grp"]
    for t in range(tracks):
        start = struct.unpack_from("<I", blob, head + 8 + 4 * t)[0] - 0x08000000
        assert start == labels[f"gba_song_{t + 1}"] and blob[start] == 0xBC  # KEYSH first
    assert blob[labels["gba_song_1"]:head].count(0xB1) >= 1  # FINE
    voice = blob[grp:grp + 12]
    assert voice[0] in (0x00, 0x40, 0x80)
    if voice[0] == 0x00:
        wave_at = struct.unpack_from("<I", voice, 4)[0] - 0x08000000
        kind, flags, freq, loop_start, length = struct.unpack_from("<HHIII", blob, wave_at)
        assert kind == 0 and flags in (0, 0x4000) and freq > 0 and length > 0 and wave_at + 16 + length < len(blob)
    run("--pcm8", mod, work / "enc.s", expected=2)
    run("--fit", mod, work / "fit.s", expected=2)
    run(notes, work / "notes.s", expected=2)

    # Dreamcast Manatee: an MLT holding the MSB and MPB, which are written too.
    def mlt_set(name, *flags):
        path = work / f"{name}.mlt"
        run(*flags, mod, path)
        return path.read_bytes(), path.with_suffix(".msb").read_bytes(), path.with_suffix(".mpb").read_bytes()

    def first_split(mpb):
        programs, count = u32(mpb, 0x10), u32(mpb, 0x14)
        assert 0 < count <= 128
        for p in range(count):
            layer = u32(mpb, u32(mpb, programs + 4 * p))
            if layer:
                assert 0 < u32(mpb, layer) <= 127
                return u32(mpb, layer + 4)
        raise AssertionError("no program has a layer")

    mlt, msb, mpb = mlt_set("dc")
    assert mlt[:4] == b"SMLT" and u32(mlt, 4) == 1 and u32(mlt, 8) == 2
    units = []
    for i in range(2):
        unit = 0x20 + 32 * i
        kind, aica, reserved, at, size = mlt[unit:unit + 4], u32(mlt, unit + 8), u32(mlt, unit + 12), u32(mlt, unit + 16), u32(mlt, unit + 20)
        assert aica % 32 == 0 and reserved == (size + 31) & ~31
        units.append((kind, aica, mlt[at:at + size]))
    assert [(k, a) for k, a, _ in units] == [(b"SMSB", 0x18000), (b"SMPB", 0x18000 + len(msb))]
    assert units[0][2] == msb and units[1][2] == mpb
    assert msb[:4] == b"SMSB" and u32(msb, 4) == 1 and u32(msb, 12) == 1 and msb[u32(msb, 8) - 4:u32(msb, 8)] == b"ENDB"
    msd = u32(msb, 16)
    assert msb[msd:msd + 4] == b"SMSD" and u32(msb, msd + 4) == 128 and 0 < u32(msb, msd + 8) <= 0xFFFF
    assert msb[msd + 12:msd + 16] == b"\xb0\x20\x00\x00"  # program bank 0 first
    end = msb.index(b"ENDD", msd)
    assert 0x83 in msb[end - 2:end]
    assert mpb[:4] == b"SMPB" and u32(mpb, 4) == 2 and mpb[u32(mpb, 8) - 4:u32(mpb, 8)] == b"ENDB"
    split = first_split(mpb)
    tone = (mpb[split] & 0x7F) << 16 | u16(mpb, split + 2)
    assert mpb[split + 1] & 1 and not mpb[split] & 0x80  # Yamaha ADPCM by default
    assert split < tone < u32(mpb, 8) and u16(mpb, split + 4) < u16(mpb, split + 6)
    lo, hi, base = mpb[split + 36:split + 39]
    assert u16(mpb, split + 12) == 0 and lo <= hi and base <= 127 and hi - base <= 23 + 24
    assert mpb[split + 39] == 0 and u16(mpb, split + 40) == 0xFFFF
    _, _, mpb8 = mlt_set("dc8", "--pcm8")
    _, _, mpb16 = mlt_set("dc16", "--pcm16")
    s8, s16 = first_split(mpb8), first_split(mpb16)
    assert mpb8[s8] & 0x80 and not mpb8[s8 + 1] & 1
    assert not mpb16[s16] & 0x80 and not mpb16[s16 + 1] & 1
    assert len(mpb) < len(mpb8) < len(mpb16)
    for flag in ("--split", "--fit"):
        run(flag, mod, work / f"bad{flag[2:]}.mlt", expected=2)
        assert not (work / f"bad{flag[2:]}.mlt").exists()
    run(notes, work / "notes.mlt", expected=2)
    (work / "taken.mpb").write_bytes(b"x")
    run(mod, work / "taken.mlt", expected=1)
    assert not (work / "taken.mlt").exists() and (work / "taken.mpb").read_bytes() == b"x"

    # SNES AddMusicK: MML text and BRR samples in a folder of the same name.
    amk = work / "snes.txt"
    run(mod, amk)
    text = amk.read_text()
    assert text.startswith("#amk 2\n") and '#path "snes"' in text and "#0\nw255 t" in text
    files = re.findall(r'^\t"([^"]+\.brr)"$', text.split("#instruments")[0], re.M)
    assert files and all((work / "snes" / f).is_file() for f in files)
    instruments = re.findall(r'^\t"([^"]+)" \$([0-9A-F]{2}) \$([0-9A-F]{2}) \$([0-9A-F]{2}) \$([0-9A-F]{2}) \$([0-9A-F]{2}) ; @(\d+)$', text, re.M)
    assert instruments and [int(i[6]) for i in instruments] == list(range(30, 30 + len(instruments)))
    for name, adsr1, adsr2, gain, hi, lo, _ in instruments:
        assert name in files and int(adsr1, 16) & 0x80 and (int(hi, 16) or int(lo, 16))
    for f in files:
        brr = (work / "snes" / f).read_bytes()
        loop_at, data = struct.unpack_from("<H", brr)[0], brr[2:]
        assert len(data) % 9 == 0 and data and loop_at % 9 == 0 and loop_at < len(data)
        assert data[-9] & 1 and all(not data[i] & 1 for i in range(0, len(data) - 9, 9))  # the end flag on the last block only
        if data[-9] & 2:
            assert data[loop_at] & 0x0C == 0  # the loop starts with filter 0
    assert re.search(r"o[1-6][a-g]\+?=\d+", text)
    for flag in ("--pcm8", "--split"):
        run(flag, mod, work / f"bad{flag[2:]}.txt", expected=2)
        assert not (work / f"bad{flag[2:]}.txt").exists()
    run("--reverb", "1024", mod, work / "badreverb.txt", expected=2)
    run(notes, work / "notes.txt", expected=2)
    (work / "taken").mkdir()
    (work / "taken" / files[0]).write_bytes(b"x")
    run(mod, work / "taken.txt", expected=1)
    assert not (work / "taken.txt").exists() and (work / "taken" / files[0]).read_bytes() == b"x"

    # N64 SDK: bank file, wave table and sequence bank (big-endian).
    def be32(data, offset):
        return struct.unpack_from(">I", data, offset)[0]

    def n64_waves(ctl, rate=22050):
        assert be16(ctl, 0) == 0x4231 and be16(ctl, 2) == 1
        bank = be32(ctl, 4)
        count = be16(ctl, bank)
        assert count > 0 and ctl[bank + 2] == 0 and be32(ctl, bank + 4) == rate and be32(ctl, bank + 8) == 0
        waves = set()
        for i in range(count):
            ins = be32(ctl, bank + 12 + 4 * i)
            assert ins % 8 == 0 and ins < len(ctl) and ctl[ins + 3] == 0
            for s in range(be16(ctl, ins + 14)):
                snd = be32(ctl, ins + 16 + 4 * s)
                assert snd < len(ctl) and ctl[snd + 14] == 0
                env, key, wt = be32(ctl, snd), be32(ctl, snd + 4), be32(ctl, snd + 8)
                assert env < len(ctl) and key < len(ctl) and wt < len(ctl) and ctl[key + 2] <= ctl[key + 3] and ctl[wt + 9] == 0
                waves.add(wt)
        return waves

    n64 = work / "n64.ctl"
    run(mod, n64)
    ctl, tbl, sbk = n64.read_bytes(), n64.with_suffix(".tbl").read_bytes(), n64.with_suffix(".sbk").read_bytes()
    for wt in n64_waves(ctl):
        base, length, kind = be32(ctl, wt), be32(ctl, wt + 4), ctl[wt + 8]
        book = be32(ctl, wt + 16)
        assert kind == 0 and length % 9 == 0 and base % 16 == 0 and base + length <= len(tbl)
        assert be32(ctl, book) == 2 and be32(ctl, book + 4) == 5 and not any(ctl[book + 8:book + 8 + 32])  # predictor 0 is zero
    assert be16(sbk, 0) == 0x5331 and be16(sbk, 2) == 1
    offset, length = be32(sbk, 4), be32(sbk, 8)
    seq = sbk[offset:offset + length]
    tracks = [be32(seq, 4 * i) for i in range(16)]
    assert tracks[0] == 0x44 and be32(seq, 0x40) > 0 and all(t == 0 or 0x44 <= t < len(seq) for t in tracks)
    assert seq[0x44:0x46] == b"\x00\xff" and seq[0x46] == 0x51 and seq.endswith(b"\xff\x2f")  # tempo without a length byte
    run("--pcm16", mod, work / "n64raw.ctl")
    raw = (work / "n64raw.ctl").read_bytes()
    for wt in n64_waves(raw):
        assert raw[wt + 8] == 1 and be32(raw, wt + 4) % 32 == 0 and be32(raw, wt + 16) == 0
    for flag in ("--pcm8", "--fit", "--split"):
        run(flag, mod, work / f"bad{flag[2:]}.ctl", expected=2)
        assert not (work / f"bad{flag[2:]}.ctl").exists()
    # --n64-rate: the bank is tuned for the game's output rate (its sampleRate field).
    run("--n64-rate", "32000", mod, work / "n64at32k.ctl")
    assert n64_waves((work / "n64at32k.ctl").read_bytes(), 32000)
    run("--n64-rate", "7999", mod, work / "n64slow.ctl", expected=2)
    run("--n64-rate", "32000", mod, work / "n64rate.seq", expected=2)
    assert not (work / "n64slow.ctl").exists() and not (work / "n64rate.seq").exists()
    run(notes, work / "notes.ctl", expected=2)
    (work / "taken.sbk").write_bytes(b"x")
    run(mod, work / "taken.ctl", expected=1)
    assert not (work / "taken.ctl").exists() and (work / "taken.sbk").read_bytes() == b"x"

    # Nugget formats for every console (specs/): PSM event streams with the
    # console's bank, register dumps, modules.
    def packets(data):
        pos, out = 16, []
        while pos + 4 <= len(data):
            header = u32(data, pos)
            n, kind = header & 0xFFFFFF, header >> 24
            out.append((kind, data[pos + 4:pos + 4 + 4 * n]))
            pos += 4 + 4 * n
        assert pos == len(data)
        return out

    banks = {"ps1": [".vab"], "ps2": [".vab"], "dc": [".mpb"], "n64": [".ctl", ".tbl"], "gba": [".m4b"], "ds": [".sbnk", ".swar"]}
    magics = {"ps1": b"PSXSPUDUMPv1r1\0\0", "ps2": b"PSXSPUDUMPv1r1\0\0", "dc": b"DCAICADUMPv1r1\0\0", "n64": b"N64AUDDUMPv1r1\0\0",
              "gba": b"GBASNDDUMPv1r1\0\0", "ds": b"NDSSNDDUMPv1r1\0\0"}
    for console, exts in banks.items():
        psm = work / f"nug-{console}.psm"
        run("--console", console, mod, psm)
        data = psm.read_bytes()
        assert data[:4] == b"PSM\0" and u32(data, 4) == 1 and u32(data, 8) > 0 and len(data) == 16 + 8 * u32(data, 12)
        events = [data[16 + 8 * i + 2] for i in range(u32(data, 12))]
        assert events[-1] == 0x0C and 0x0B in events and events.count(0x00) > 0  # END, LOOP_POINT, notes
        assert u16(data, 16) == 0 and data[18] in (0x0A, 0x0B)  # the tick rate or loop point first
        for ext in exts:
            assert psm.with_suffix(ext).stat().st_size > 16, (console, ext)
        assert {".vab": b"pBAV", ".mpb": b"SMPB", ".ctl": b"B1", ".m4b": b"M4AB", ".sbnk": b"SBNK"}[exts[0]] == psm.with_suffix(exts[0]).read_bytes()[:len({".vab": b"pBAV", ".mpb": b"SMPB", ".ctl": b"B1", ".m4b": b"M4AB", ".sbnk": b"SBNK"}[exts[0]])]
        spd = work / f"nug-{console}.spd"
        run("--console", console, "--tick-rate", "120", mod, spd)
        data = spd.read_bytes()
        assert data[:16] == magics[console], (console, data[:16])
        kinds = [k for k, _ in packets(data)]
        payload = dict(packets(data))
        assert u32(payload[0x30], 0) == 120 << 16 and 0x21 in kinds and 0x10 in kinds and 0x11 in kinds and kinds[-1] == 0x02
        assert 1 <= u32(payload[0x45], 0) <= {"ps1": 24, "ps2": 24, "dc": 64, "n64": 24, "gba": 12, "ds": 16}[console]
        assert (0x22 in kinds) == (console in ("n64", "gba"))
        assert u32(payload[0x11], 0) < len(data)
        xmp = work / f"nug-{console}.xmp"
        run("--console", console, mod, xmp)
        song, smp = xmp.read_bytes(), xmp.with_suffix(".smp").read_bytes()
        assert song[:4] == {"ps1": b"PSXM", "ps2": b"PSXM", "dc": b"DCXM", "n64": b"N6XM", "gba": b"GBXM", "ds": b"NDXM"}[console]
        assert u32(song, 24) == len(smp) > 0
        samples, count = u32(song, 40), u16(song, 20)
        for i in range(count):
            rec = song[samples + 32 * i:samples + 32 * i + 32]
            if u32(rec, 4):
                assert u32(rec, 0) + u32(rec, 4) <= len(smp) and u32(rec, 0) % 4 == 0
                assert (rec[22] >> 6) == ({"gba": 1}.get(console, 0) if console != "ps1" else 0)
    # A PS2 module, sequence and dump within the PS1's limits are the PS1's.
    assert (work / "nug-ps2.xmp").read_bytes() == (work / "nug-ps1.xmp").read_bytes()
    same = lambda path: [p for p in packets(path.read_bytes()) if p[0] not in (0x40, 0x43)]  # title, comment
    assert same(work / "nug-ps2.spd") == same(work / "nug-ps1.spd")
    run("--console", "dc", "--pcm16", mod, work / "nug-dc16.xmp")
    assert u32((work / "nug-dc16.xmp").read_bytes(), 24) > u32((work / "nug-dc.xmp").read_bytes(), 24)
    run("--console", "ds", "--pcm8", mod, work / "nug-ds8.spd")
    run("--console", "gba", "--pcm16", mod, work / "bad-gba.psm", expected=2)
    run("--console", "ps1", "--pcm8", mod, work / "bad-ps1.spd", expected=2)
    run("--console", "dc", mod, work / "bad-console.it", expected=2)
    run("--console", "snes", mod, work / "bad-console.psm", expected=2)
    run("--console", "dc", "--split", mod, work / "bad-split.psm", expected=2)
    run("--console", "ps1", "--split", mod, work / "nugsplit.psm")
    assert (work / "nugsplit.vh").read_bytes()[:4] == b"pBAV" and (work / "nugsplit.vb").stat().st_size > 0
    assert not (work / "bad-gba.psm").exists() and not (work / "bad-console.psm").exists()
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
