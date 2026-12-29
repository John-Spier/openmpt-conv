"""Sound chip (.vgm, .fur) and MIDI conversion tests.

Generated inputs play known notes. Furnace's own chip emulators render each
result through --preview, and the tests measure pitch and timing in that audio.
"""
from pathlib import Path
import math
import os
import struct
import subprocess
import sys
import tempfile
import gzip
import wave
import zlib

import numpy as np

exe = Path(sys.argv[1]).resolve()
fixtures = Path(__file__).resolve().parents[1] / "test"
PAL = 7093789.2


def run(*args, expected=0):
    proc = subprocess.run([exe, *map(str, args)], capture_output=True, timeout=120)
    if proc.returncode != expected:
        raise AssertionError((args, proc.returncode, proc.stderr.decode(errors="replace")))
    return proc.stderr.decode(errors="replace")


def sine(length, cycles=1, amp=100):
    return bytes((round(amp * math.sin(2 * math.pi * cycles * i / length)) & 0xFF) for i in range(length))


def mod(rows, samples, speed=6, channels=4):
    """rows: list of rows, each a list of (period, sample, effect, param) or None per channel."""
    head = b"chips test".ljust(20, b"\0")
    infos, data = b"", b""
    for i in range(31):
        if i < len(samples):
            pcm, loop = samples[i]
            infos += b"smp".ljust(22, b"\0") + struct.pack(">HBBHH", len(pcm) // 2, 0, 64,
                                                       0 if loop else 0, len(pcm) // 2 if loop else 1)
            data += pcm
        else:
            infos += bytes(22) + struct.pack(">HBBHH", 0, 0, 0, 0, 1)
    patterns = [rows[i:i + 64] for i in range(0, len(rows), 64)]
    order = bytes(range(len(patterns))).ljust(128, b"\0")
    body = b""
    for pat in patterns:
        pat = pat + [[None] * channels] * (64 - len(pat))
        for row in pat:
            for cell in row:
                period, smp, fx, param = cell or (0, 0, 0, 0)
                if fx == 0xF and param == 0 and smp == 0 and period == 0:
                    fx = 0
                body += struct.pack(">BBBB", (smp & 0xF0) | (period >> 8), period & 0xFF,
                                    ((smp & 0x0F) << 4) | fx, param)
    first = [[(0, 0, 0xF, speed)] + [None] * (channels - 1)]
    return head + infos + bytes([len(patterns), 127]) + order + b"M.K." + body + data


def s3m_adlib(notes, patch, speed=6, tempo=125):
    """One AdLib channel playing (row, note) pairs. note is (octave, semitone) or 'off'."""
    ins = bytes([2]) + b"test.ins".ljust(12, b"\0") + bytes(3) + bytes(patch) \
        + bytes([63, 0, 0, 0]) + struct.pack("<I", 8363) + bytes(12) + b"AdLib".ljust(28, b"\0") + b"SCRI"
    assert len(ins) == 80
    events = {r: n for r, n in notes}
    body = b""
    for row in range(64):
        if row in events:
            n = events[row]
            body += bytes([0x20 | 0x40, 254 if n == "off" else (n[0] << 4) | n[1], 1, 63])
        body += b"\0"
    pattern = struct.pack("<H", len(body) + 2) + body
    orders = bytes([0, 255])
    head = b"adlib test".ljust(28, b"\0") + bytes([0x1A, 16, 0, 0]) \
        + struct.pack("<HHHHHH", len(orders), 1, 1, 0, 0x1320, 2) + b"SCRM" \
        + bytes([64, speed, tempo, 0xB0, 0, 0]) + bytes(8) + struct.pack("<H", 0) \
        + bytes([16] + [255] * 31)
    assert len(head) == 0x60
    ins_off = (0x60 + len(orders) + 4 + 15) // 16 * 16
    pat_off = ins_off + 80
    pat_off = (pat_off + 15) // 16 * 16
    data = head + orders + struct.pack("<HH", ins_off // 16, pat_off // 16)
    data = data.ljust(ins_off, b"\0") + ins
    data = data.ljust(pat_off, b"\0") + pattern
    return data


# A pure carrier sine: silent modulator, carrier multiplier 1, sustained.
SINE_PATCH = [0x01, 0x21, 0x3F, 0x00, 0xF0, 0xF0, 0x00, 0x05, 0, 0, 0x00, 0]


def chunk(cid, data):
    data = bytes(data)
    return cid + struct.pack("<I", len(data)) + data + (b"\0" if len(data) & 1 else b"")


def riff_list(kind, *chunks):
    return chunk(b"LIST", kind + b"".join(chunks))


def soundfont(pcm, rate, root=60):
    """Minimal SF2: one preset (bank 0, program 0) with one looped sample."""
    smpl = struct.pack(f"<{len(pcm)}h", *pcm) + bytes(46 * 2)
    def name(s):
        return s.encode().ljust(20, b"\0")
    phdr = name("Sine") + struct.pack("<HHHIII", 0, 0, 0, 0, 0, 0) + name("EOP") + struct.pack("<HHHIII", 0, 0, 1, 0, 0, 0)
    pbag = struct.pack("<HH", 0, 0) + struct.pack("<HH", 1, 0)
    pgen = struct.pack("<HH", 41, 0) + struct.pack("<HH", 0, 0)
    inst = name("Sine") + struct.pack("<H", 0) + name("EOI") + struct.pack("<H", 1)
    ibag = struct.pack("<HH", 0, 0) + struct.pack("<HH", 2, 0)
    igen = struct.pack("<HH", 54, 1) + struct.pack("<HH", 53, 0) + struct.pack("<HH", 0, 0)
    shdr = name("sine") + struct.pack("<IIIIIBbHH", 0, len(pcm), 0, len(pcm), rate, root, 0, 0, 1) + name("EOS") + bytes(26)
    body = b"sfbk" + riff_list(b"INFO", chunk(b"ifil", struct.pack("<HH", 2, 1)), chunk(b"isng", b"EMU8000\0"), chunk(b"INAM", b"test\0")) \
        + riff_list(b"sdta", chunk(b"smpl", smpl)) \
        + riff_list(b"pdta", chunk(b"phdr", phdr), chunk(b"pbag", pbag), chunk(b"pmod", bytes(10)), chunk(b"pgen", pgen),
                    chunk(b"inst", inst), chunk(b"ibag", ibag), chunk(b"imod", bytes(10)), chunk(b"igen", igen), chunk(b"shdr", shdr))
    return b"RIFF" + struct.pack("<I", len(body)) + body


def midi(events, tpq=96):
    """events: (tick, bytes) sorted by tick, on one track at 120 BPM."""
    def vlq(n):
        out = [n & 0x7F]
        n >>= 7
        while n:
            out.append(0x80 | (n & 0x7F))
            n >>= 7
        return bytes(reversed(out))
    track, now = b"", 0
    for tick, data in events:
        track += vlq(tick - now) + bytes(data)
        now = tick
    track += b"\0\xFF\x2F\0"
    return b"MThd" + struct.pack(">IHHH", 6, 0, 1, tpq) + b"MTrk" + struct.pack(">I", len(track)) + track


def vgm_clock(path, offset):
    data = path.read_bytes()
    assert data[:4] == b"Vgm ", path
    return struct.unpack_from("<I", data, offset)[0]

def nsf(code):
    """One-song NSF: code is loaded and run as INIT at $8000; PLAY is the final RTS."""
    head = b"NESM\x1a" + bytes([1, 1, 1]) + struct.pack("<HHH", 0x8000, 0x8000, 0x8000 + len(code) - 1)
    head += b"tone".ljust(32, b"\0") + b"test".ljust(32, b"\0") + bytes(32)
    head += struct.pack("<H", 16639) + bytes(8) + struct.pack("<H", 19997) + bytes([0, 0]) + bytes(4)
    return head + code


def gbs(writes):
    """One-song GBS whose INIT writes (register, value) pairs to $FF00+register."""
    code = b"".join(bytes([0x3E, value, 0xE0, reg]) for reg, value in writes) + bytes([0xC9, 0xC9])
    head = b"GBS" + bytes([1, 1, 1]) + struct.pack("<HHHH", 0x400, 0x400, 0x400 + len(code) - 1, 0xFFFE) + bytes(2)
    return head + b"tone".ljust(32, b"\0") + b"test".ljust(32, b"\0") + bytes(32) + code


def spc(writes, seconds=3):
    """SPC whose SPC-700 program writes (DSP register, value) pairs and then
    loops. Audio RAM holds a looping one-block BRR sine (16 samples a cycle)
    at $0400, listed as source 0 in the directory at $0300."""
    ram = bytearray(0x10000)
    code = b"".join(bytes([0x8F, reg, 0xF2, 0x8F, value, 0xF3]) for reg, value in writes) + bytes([0x2F, 0xFE])
    ram[0x200:0x200 + len(code)] = code
    ram[0x300:0x304] = struct.pack("<HH", 0x400, 0x400)
    nibbles = [round(7 * math.sin(2 * math.pi * i / 16)) & 15 for i in range(16)]
    ram[0x400:0x409] = bytes([(11 << 4) | 3]) + bytes((nibbles[i] << 4) | nibbles[i + 1] for i in range(0, 16, 2))
    ram[0xF0] = 0x0A
    head = bytearray(b"SNES-SPC700 Sound File Data v0.30\x1a\x1a\x1a\x1e")
    head += struct.pack("<H", 0x200) + bytes([0, 0, 0, 0x02, 0xEF]) + bytes(2)
    head += b"tone".ljust(32, b"\0") + b"test".ljust(32, b"\0") + bytes(16) + bytes(32) + bytes(11)
    head += f"{seconds:03d}".encode() + b"00000" + b"artist".ljust(32, b"\0")
    head = head.ljust(0x100, b"\0")
    dsp = bytearray(128)
    dsp[0x6C] = 0xE0  # reset and mute until the program runs
    return bytes(head) + bytes(ram) + bytes(dsp) + bytes(0x40) + bytes(0x40)


def psid(writes, songs=1):
    """PAL PSID whose INIT stores (SID register, value) pairs to $D400 and up;
    PLAY returns at once."""
    code = b"".join(bytes([0xA9, value, 0x8D, reg, 0xD4]) for reg, value in writes) + bytes([0x60])
    play = 0x1000 + len(code)
    code += bytes([0x60])
    head = b"PSID" + struct.pack(">HHHHHHHI", 2, 0x7C, 0, 0x1000, play, songs, 1, 0)
    head += b"tone".ljust(32, b"\0") + b"test".ljust(32, b"\0") + b"2026".ljust(32, b"\0")
    head += struct.pack(">HBBH", 0x14, 0, 0, 0)  # PAL, 6581
    return head + struct.pack("<H", 0x1000) + code


def sap(writes):
    """Type B SAP whose INIT stores (POKEY register, value) pairs to $D200 and
    up; PLAY returns at once."""
    init = b"".join(bytes([0xA9, value, 0x8D, reg, 0xD2]) for reg, value in writes) + bytes([0x60])
    code = init.ljust(0x10, b"\xEA") + bytes([0x60])
    head = b'SAP\r\nAUTHOR "test"\r\nNAME "tone"\r\nTYPE B\r\nINIT 2000\r\nPLAYER 2010\r\nTIME 00:03.000\r\n'
    return head + b"\xFF\xFF" + struct.pack("<HH", 0x2000, 0x2000 + len(code) - 1) + code


def psf(writes, seconds=3):
    """PSF whose R3000 program copies a looping four-block ADPCM sine (112
    samples a cycle) to SPU RAM at 0x1000 through the data port, stores
    (SPU register offset, value) pairs to 0x1F801C00 and up, and spins."""
    blocks = []
    for b in range(4):
        nib = [max(-8, min(7, round(14000 * math.sin(2 * math.pi * (b * 28 + i) / 112) / 2048))) & 15 for i in range(28)]
        flags = 4 if b == 0 else 3 if b == 3 else 0
        blocks.append(bytes([1, flags]) + bytes(nib[i] | nib[i + 1] << 4 for i in range(0, 28, 2)))
    data = b"".join(blocks)
    lui = lambda rt, imm: 0x0F << 26 | rt << 16 | imm
    ori = lambda rt, rs, imm: 0x0D << 26 | rs << 21 | rt << 16 | imm
    sh = lambda rt, off, rs: 0x29 << 26 | rs << 21 | rt << 16 | off & 0xFFFF
    lhu = lambda rt, off, rs: 0x25 << 26 | rs << 21 | rt << 16 | off & 0xFFFF
    addiu = lambda rt, rs, imm: 0x09 << 26 | rs << 21 | rt << 16 | imm & 0xFFFF
    base = 0x80010000
    t0, t1, t2, t3 = 8, 9, 10, 11
    def store(off, value):
        return [ori(t1, 0, value), sh(t1, 0x1C00 + off, t0)]
    code = [lui(t0, 0x1F80)] + store(0x180, 0x3FFF) + store(0x182, 0x3FFF) + store(0x1AA, 0xC000) + store(0x1A6, 0x1000 // 8)
    data_at = len(code) + 2 + 1 + 6 + sum(2 for _ in writes) + 2
    code += [lui(t2, (base + data_at * 4) >> 16), ori(t2, t2, (base + data_at * 4) & 0xFFFF), ori(t3, 0, len(data) // 2)]
    code += [lhu(t1, 0, t2), sh(t1, 0x1DA8, t0), addiu(t2, t2, 2), addiu(t3, t3, -1), 0x05 << 26 | t3 << 21 | (-5 & 0xFFFF), 0]
    for off, value in writes:
        code += store(off, value)
    code += [0x02 << 26 | ((base + len(code) * 4) >> 2) & 0x3FFFFFF, 0]
    assert len(code) == data_at
    text = b"".join(struct.pack("<I", w) for w in code) + data
    text = text.ljust((len(text) + 0x7FF) // 0x800 * 0x800, b"\0")
    exe = bytearray(0x800)
    exe[0:8] = b"PS-X EXE"
    struct.pack_into("<IIII", exe, 0x10, base, 0, base, len(text))
    struct.pack_into("<II", exe, 0x30, 0x801FFFF0, 0)
    exe[0x4C:0x4C + 55] = b"Sony Computer Entertainment Inc. for North America area"
    z = zlib.compress(bytes(exe) + text)
    tags = f"[TAG]title=tone\nartist=test\nlength={seconds}\nfade=0\n".encode()
    return b"PSF\x01" + struct.pack("<III", 0, len(z), zlib.crc32(z)) + z + tags


def ssf(writes, seconds=3):
    """SSF whose 68000 program stores (SCSP register offset, value) words to
    0x100000 and up, then spins. Sound RAM holds a 64-sample PCM16 sine at
    0x1000 (big-endian, as the 68000 sees it)."""
    ram = bytearray(0x1080)
    struct.pack_into(">II", ram, 0, 0x7F000, 0x400)
    code = b"".join(struct.pack(">HHI", 0x33FC, value, 0x100000 + off) for off, value in writes) + b"\x60\xFE"
    ram[0x400:0x400 + len(code)] = code
    for i in range(64):
        struct.pack_into(">h", ram, 0x1000 + 2 * i, round(20000 * math.sin(2 * math.pi * i / 64)))
    z = zlib.compress(struct.pack("<I", 0) + bytes(ram))
    tags = f"[TAG]title=tone\nartist=test\nlength={seconds}\nfade=0\n".encode()
    return b"PSF\x11" + struct.pack("<III", 0, len(z), zlib.crc32(z)) + z + tags


def twosf(seconds=3):
    """2SF whose ARM7 program starts SPU channel 0 on a looping 64-sample PCM16
    sine (timer 0xFE00, 32728 Hz) at full volume and spins; the ARM9 spins."""
    arm7 = 0x02380000
    cnt = 0x80000000 | 1 << 29 | 1 << 27 | 64 << 16 | 127  # start, PCM16, loop, pan 64, volume 127
    pool = [0x04000400, arm7 + 0x100, 0xFE00, 32, 0x807F, cnt, 0x04000304, 1]
    ldr = lambda rd, at, word: 0xE59F0000 | rd << 12 | (0x58 + 4 * word - (at + 8))
    code = [ldr(0, 0x00, 0), ldr(2, 0x04, 6), ldr(1, 0x08, 7), 0xE5821000,  # POWCNT2 sound on
            ldr(1, 0x10, 1), 0xE5801004, ldr(1, 0x18, 2), 0xE5801008, ldr(1, 0x20, 3), 0xE580100C,
            ldr(1, 0x28, 4), 0xE5801100, ldr(1, 0x30, 5), 0xE5801000, 0xEAFFFFFE]
    body = b"".join(struct.pack("<I", w) for w in code).ljust(0x58, b"\0") + b"".join(struct.pack("<I", w) for w in pool)
    body = body.ljust(0x100, b"\0") + b"".join(struct.pack("<h", round(20000 * math.sin(2 * math.pi * i / 64))) for i in range(64))
    rom = bytearray(0x400)
    rom[0:12] = b"CONVTEST".ljust(12, b"\0")
    rom[12:16] = b"TEST"
    struct.pack_into("<IIII", rom, 0x20, 0x200, 0x02000000, 0x02000000, 4)
    struct.pack_into("<IIII", rom, 0x30, 0x400, arm7, arm7, len(body))
    rom[0x200:0x204] = struct.pack("<I", 0xEAFFFFFE)
    rom = bytes(rom) + body
    z = zlib.compress(struct.pack("<II", 0, len(rom)) + rom)
    tags = f"[TAG]title=tone\nartist=test\nlength={seconds}\nfade=0\n".encode()
    return b"PSF\x24" + struct.pack("<III", 0, len(z), zlib.crc32(z)) + z + tags


def gsf(seconds=3):
    """GSF whose ARM7TDMI program turns the Game Boy sound on and triggers
    square channel 1 at duty 50 %, envelope 15, frequency 1750 (131072 / 298
    Hz), then spins."""
    writes = [(0x84, 0x0080), (0x80, 0xFF77), (0x82, 0x0002), (0x60, 0x0000), (0x62, 0xF080), (0x64, 0x8000 | 1750)]
    code = [0xE3A00301]  # mov r0, #0x04000000
    pool_at = 0x100
    for i, (off, value) in enumerate(writes):
        at = 4 * len(code)
        code.append(0xE59F1000 | (pool_at + 4 * i - (at + 8)))  # ldr r1, [pc, #...]
        code.append(0xE1C010B0 | (off >> 4) << 8 | (off & 15))  # strh r1, [r0, #off]
    code.append(0xEAFFFFFE)  # b .
    body = b"".join(struct.pack("<I", w) for w in code).ljust(pool_at, b"\0") + b"".join(struct.pack("<I", v) for _, v in writes)
    rom = bytearray(0xC0)
    struct.pack_into("<I", rom, 0, 0xEA00002E)  # b 0x080000C0, past the header
    rom[0xA0:0xAC] = b"CONVTEST".ljust(12, b"\0")
    rom = bytes(rom) + body
    z = zlib.compress(struct.pack("<III", 0x08000000, 0x08000000, len(rom)) + rom)
    tags = f"[TAG]title=tone\nartist=test\nlength={seconds}\nfade=0\n".encode()
    return b"PSF\x22" + struct.pack("<III", 0, len(z), zlib.crc32(z)) + z + tags


def read_wav(path):
    with wave.open(str(path), "rb") as w:
        rate, ch, width = w.getframerate(), w.getnchannels(), w.getsampwidth()
        frames = w.readframes(w.getnframes())
    assert width == 2, width
    audio = np.frombuffer(frames, dtype="<i2").astype(np.float64).reshape(-1, ch).mean(axis=1)
    return rate, audio


def pitch(audio, rate, start, length):
    seg = audio[int(start * rate):int((start + length) * rate)]
    seg = seg * np.hanning(len(seg))
    spec = np.abs(np.fft.rfft(seg, 8 * len(seg)))
    freqs = np.fft.rfftfreq(8 * len(seg), 1 / rate)
    band = freqs > 40
    return freqs[band][np.argmax(spec[band])]


def cents(a, b):
    return 1200 * math.log2(a / b)


def onsets(audio, rate, threshold=0.05):
    """Times where the signal envelope rises from silence."""
    env = np.convolve(np.abs(audio), np.ones(64) / 64, mode="same")
    level = env > threshold * env.max()
    return [i / rate for i in range(1, len(level)) if level[i] and not level[i - 1]]


def tone_rows(notes, channel=0, channels=4, sample=1, rows_per_note=16):
    rows = []
    for period in notes:
        row = [None] * channels
        row[channel] = (period, sample, 0, 0)
        rows += [row] + [[None] * channels] * (rows_per_note - 1)
    return rows


def merge(*parts):
    out = []
    for part in parts:
        for i, row in enumerate(part):
            while len(out) <= i:
                out.append([None] * len(row))
            out[i] = [a or b for a, b in zip(out[i], row)]
    return out


ROW = 6 / 50  # seconds per MOD row at speed 6, 125 BPM
PERIODS = {"C-2": 428, "G-2": 285, "C-3": 214, "C-1": 856}
TONE = sine(1024, 32)  # 32 cycles in a looped 1024-sample buffer


def mod_rate(period):
    return PAL / (2 * period)


with tempfile.TemporaryDirectory() as folder:
    work = Path(folder)
    run("--help")

    # Pitch and timing on each PCM chip, measured in Furnace's emulation.
    order = ["C-2", "G-2", "C-3", "C-1"]
    rows = [[(0, 0, 0xF, 6), None, None, None]] + tone_rows([PERIODS[n] for n in order])
    rows += [[(0, 0, 0xC, 0), None, None, None]] + [[None] * 4] * 15
    src = work / "tone.mod"
    src.write_bytes(mod(rows, [(TONE, True)]))
    for chips in ("segapcm", "rf5c68", "multipcm", "ymz280b", "c140", "c219", "qsound", "es5506", "ym2612", "ym2610b", "ym2608"):
        vgm, wav = work / f"tone-{chips}.vgm", work / f"tone-{chips}.wav"
        run("--chips", chips, src, vgm, "--preview", wav)
        assert vgm.read_bytes()[:4] == b"Vgm ", chips
        rate, audio = read_wav(wav)
        for i, name in enumerate(order):
            expected = mod_rate(PERIODS[name]) / 32
            got = pitch(audio, rate, (1 + i * 16) * ROW + 0.3, 1.2)
            assert abs(cents(got, expected)) < 15, (chips, name, got, expected)
        # The YM2612 DAC steps to its centre level when enabled at time 0.
        times = [t for t in onsets(audio, rate) if t > 0.02]
        assert times and abs(times[0] - ROW) < 0.03 and len(times) == 1, (chips, times[:4])
        end = (1 + 4 * 16) * ROW
        assert np.abs(audio[int((end + 0.1) * rate):int((end + 1) * rate)]).max() < 200, chips
    print("PCM pitch and timing passed.")

    # Two chips at once, both written to the VGM header.
    multi = work / "multi.vgm"
    run("--chips", "segapcm,ym2612", "--map", "ch1=ym2612", src, multi, "--preview", work / "multi.wav")
    assert vgm_clock(multi, 0x2C) and vgm_clock(multi, 0x38), "YM2612 and SegaPCM clocks"
    rate, audio = read_wav(work / "multi.wav")
    assert abs(cents(pitch(audio, rate, ROW + 0.3, 1.2), mod_rate(428) / 32)) < 15
    dual = work / "dual.vgm"
    run("--chips", "c140,c140", src, dual)
    assert vgm_clock(dual, 0xA8) & 0x40000000, "second C140"
    run("--chips", "c140,c219,c140", src, work / "three.vgm", expected=2)
    run("--chips", "rf5c68,rf5c68", src, work / "two.vgm", expected=2)
    print("Multiple chips passed.")

    # Fixed mode: each pattern channel owns a chip channel. Only two exist here,
    # so the third channel is reported and dropped.
    three = merge(tone_rows([428], 0), tone_rows([285], 1), tone_rows([214], 2))
    src3 = work / "three.mod"
    src3.write_bytes(mod([[(0, 0, 0xF, 6), None, None, None]] + three, [(TONE, True)]))
    log = run("--chips", "rf5c68", "--map", "all=rf5c68:1-2", src3, work / "fixed.vgm")
    assert "pattern channel 3" in log, log
    # Priority mode with one chip channel: a later note takes it over unless
    # the playing sample has a higher priority.
    prio_src = merge(tone_rows([428] * 2, 0, rows_per_note=16), [[None] * 4] * 8 + tone_rows([214], 1, sample=2, rows_per_note=8))
    srcp = work / "prio.mod"
    srcp.write_bytes(mod([[(0, 0, 0xF, 6), None, None, None]] + prio_src, [(TONE, True), (TONE, True)]))
    for prio, expected in (([], 214), (["--prio", "smp1=5"], 428)):
        wav = work / f"prio{len(prio)}.wav"
        log = run("--alloc", "priority", "--chips", "c140", "--map", "pcm=c140:1", *prio, srcp, work / f"prio{len(prio)}.vgm", "--preview", wav)
        rate, audio = read_wav(wav)
        got = pitch(audio, rate, 10 * ROW, 5 * ROW)
        assert abs(cents(got, mod_rate(expected) / 32)) < 15, (prio, got, log)
        assert ("took over" in log) == (not prio) and ("dropped" in log) == bool(prio), log
    run("--map", "ins1=c140", src, work / "bad.vgm", expected=2)
    run("--chips", "nosuchchip", src, work / "bad.vgm", expected=2)
    run("--chips", "c140", src, work / "bad.it", expected=2)
    print("Channel assignment passed.")

    # AdLib instruments on the chosen FM chip, or sampled for a PCM chip.
    notes = [(0, (4, 0)), (16, (5, 0)), (32, (3, 7)), (48, "off")]
    expect = [261.6256, 523.2511, 195.9977]
    fm = work / "fm.s3m"
    fm.write_bytes(s3m_adlib(notes, SINE_PATCH))
    for chip in ("opl2", "opl3", "ym2612", "ym2151", "ym2203", "ym2608", "ym2610b", "rf5c68"):
        wav = work / f"fm-{chip}.wav"
        log = run("--adlib", chip, fm, work / f"fm-{chip}.vgm", "--preview", wav)
        rate, audio = read_wav(wav)
        for i, e in enumerate(expect):
            got = pitch(audio, rate, i * 16 * ROW + 0.3, 1.2)
            assert abs(cents(got, e)) < 15, (chip, i, got, e)
        tail = audio[int(51 * ROW * rate):int(60 * ROW * rate)]
        assert np.abs(tail).max() < np.abs(audio).max() / 4, (chip, "key off")
    print("AdLib conversion passed.")

    # MIDI with a SoundFont. A 32-sample sine cycle at 8372 Hz is middle C.
    cycle = [round(12000 * math.sin(2 * math.pi * i / 32)) for i in range(32)] * 32
    sf2 = work / "sine.sf2"
    sf2.write_bytes(soundfont(cycle, 8372))
    song = work / "song.mid"
    song.write_bytes(midi([(0, [0x90, 60, 100]), (192, [0x80, 60, 0]), (192, [0x90, 72, 100]), (384, [0x80, 72, 0])]))
    wav = work / "midi.wav"
    log = run("--soundfont", sf2, "--chips", "c140", song, work / "midi.vgm", "--preview", wav)
    assert "supplied 1 MIDI instruments" in log, log
    rate, audio = read_wav(wav)
    for start, e in ((0.2, 261.6256), (1.2, 523.2511)):
        got = pitch(audio, rate, start, 0.6)
        assert abs(cents(got, e)) < 15, (start, got, e)
    it = work / "midi.it"
    run("--soundfont", sf2, song, it)
    assert it.read_bytes()[:4] == b"IMPM" and b"sine" in it.read_bytes()
    # A bank next to the MIDI file with the same name is used automatically.
    (work / "song.sf2").write_bytes(sf2.read_bytes())
    assert "Using sound bank song.sf2" in run(song, work / "auto.it")
    run("--soundfont", sf2, src, work / "nomidi.it", expected=2)
    # MIDI export writes the song's samples as a SoundFont or DLS bank. Loading
    # the pair back must reproduce the pitches.
    for fmt, args in (("sf2", []), ("dls", ["--midi-bank", "dls"])):
        out = work / f"export-{fmt}.mid"
        run(src, out, *args)
        bank = out.with_suffix("." + fmt)
        assert out.read_bytes()[:4] == b"MThd" and bank.read_bytes()[:4] == b"RIFF"
        assert bank.read_bytes()[8:12] == (b"sfbk" if fmt == "sf2" else b"DLS ")
        wav = work / f"export-{fmt}.wav"
        run("--soundfont", bank, "--chips", "c140", out, work / f"export-{fmt}.vgm", "--preview", wav)
        rate, audio = read_wav(wav)
        for i, name in enumerate(order):
            expected = mod_rate(PERIODS[name]) / 32
            got = pitch(audio, rate, (1 + i * 16) * ROW + 0.3, 1.2)
            assert abs(cents(got, expected)) < 15, (fmt, name, got, expected)
        run(src, out, *args, expected=1)  # never overwrite the MIDI file or bank
    run(fm, work / "adlib.mid")  # AdLib patches are sampled into the bank
    assert (work / "adlib.sf2").stat().st_size > 1000
    run("--midi-bank", "dls", src, work / "nope.it", expected=2)
    run("--chips", "c140", src, work / "nope.mid", expected=2)
    print("MIDI and SoundFont passed.")

    # MIDI tempo in tracker formats. After a beat of silence, 48 eighth notes
    # at 120 BPM (past one 64-row pattern), then 16 at 200 BPM. MOD, S3M, XM and IT get
    # classic tempo (speed 6, tempo = BPM at 4 rows per beat); MPTM keeps
    # OpenMPT's modern tempo. Every format must play the notes on time.
    events = [(0, [0xFF, 0x51, 3, 0x07, 0xA1, 0x20])]
    for i in range(64):
        tick = 96 + i * 48
        if i == 48:
            events.append((tick, [0xFF, 0x51, 3, 0x04, 0x93, 0xE0]))
        events += [(tick, [0x90, 60, 100]), (tick + 24, [0x80, 60, 0])]
    timing = work / "timing.mid"
    timing.write_bytes(midi(events))
    beats = [i * 0.25 if i < 48 else 12 + (i - 48) * 0.15 for i in range(64)]
    for ext, args in (("mod", []), ("s3m", []), ("xm", []), ("it", []), ("mptm", []), ("xm", ["-c"]), ("it", ["-c"])):
        out = work / f"timing{'-c' if args else ''}.{ext}"
        wav = out.with_suffix(out.suffix + ".wav")
        os.environ["CONV_TRACKER_WAV"] = str(wav)
        try:
            run(*args, "--soundfont", sf2, timing, out)
        finally:
            del os.environ["CONV_TRACKER_WAV"]
        rate, audio = read_wav(wav)
        got = onsets(audio, rate)
        assert len(got) == 64, (out.name, len(got))
        late = max(abs(g - got[0] - e) for g, e in zip(got, beats))
        assert late < 0.03, (out.name, late)
        if ext == "it":
            assert out.read_bytes()[0x32:0x34] == bytes([6, 120]), (out.name, out.read_bytes()[0x32:0x34])
    print("MIDI tempo in tracker formats passed.")

    # Sample memory: RF5C68 has 64 KiB of RAM. A 120 KB sample does not fit
    # unless --fit halves its rate.
    big = work / "big.mod"
    big.write_bytes(mod([[(0, 0, 0xF, 6), None, None, None]] + tone_rows([428]), [(sine(120000, 3750), False)]))
    log = run("--chips", "rf5c68", big, work / "big.vgm", expected=1)
    assert "exceed rf5c68 memory" in log, log
    assert not (work / "big.vgm").exists()
    log = run("--fit", "--chips", "rf5c68", big, work / "big.vgm", "--preview", work / "big.wav")
    assert "Reduced sample" in log, log
    rate, audio = read_wav(work / "big.wav")
    got = pitch(audio, rate, ROW + 0.3, 1.0)
    assert abs(cents(got, mod_rate(428) * 3750 / 120000)) < 15, got
    print("Sample memory checks passed.")

    # Furnace modules load back and re-export.
    fur = work / "tone.fur"
    run("--chips", "c140", src, fur)
    data = fur.read_bytes()
    assert zlib.decompress(data)[:16] == b"-Furnace module-"
    again = work / "again.vgm"
    run(fur, again)
    assert again.read_bytes()[:4] == b"Vgm "
    run(fur, work / "again.fur")
    run(src, fur, expected=1)  # never overwrite
    print("Furnace round trip passed.")

    # Register stream and ROM outputs through Furnace's exporters.
    run("--adlib", "ym2151", fm, work / "fm.zsm")
    assert (work / "fm.zsm").read_bytes()[:2] == b"zm"
    run("--adlib", "ym2612", fm, work / "fm.s98")
    assert (work / "fm.s98").read_bytes()[:3] == b"S98"
    run("--chips", "c140", src, work / "tone.bin")
    assert (work / "tone.bin").stat().st_size > 16
    run("--chips", "c140", src, work / "tone.zsm", expected=1)
    run("--chips", "c140", src, work / "tone.sap", expected=1)
    # DefleMask: write an arcade (YM2151 + SegaPCM) song, read it back.
    dmf = work / "fm.dmf"
    run("--adlib", "ym2151", "--chips", "ym2151,segapcm", fm, dmf)
    assert zlib.decompress(dmf.read_bytes())[:16] == b".DelekDefleMask."
    wav = work / "dmf.wav"
    run(dmf, work / "dmf.vgm", "--preview", wav)
    rate, audio = read_wav(wav)
    assert abs(cents(pitch(audio, rate, 0.3, 1.2), 261.6256)) < 15
    print("Stream and DefleMask formats passed.")

    # Chip songs to tracker formats and sample chips. The Furnace inputs come
    # from the converter itself: sample instruments on a C140, and AdLib
    # patches converted to YM2612 FM.
    def check_tones(wav, starts, tones, what):
        rate, audio = read_wav(wav)
        for start, tone in zip(starts, tones):
            got = pitch(audio, rate, start, 1.0)
            assert abs(cents(got, tone)) < 20, (what, start, got, tone)
        return rate, audio

    pcm_tones = [mod_rate(PERIODS[n]) / 32 for n in order]
    pcm_starts = [(1 + i * 16) * ROW + 0.3 for i in range(4)]
    run(fur, work / "fur.it")
    run("--chips", "c140", work / "fur.it", work / "fur-it.vgm", "--preview", work / "fur-it.wav")
    check_tones(work / "fur-it.wav", pcm_starts, pcm_tones, "fur to it")
    fm_fur = work / "fm.fur"
    run("--adlib", "ym2612", fm, fm_fur)
    fm_starts = [i * 16 * ROW + 0.3 for i in range(3)]
    for ext in ("it", "xm", "mptm"):
        out = work / f"fm-fur.{ext}"
        run(fm_fur, out)
        wav = work / f"fm-fur-{ext}.wav"
        run("--chips", "c140", out, work / f"fm-fur-{ext}.vgm", "--preview", wav)
        rate, audio = check_tones(wav, fm_starts, expect, f"fm fur to {ext}")
        tail = audio[int(51 * ROW * rate):int(60 * ROW * rate)]
        assert np.abs(tail).max() < np.abs(audio).max() / 4, (ext, "release")
    # FM instruments as S3M OPL patches.
    s3m = work / "fm-opl.s3m"
    run("--opl", fm_fur, s3m)
    assert s3m.read_bytes()[0x2C:0x30] == b"SCRM" and b"SCRI" in s3m.read_bytes()
    run("--adlib", "opl3", s3m, work / "fm-opl.vgm", "--preview", work / "fm-opl.wav")
    check_tones(work / "fm-opl.wav", fm_starts, expect, "opl s3m")
    run("--opl", fm_fur, work / "fm-opl.it", expected=2)
    run("--opl", src, work / "x.s3m", expected=2)
    # Chip song to a sample chip, and FM kept as FM through --opl.
    run("--chips", "segapcm", fm_fur, work / "fm-pcm.vgm", "--preview", work / "fm-pcm.wav")
    check_tones(work / "fm-pcm.wav", fm_starts, expect, "fm to segapcm")
    run("--opl", "--adlib", "ym2151", fm_fur, work / "fm-opm.vgm", "--preview", work / "fm-opm.wav")
    check_tones(work / "fm-opm.wav", fm_starts, expect, "fm to opm")
    # DefleMask input to a tracker format and MIDI.
    run(dmf, work / "dmf.it")
    run(dmf, work / "dmf.mid")
    assert (work / "dmf.sf2").exists()
    print("Chip song conversion passed.")

    # VGM input: VGMs written by the converter are read back, kept on their
    # chips or converted to a tracker format, and must keep their pitch.
    for chip in ("ym2612", "ym2151", "opl2", "opl3", "ym2203"):
        vgm = work / f"in-{chip}.vgm"
        run("--adlib", chip, fm, vgm)
        wav = work / f"in-{chip}.wav"
        run(vgm, work / f"in-{chip}-back.vgm", "--preview", wav)
        assert (work / f"in-{chip}-back.vgm").read_bytes()[:4] == b"Vgm "
        check_tones(wav, fm_starts, expect, f"vgm {chip}")
    run(work / "in-ym2612.vgm", work / "in-ym2612.it")
    run("--chips", "c140", work / "in-ym2612.it", work / "in-it.vgm", "--preview", work / "in-it.wav")
    check_tones(work / "in-it.wav", fm_starts, expect, "vgm to it")
    run("--chips", "c140", work / "in-ym2151.vgm", work / "in-c140.vgm", "--preview", work / "in-c140.wav")
    check_tones(work / "in-c140.wav", fm_starts, expect, "vgm to c140")
    # The YM2612 DAC is read from the VGM's PCM data and stream commands.
    dac = work / "dac.vgm"
    run("--chips", "ym2612", src, dac)
    run(dac, work / "dac.fur", "--preview", work / "dac.wav")
    check_tones(work / "dac.wav", pcm_starts, pcm_tones, "ym2612 dac")
    vgz = work / "dac.vgz"
    vgz.write_bytes(gzip.compress(dac.read_bytes()))
    run(vgz, work / "vgz.it")
    run(work / "dac.vgm", work / "nope.vgm", "--track", "2", expected=2)
    print("VGM input passed.")

    # Console rips through nsf2vgm. The NSF plays a 440 Hz pulse and a
    # 146.6 Hz triangle; the GBS a 440 Hz pulse.
    code = bytes([0xA9, 0x0F, 0x8D, 0x15, 0x40,
                  0xA9, 0xBF, 0x8D, 0x00, 0x40, 0xA9, 0x08, 0x8D, 0x01, 0x40,
                  0xA9, 0xFD, 0x8D, 0x02, 0x40, 0xA9, 0x00, 0x8D, 0x03, 0x40,
                  0xA9, 0xFF, 0x8D, 0x08, 0x40, 0xA9, 0x7C, 0x8D, 0x0A, 0x40,
                  0xA9, 0x01, 0x8D, 0x0B, 0x40, 0x60, 0x60])
    rip = work / "tone.nsf"
    rip.write_bytes(nsf(code))
    nes_tones = [1789772.7 / (16 * 254), 1789772.7 / (32 * 381)]

    def check_peaks(wav, tones, what):
        rate, audio = read_wav(wav)
        seg = audio[int(0.5 * rate):int(2.5 * rate)] * np.hanning(int(2 * rate))
        spec = np.abs(np.fft.rfft(seg, 8 * len(seg)))
        freqs = np.fft.rfftfreq(8 * len(seg), 1 / rate)
        for tone in tones:
            band = (freqs > tone * 0.97) & (freqs < tone * 1.03)
            got = freqs[band][np.argmax(spec[band])]
            assert abs(cents(got, tone)) < 15 and spec[band].max() > spec.max() / 20, (what, tone, got)

    run(rip, work / "nes.vgm", "--length", "3", "--preview", work / "nes.wav")
    check_peaks(work / "nes.wav", nes_tones, "nsf to vgm")
    run(rip, work / "nes.it", "--length", "3")
    run("--chips", "c140", work / "nes.it", work / "nes-c140.vgm", "--preview", work / "nes-c140.wav")
    check_peaks(work / "nes-c140.wav", nes_tones, "nsf to it")
    run("--chips", "segapcm", rip, work / "nes-pcm.vgm", "--length", "3", "--preview", work / "nes-pcm.wav")
    check_peaks(work / "nes-pcm.wav", nes_tones, "nsf to segapcm")
    run(rip, work / "x.vgm", "--track", "2", expected=2)
    gb = work / "tone.gbs"
    gb.write_bytes(gbs([(0x26, 0x80), (0x24, 0x77), (0x25, 0xFF), (0x11, 0x80), (0x12, 0xF0), (0x13, 0xD6), (0x14, 0x86)]))
    run(gb, work / "gb.fur", "--length", "3", "--preview", work / "gb.wav")
    check_peaks(work / "gb.wav", [131072 / (2048 - 1750)], "gbs")
    run(gb, work / "gb.mid", "--length", "3")
    # MMC5 PCM: PLAY streams 112 bytes of a 16-sample sine to $5011 each frame.
    # nsf2vgm's 6502 takes 232 cycles per byte here, so libvgm plays the rip
    # at 481.6 Hz.
    table = bytes(128 + round(100 * math.sin(2 * math.pi * i / 16)) for i in range(112))
    init = bytes([0xA9, 0x00, 0x8D, 0x10, 0x50, 0xA9, 0x03, 0x8D, 0x15, 0x50, 0x60])
    play_at = 0x8000 + len(init)
    table_at = play_at + 20
    play = bytes([0xA2, 0x00, 0xBD, table_at & 255, table_at >> 8, 0x8D, 0x11, 0x50, 0xA0, 42, 0x88, 0xD0, 0xFD,
                  0xE8, 0xE0, len(table), 0xD0, 0xF0, 0x60, 0xEA])
    mmc5 = bytearray(nsf(init + play + table))
    struct.pack_into("<H", mmc5, 0x0C, play_at)
    mmc5[0x7B] = 0x08
    (work / "mmc5.nsf").write_bytes(mmc5)
    run(work / "mmc5.nsf", work / "mmc5.fur", "--length", "3", "--preview", work / "mmc5.wav")
    check_peaks(work / "mmc5.wav", [481.6], "mmc5 pcm")
    # SPC: voice 0 plays the BRR sine at pitch $0800 (1000 Hz) with ADSR,
    # voice 1 at $0C00 (1500 Hz) with direct gain.
    dsp = [(0x6C, 0x20), (0x5D, 0x03), (0x0C, 0x7F), (0x1C, 0x7F), (0x2C, 0), (0x3C, 0), (0x4D, 0), (0x3D, 0), (0x2D, 0),
           (0x00, 0x7F), (0x01, 0x7F), (0x02, 0x00), (0x03, 0x08), (0x04, 0), (0x05, 0x8F), (0x06, 0xE0),
           (0x10, 0x40), (0x11, 0x40), (0x12, 0x00), (0x13, 0x0C), (0x14, 0), (0x15, 0x00), (0x17, 0x7F), (0x5C, 0), (0x4C, 0x03)]
    (work / "tone.spc").write_bytes(spc(dsp))
    run(work / "tone.spc", work / "spc.fur", "--preview", work / "spc.wav")
    check_peaks(work / "spc.wav", [1000, 1500], "spc")
    run(work / "tone.spc", work / "spc.it", "--length", "2")
    run(work / "tone.spc", work / "x.fur", "--track", "2", expected=2)
    # SID: voice 1 pulse and voice 2 sawtooth, frequency registers 7492 and
    # 11239 on a PAL C64 (440 and 660 Hz).
    sidw = [(0x18, 0x0F), (0, 7492 & 255), (1, 7492 >> 8), (2, 0), (3, 8), (5, 0), (6, 0xF0), (4, 0x41),
            (7, 11239 & 255), (8, 11239 >> 8), (12, 0), (13, 0xF0), (11, 0x21)]
    (work / "tone.sid").write_bytes(psid(sidw))
    run(work / "tone.sid", work / "sid.fur", "--length", "3", "--preview", work / "sid.wav")
    check_peaks(work / "sid.wav", [7492 * 17734475 / 18 / 2 ** 24, 11239 * 17734475 / 18 / 2 ** 24], "sid")
    run(work / "tone.sid", work / "sid.mid", "--length", "2")
    run(work / "tone.sid", work / "x.fur", "--track", "2", expected=2)
    # SAP: POKEY channel 1 as a pure tone (64 kHz clock, AUDF 71, 439.8 Hz on a
    # PAL Atari) and channel 3 as a 16-bit pair with channel 4 at 1.79 MHz
    # (period 4024, 220 Hz). Furnace must write the same periods back.
    pokey = [(8, 0x28), (0, 71), (1, 0xAF), (4, 4024 & 255), (6, 4024 >> 8), (5, 0), (7, 0xAF)]
    (work / "tone.sap").write_bytes(sap(pokey))
    run(work / "tone.sap", work / "sap.vgm", "--preview", work / "sap.wav")
    check_peaks(work / "sap.wav", [1773447 / 28 / (2 * 72), 1773447 / (2 * (4024 + 7))], "sap")
    back = (work / "sap.vgm").read_bytes()
    regs = {}
    for i in range(0x100, len(back) - 2):
        if back[i] == 0xBB:
            regs.setdefault(back[i + 1], set()).add(back[i + 2])
    assert 71 in regs.get(0, set()) and 4024 & 255 in regs.get(4, set()) and 4024 >> 8 in regs.get(6, set()), ("POKEY periods", regs)
    # GYM: an SN76489 tone (period 254, 440 Hz) for three seconds of frames,
    # raw and as a packed GYMX with a loop point.
    log = bytes([3, 0x80 | (254 & 15), 3, 254 >> 4, 3, 0x90]) + bytes(180)
    (work / "tone.gym").write_bytes(log)
    run(work / "tone.gym", work / "gym.vgm", "--preview", work / "gym.wav")
    check_peaks(work / "gym.wav", [3579545 / (32 * 254)], "gym")
    gymx = b"GYMX" + b"tone".ljust(32, b"\0") + bytes(32 * 4 + 256) + struct.pack("<II", 60, len(log)) + zlib.compress(log)
    (work / "packed.gym").write_bytes(gymx)
    run(work / "packed.gym", work / "gymx.vgm")
    back = (work / "gymx.vgm").read_bytes()
    assert back[:4] == b"Vgm " and struct.unpack_from("<I", back, 0x1C)[0], "GYMX loop"
    # PSF: SPU voice 0 loops a 112-sample ADPCM sine at pitch 0x1000
    # (44100 / 112 Hz) with the hardware envelope at its maximum.
    spu = [(0x00, 0x3FFF), (0x02, 0x3FFF), (0x04, 0x1000), (0x06, 0x1000 // 8), (0x08, 0x000F), (0x0A, 0), (0x188, 1)]
    (work / "tone.psf").write_bytes(psf(spu))
    run(work / "tone.psf", work / "psf.fur", "--chips", "es5506", "--preview", work / "psf.wav")
    check_peaks(work / "psf.wav", [44100 / 112], "psf")
    run(work / "tone.psf", work / "psf.it")
    run(work / "tone.psf", work / "psf.mid", "--length", "2")
    run(work / "tone.psf", work / "x.it", "--track", "2", expected=2)
    # A PS1 PSF as a register dump: its own SPU writes and SPU RAM, recorded by
    # PSF SPU Player's converter (the key-on and the sine in a sample packet).
    run(work / "tone.psf", work / "psf.spd", "--length", "2", "--tick-rate", "60")
    dump = (work / "psf.spd").read_bytes()
    assert dump[:16] == b"PSXSPUDUMPv1r1\0\0"
    at, kinds, writes = 16, [], []
    while at + 4 <= len(dump):
        header = struct.unpack_from("<I", dump, at)[0]
        kinds.append(header >> 24)
        if header >> 24 == 0:
            writes += struct.unpack_from("<%dI" % (header & 0xFFFFFF), dump, at + 4)
        if header >> 24 == 0x30:
            assert struct.unpack_from("<I", dump, at + 4)[0] == 60 << 16
        at += 4 + 4 * (header & 0xFFFFFF)
    assert 0x21 in kinds and 0x04 in kinds and kinds[-1] == 0x02
    assert any(w >> 16 == 0x188 and w & 1 for w in writes) and any(w >> 16 == 0x04 and w & 0xFFFF == 0x1000 for w in writes)
    run(work / "tone.psf", work / "psf2.spd", "--console", "dc", "--length", "2")  # a DC dump plays the PSF as a sequence
    assert (work / "psf2.spd").read_bytes()[:16] == b"DCAICADUMPv1r1\0\0"
    # SSF: SCSP slot 0 loops a 64-sample PCM16 sine at OCT 0 / FNS 0
    # (44100 / 64 Hz), attack rate 31, full send level.
    scsp = [(0x400, 0x000F), (0x02, 0x1000), (0x04, 0), (0x06, 64), (0x08, 0x001F), (0x0A, 0), (0x0C, 0), (0x10, 0), (0x16, 0xE000), (0x00, 0x1820)]
    (work / "tone.ssf").write_bytes(ssf(scsp))
    run(work / "tone.ssf", work / "ssf.fur", "--chips", "es5506", "--preview", work / "ssf.wav")
    check_peaks(work / "ssf.wav", [44100 / 64], "ssf")
    run(work / "tone.ssf", work / "ssf.it")
    # 2SF: the ARM7 starts SPU channel 0 on a looping 64-sample PCM16 sine at
    # timer 0xFE00 (16756991 / 512 / 64 Hz).
    (work / "tone.2sf").write_bytes(twosf())
    run(work / "tone.2sf", work / "2sf.fur", "--chips", "es5506", "--preview", work / "2sf.wav")
    check_peaks(work / "2sf.wav", [16756991 / 512 / 64], "2sf")
    run(work / "tone.2sf", work / "2sf.it")
    # GSF: the ARM7TDMI triggers Game Boy square 1 at frequency 1750
    # (131072 / 298 Hz); VGMTrans finds no song, so VBA-M plays it.
    (work / "tone.gsf").write_bytes(gsf())
    run(work / "tone.gsf", work / "gsf.fur", "--chips", "es5506", "--preview", work / "gsf.wav")
    check_peaks(work / "gsf.wav", [131072 / 298], "gsf")
    run(work / "tone.gsf", work / "gsf.it")
    print("Console rips passed.")
    # VGM chip decoding: one-chip VGMs built here play known tones. Each is read
    # into a Furnace song on the same chip and rendered by Furnace, which must
    # sound at the pitch the original registers give.
    def vgm_file(clocks, cmds, seconds=3.0, extra=None):
        head = bytearray(0x100)
        head[0:4] = b"Vgm "
        struct.pack_into("<I", head, 8, 0x171)
        struct.pack_into("<I", head, 0x34, 0x100 - 0x34)
        for off, clock in clocks.items():
            struct.pack_into("<I", head, off, clock)
        for off, val in (extra or {}).items():
            head[off] = val
        body = bytearray(cmds)
        n = int(seconds * 44100)
        struct.pack_into("<I", head, 0x18, n)
        while n > 0:
            body += bytes([0x61]) + struct.pack("<H", min(n, 65535))
            n -= 65535
        body.append(0x66)
        data = head + body
        struct.pack_into("<I", data, 4, len(data) - 4)
        return bytes(data)

    def w(cmd, *b):
        return bytes([cmd, *b])

    def rom_block(kind, data, total=None):
        return bytes([0x67, 0x66, kind]) + struct.pack("<III", len(data) + 8, total or len(data), 0) + data

    def sine_cycles(cycles, length, signed=True, amp=100):
        out = bytearray()
        for i in range(cycles * length):
            v = round(amp * math.sin(2 * math.pi * i / length))
            out.append(v & 0xFF if signed else v + 128)
        return bytes(out)

    def check_vgm(name, clocks, cmds, tones, extra=None, seconds=3.0):
        src = work / f"dec-{name}.vgm"
        src.write_bytes(vgm_file(clocks, cmds, seconds, extra))
        out = run(src, work / f"dec-{name}.fur", "--preview", work / f"dec-{name}.wav")
        check_peaks(work / f"dec-{name}.wav", tones, name)
        return out

    # Tone chips, including Furnace's per-system note naming.
    check_vgm("sn", {0x0C: 3579545}, w(0x50, 0x80 | (254 & 15)) + w(0x50, 254 >> 4) + w(0x50, 0x90), [3579545 / (32 * 254)])
    check_vgm("ay", {0x74: 1789772}, w(0xA0, 0, 254) + w(0xA0, 1, 0) + w(0xA0, 7, 0x3E) + w(0xA0, 8, 15), [1789772 / (16 * 254)])
    nes = w(0xB4, 0x15, 0x0F) + w(0xB4, 0x00, 0xBF) + w(0xB4, 0x01, 0x08) + w(0xB4, 0x02, 253) + w(0xB4, 0x03, 0xF8)
    check_vgm("nes", {0x84: 1789772}, nes + w(0xB4, 0x08, 0xFF) + w(0xB4, 0x0A, 126) + w(0xB4, 0x0B, 0xF8), [1789772 / (16 * 254), 1789772 / (32 * 127)])
    gbw = w(0xB3, 0x16, 0x80) + w(0xB3, 0x14, 0x77) + w(0xB3, 0x15, 0xFF) + w(0xB3, 0x0A, 0)
    gbw += b"".join(w(0xB3, 0x20 + i, 0xFF if i < 8 else 0) for i in range(16))
    gbw += w(0xB3, 0x0A, 0x80) + w(0xB3, 0x0C, 0x20) + w(0xB3, 0x0D, 1899 & 255) + w(0xB3, 0x0E, 0x80 | (1899 >> 8))
    gbw += w(0xB3, 0x06, 0x80) + w(0xB3, 0x07, 0xF0) + w(0xB3, 0x08, 1600 & 255) + w(0xB3, 0x09, 0x80 | (1600 >> 8))
    check_vgm("gb", {0x80: 4194304}, gbw, [65536 / (2048 - 1899), 131072 / (2048 - 1600)])
    pce = w(0xB9, 1, 0xFF) + w(0xB9, 0, 0) + w(0xB9, 4, 0x40) + w(0xB9, 4, 0)
    pce += b"".join(w(0xB9, 6, 31 if i < 16 else 0) for i in range(32)) + w(0xB9, 2, 254) + w(0xB9, 3, 0) + w(0xB9, 5, 0xFF) + w(0xB9, 4, 0x9F)
    check_vgm("pce", {0xA4: 3579545}, pce, [3579545 / (32 * 254)])
    scc = b"".join(w(0xD2, 0, i, 0x7F if i < 16 else 0x80) for i in range(32)) + w(0xD2, 1, 0, 253) + w(0xD2, 1, 1, 0) + w(0xD2, 2, 0, 15) + w(0xD2, 3, 0, 1)
    check_vgm("scc", {0x9C: 1789772}, scc, [1789772 / (16 * 254)])
    # SCC+ (K052539) has a waveform per channel, written to port 4.
    sccp = b"".join(w(0xD2, 4, 128 + i, 0x7F if i < 16 else 0x80) for i in range(32)) + w(0xD2, 1, 8, 253) + w(0xD2, 1, 9, 0) + w(0xD2, 2, 4, 15) + w(0xD2, 3, 0, 0x10)
    check_vgm("scc-plus", {0x9C: 1789772 | 0x80000000}, sccp, [1789772 / (16 * 254)])
    fds = w(0xB4, 0x3F, 0x83) + w(0xB4, 0x29, 0x80) + b"".join(w(0xB4, 0x40 + i, 63 if i < 32 else 0) for i in range(64))
    fds += w(0xB4, 0x29, 0) + w(0xB4, 0x27, 0x80) + w(0xB4, 0x20, 0x80 | 32) + w(0xB4, 0x22, 1031 & 255) + w(0xB4, 0x23, 1031 >> 8)
    check_vgm("fds", {0x84: 1789772 | 0x80000000}, fds, [1789772 * 1031 / (65536 * 64)])
    # OPL3 4-operator voice: channels 1 and 4 of port 0 as one FM-AM voice.
    op4 = w(0x5F, 0x05, 1) + w(0x5F, 0x04, 1)
    for o, tl in ((0x00, 0x3F), (0x03, 0x00), (0x08, 0x3F), (0x0B, 0x00)):
        op4 += w(0x5E, 0x20 + o, 0x21) + w(0x5E, 0x40 + o, tl) + w(0x5E, 0x60 + o, 0xF0) + w(0x5E, 0x80 + o, 0x0F)
    op4 += w(0x5E, 0xC0, 0x30) + w(0x5E, 0xC3, 0x31) + w(0x5E, 0xA0, 0x44) + w(0x5E, 0xB0, 0x32)
    check_vgm("opl3-4op", {0x5C: 14318180}, op4, [14318180 * 0x244 / (288 * 2 ** 16)])
    # YM2612 channel 3 special mode: operator 1 and operator 4 at their own pitches.
    ch3 = w(0x52, 0x27, 0x40) + w(0x52, 0xB2, 0x07) + w(0x52, 0xB6, 0xC0)
    for op in range(4):
        r = op * 4 + 2
        ch3 += w(0x52, 0x30 + r, 1) + w(0x52, 0x40 + r, 0 if op in (0, 3) else 0x7F) + w(0x52, 0x50 + r, 0x1F) + w(0x52, 0x80 + r, 0x0F)
    ch3 += w(0x52, 0xAD, (4 << 3) | (1300 >> 8)) + w(0x52, 0xA9, 1300 & 255) + w(0x52, 0xA6, (4 << 3) | (1038 >> 8)) + w(0x52, 0xA2, 1038 & 255) + w(0x52, 0x28, 0x92)
    check_vgm("opn-ch3", {0x2C: 7670453}, ch3, [7670453 * f / (144 * 2 ** 17) for f in (1038, 1300)])
    # CSM mode: timer A (N = 924) keys channel 3's operators 532.7 times a second.
    csm = w(0x52, 0xB2, 0x07) + w(0x52, 0xB6, 0xC0)
    for op in range(4):
        r = op * 4 + 2
        csm += w(0x52, 0x30 + r, 1) + w(0x52, 0x40 + r, 0) + w(0x52, 0x50 + r, 0x1F) + w(0x52, 0x60 + r, 0x0A) + w(0x52, 0x80 + r, 0x0F)
    for lo, hi in ((0xA9, 0xAD), (0xAA, 0xAE), (0xA8, 0xAC), (0xA2, 0xA6)):
        csm += w(0x52, hi, (4 << 3) | (1038 >> 8)) + w(0x52, lo, 1038 & 255)
    csm += w(0x52, 0x24, 924 >> 2) + w(0x52, 0x25, 924 & 3) + w(0x52, 0x27, 0x81)
    (work / "dec-csm.vgm").write_bytes(vgm_file({0x2C: 7670453}, csm, 2))
    run(work / "dec-csm.vgm", work / "dec-csm-back.vgm")
    back = (work / "dec-csm-back.vgm").read_bytes()
    regs = {}
    for i in range(0x100, len(back) - 2):
        if back[i] == 0x52 and back[i + 1] in (0x24, 0x25, 0x27):
            regs.setdefault(back[i + 1], []).append(back[i + 2])
    assert any(v & 0xC1 == 0x81 for v in regs.get(0x27, [])), ("CSM mode", regs.get(0x27))
    timer = (regs[0x24][-1] << 2) | (regs[0x25][-1] & 3)
    assert abs(timer - 924) <= 1, ("CSM timer", timer)

    # Sample chips: a ROM or RAM sine of 32 samples per cycle.
    spcm = rom_block(0x80, sine_cycles(8, 32, signed=False), 0x80000)
    for reg, val in ((0x86, 1), (0x84, 0), (0x85, 0), (0x04, 0), (0x05, 0), (0x06, 0), (0x07, 0x80), (0x02, 0x7F), (0x03, 0x7F), (0x86, 0)):
        spcm += w(0xC0, reg, 0, val)
    check_vgm("segapcm", {0x38: 4000000}, spcm, [4000000 / 128 * 0x80 / 256 / 32])
    rf = bytes([0x67, 0x66, 0xC0]) + struct.pack("<I", 2 + 257) + struct.pack("<H", 0)
    rf += bytes(((v & 0x7F) | 0x80) if v >= 0 else (-v & 0x7F) for v in (round(100 * math.sin(2 * math.pi * i / 32)) for i in range(256))) + b"\xFF"
    rf += w(0xB0, 0x07, 0xC0) + w(0xB0, 0, 0xFF) + w(0xB0, 1, 0xFF) + w(0xB0, 2, 0) + w(0xB0, 3, 8) + w(0xB0, 4, 0) + w(0xB0, 5, 0) + w(0xB0, 6, 0) + w(0xB0, 8, 0xFE)
    check_vgm("rf5c68", {0x40: 12500000}, rf, [12500000 / 384 / 32])
    ymz = rom_block(0x86, sine_cycles(64, 32), 0x10000) + w(0x5D, 0xFF, 0xC0)
    for reg, val in ((0x00, 127), (0x02, 0xFF), (0x03, 8), (0x20, 0), (0x40, 0), (0x60, 0), (0x21, 0), (0x41, 0), (0x61, 0), (0x22, 0), (0x42, 8), (0x62, 0), (0x23, 0), (0x43, 8), (0x63, 0), (0x01, 0xD0)):
        ymz += w(0x5D, reg, val)
    check_vgm("ymz280b", {0x68: 16934400}, ymz, [16934400 / 384 * 128 / 256 / 32])
    c140 = rom_block(0x8D, sine_cycles(64, 32), 0x80000)
    for reg, val in ((0, 0xFF), (1, 0xFF), (2, 0x80), (3, 0), (4, 0), (6, 0), (7, 0), (8, 0x08), (9, 0), (10, 0), (11, 0), (5, 0x90)):
        c140 += w(0xD4, 0, reg, val)
    check_vgm("c140", {0xA8: 12288000}, c140, [12288000 / 288 * 0x8000 / 65536 / 32])
    qs = rom_block(0x8F, sine_cycles(64, 32), 0x10000)
    for reg, val in ((0x78, 0), (0x02, 0x1000), (0x04, 2048), (0x05, 2048), (0x06, 0x0FF0), (0x80, 0x120), (0x01, 0)):
        qs += w(0xC4, val >> 8, val & 0xFF, reg)
    check_vgm("qsound", {0xB4: 60000000}, qs, [60000000 / 2496 / 32])
    # QSound ADPCM voice 2: a square of 8 nibbles +4 and 8 nibbles -5 at the
    # fixed rate of clock / 2496 / 3.
    qsa = rom_block(0x8F, bytes([0x44] * 4 + [0xBB] * 4) * 1500, 0x10000)
    for reg, val in ((0xD2, 0), (0xD3, 12000), (0xD4, 0x8000), (0xD5, 0x0FF0), (0x92, 0x120), (0xD8, 1)):
        qsa += w(0xC4, val >> 8, val & 0xFF, reg)
    check_vgm("qsound-adpcm", {0xB4: 60000000}, qsa, [60000000 / 2496 / 3 / 16])
    header = bytes([0, 1, 0, 0, 0, 0xFF, 0x00, 0, 0xF0, 0x00, 0x0F, 0]).ljust(256, b"\0")
    mpcm = rom_block(0x89, header + sine_cycles(8, 32), 0x10000)
    for reg, val in ((0, 0), (5, 1), (2, 0), (3, 0x10), (1, 0), (4, 0x80)):
        mpcm += w(0xB5, 1, 0) + w(0xB5, 2, reg) + w(0xB5, 0, val)
    check_vgm("multipcm", {0x88: 8053975}, mpcm, [8053975 / 180 / 32])

    # OKI ADPCM: a sine encoded at the chip's 7576 Hz rate, 16 samples a cycle.
    steps = [16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230,
             253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552]
    pred, index, nibbles = 0, 0, []
    for i in range(7576 * 3):
        target = round(1200 * math.sin(2 * math.pi * i / 16))
        step = steps[index]
        diff = target - pred
        code = 8 if diff < 0 else 0
        diff = abs(diff)
        delta = step >> 3
        for bit, part in ((4, step), (2, step >> 1), (1, step >> 2)):
            if diff >= part:
                code |= bit
                diff -= part
                delta += part
        pred = max(-2048, min(2047, pred - delta if code & 8 else pred + delta))
        index = max(0, min(48, index + [-1, -1, -1, -1, 2, 4, 6, 8][code & 7]))
        nibbles.append(code)
    adpcm = bytes((nibbles[i] << 4) | nibbles[i + 1] for i in range(0, len(nibbles) - 1, 2))
    table = bytearray(0x400)
    table[8:14] = bytes([0, 4, 0]) + (0x400 + len(adpcm) - 1).to_bytes(3, "big")
    oki = rom_block(0x8B, bytes(table) + adpcm, 0x40000) + w(0xB8, 0, 0x81) + w(0xB8, 0, 0x10)
    check_vgm("okim6295", {0x98: 1000000 | 0x80000000}, oki, [1000000 / 132 / 16])

    # Direct DAC writes become sampled notes: 400 Hz at 8 kHz.
    def dac(cmd_prefix, value, count=24000):
        out = bytearray()
        for i in range(count):
            out += cmd_prefix + bytes([value(math.sin(2 * math.pi * i / 20))])
            out += bytes([0x70 + (4 if i % 2 else 5)])
        return bytes(out)
    check_vgm("ym2612-dac", {0x2C: 7670453}, w(0x52, 0x2B, 0x80) + w(0x52, 0xB6, 0xC0) + dac(b"\x52\x2A", lambda s: 128 + round(100 * s)), [400])
    check_vgm("nes-pcm", {0x84: 1789772}, dac(b"\xB4\x11", lambda s: 64 + round(50 * s)), [400])
    dda = w(0xB9, 1, 0xFF) + w(0xB9, 0, 0) + w(0xB9, 5, 0xFF) + w(0xB9, 4, 0xDF)
    check_vgm("pce-dda", {0xA4: 3579545}, dda + dac(b"\xB9\x06", lambda s: 16 + round(12 * s)), [400])

    # Rhythm modes become Furnace's drum systems; their VGMs key the drums.
    opll = w(0x51, 0x16, 0x20) + w(0x51, 0x26, 0x05) + w(0x51, 0x36, 0x00) + w(0x51, 0x0E, 0x20) + w(0x51, 0x0E, 0x30)
    (work / "dec-opll.vgm").write_bytes(vgm_file({0x10: 3579545}, opll, 2))
    run(work / "dec-opll.vgm", work / "dec-opll-back.vgm")
    back = (work / "dec-opll-back.vgm").read_bytes()
    assert any(back[i] == 0x51 and back[i + 1] == 0x0E and back[i + 2] & 0x30 == 0x30 for i in range(0x100, len(back) - 2)), "OPLL kick"
    opl = w(0x5A, 0x01, 0x20) + w(0x5A, 0xA6, 0x44) + w(0x5A, 0xB6, 0x0A) + w(0x5A, 0xBD, 0x20) + w(0x5A, 0xBD, 0x30)
    (work / "dec-opl.vgm").write_bytes(vgm_file({0x50: 3579545}, opl, 2))
    run(work / "dec-opl.vgm", work / "dec-opl-back.vgm")
    back = (work / "dec-opl-back.vgm").read_bytes()
    assert any(back[i] == 0x5A and back[i + 1] == 0xBD and back[i + 2] & 0x30 == 0x30 for i in range(0x100, len(back) - 2)), "OPL kick"
    opl3 = w(0x5F, 0x05, 1) + w(0x5E, 0x01, 0x20) + w(0x5E, 0xA6, 0x44) + w(0x5E, 0xB6, 0x0A) + w(0x5E, 0xC6, 0x30) + w(0x5E, 0xBD, 0x20) + w(0x5E, 0xBD, 0x30)
    (work / "dec-opl3.vgm").write_bytes(vgm_file({0x5C: 14318180}, opl3, 2))
    run(work / "dec-opl3.vgm", work / "dec-opl3-back.vgm")
    back = (work / "dec-opl3-back.vgm").read_bytes()
    assert any(back[i] == 0x5E and back[i + 1] == 0xBD and back[i + 2] & 0x30 == 0x30 for i in range(0x100, len(back) - 2)), "OPL3 kick"

    # C219 noise voices keep their noise mode (Furnace's 11xx).
    c219 = b"".join(w(0xD4, 0, reg, val) for reg, val in ((0, 0xFF), (1, 0xFF), (2, 0x40), (3, 0), (5, 0x94)))
    (work / "dec-c219.vgm").write_bytes(vgm_file({0xA8: 25056500}, c219, 2, {0x96: 2}))
    run(work / "dec-c219.vgm", work / "dec-c219-back.vgm", "--preview", work / "dec-c219.wav")
    back = (work / "dec-c219-back.vgm").read_bytes()
    assert any(back[i] == 0xD4 and back[i + 2] & 15 == 5 and back[i + 3] & 0x84 == 0x84 for i in range(0x100, len(back) - 3)), "C219 noise"
    rate, audio = read_wav(work / "dec-c219.wav")
    assert np.sqrt(np.mean(audio[rate // 2:rate] ** 2)) > 500, "C219 noise is silent"

    # YM2610 ADPCM-A and ADPCM-B keep their ROMs and key-ons.
    opnb = rom_block(0x82, bytes(range(256)) * 4, 0x10000) + rom_block(0x83, bytes(range(256)) * 4, 0x10000)
    opnb += w(0x59, 0x01, 0x3F) + w(0x59, 0x08, 0xDF) + w(0x59, 0x10, 0) + w(0x59, 0x18, 0) + w(0x59, 0x20, 3) + w(0x59, 0x28, 0) + w(0x59, 0x00, 0x01)
    opnb += w(0x58, 0x11, 0xC0) + w(0x58, 0x12, 0) + w(0x58, 0x13, 0) + w(0x58, 0x14, 3) + w(0x58, 0x15, 0) + w(0x58, 0x19, 0) + w(0x58, 0x1A, 0x80) + w(0x58, 0x1B, 0xFF) + w(0x58, 0x10, 0x80)
    (work / "dec-opnb.vgm").write_bytes(vgm_file({0x4C: 8000000}, opnb, 2))
    run(work / "dec-opnb.vgm", work / "dec-opnb-back.vgm")
    back = (work / "dec-opnb-back.vgm").read_bytes()
    kinds = {back[i + 2] for i in range(0x100, len(back) - 2) if back[i] == 0x67 and back[i + 1] == 0x66}
    assert {0x82, 0x83} <= kinds, ("YM2610 ROMs", kinds)

    # A voice whose RAM is rewritten while it plays becomes a recording.
    ring = bytes([0x67, 0x66, 0xC0]) + struct.pack("<I", 2 + 1025) + struct.pack("<H", 0) + bytes([0x90] * 1024) + b"\xFF"
    ring += w(0xB0, 0x07, 0xC0) + w(0xB0, 0, 0xFF) + w(0xB0, 1, 0xFF) + w(0xB0, 3, 8) + w(0xB0, 6, 0) + w(0xB0, 8, 0xFE) + w(0xB0, 0x07, 0x80)
    for k in range(40):
        ring += bytes([0x61]) + struct.pack("<H", 1400) + bytes([0x67, 0x66, 0xC0]) + struct.pack("<I", 2 + 512) + struct.pack("<H", 512 * (k % 2))
        ring += bytes(((k * 7 + i) % 100) | 0x80 for i in range(512))
    (work / "dec-stream.vgm").write_bytes(vgm_file({0x40: 12500000}, ring, 0.5))
    err = run(work / "dec-stream.vgm", work / "dec-stream.fur")
    assert "streamed into RAM" in err, err
    print("VGM chip decoding passed.")
print("Chip tests passed.")
