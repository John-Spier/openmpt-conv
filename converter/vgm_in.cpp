// VGM input. The register writes of each supported chip are decoded into
// notes, pitch, volume and instruments, sampled once per tick, and written as a
// Furnace song on the same chips. The rest of the converter treats the result
// like any Furnace module: keep the chips, or play it and convert it to other
// chips, tracker formats or MIDI.
//
// Register layouts and frequency formulas follow the chip datasheets and
// vgm-conv by Mitsutaka Okazaki (https://github.com/digital-sound-antiques/vgm-conv,
// ISC license), which converts VGM files between chips at register level.
#include "timeline.h"
#include "vgm_chip.h"

#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>

namespace conv
{
namespace
{
using namespace vgm;

std::string Inflate(const std::string &data)
{
	z_stream z{};
	if(inflateInit2(&z, 16 + MAX_WBITS) != Z_OK) return {};
	z.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(data.data()));
	z.avail_in = static_cast<uInt>(data.size());
	std::string out;
	char buf[65536];
	int ret;
	do
	{
		z.next_out = reinterpret_cast<Bytef *>(buf);
		z.avail_out = sizeof(buf);
		ret = inflate(&z, Z_NO_FLUSH);
		if(ret != Z_OK && ret != Z_STREAM_END) break;
		out.append(buf, sizeof(buf) - z.avail_out);
		if(out.size() > (256u << 20)) break;
	} while(ret != Z_STREAM_END);
	inflateEnd(&z);
	return out;
}

std::string Unpack(const std::string &data)
{
	if(data.size() >= 4 && data.compare(0, 4, "Vgm ") == 0) return data;
	if(data.size() >= 2 && static_cast<unsigned char>(data[0]) == 0x1F && static_cast<unsigned char>(data[1]) == 0x8B)
	{
		auto raw = Inflate(data);
		if(raw.size() >= 4 && raw.compare(0, 4, "Vgm ") == 0) return raw;
	}
	return {};
}

uint32_t U32(const std::string &d, size_t o) { return o + 4 <= d.size() ? uint32_t(uint8_t(d[o])) | uint32_t(uint8_t(d[o + 1])) << 8 | uint32_t(uint8_t(d[o + 2])) << 16 | uint32_t(uint8_t(d[o + 3])) << 24 : 0; }
uint16_t U16(const std::string &d, size_t o) { return o + 2 <= d.size() ? uint16_t(uint8_t(d[o]) | uint8_t(d[o + 1]) << 8) : 0; }

// AY-3-8910 and the SSG part of OPN chips.
struct SSG
{
	uint8_t r[16]{};
	bool envWritten = false;
	bool on[3]{};
	double div = 16;  // clock divider per tone period unit
	void Write(int reg, int value)
	{
		r[reg & 15] = static_cast<uint8_t>(value);
		if((reg & 15) == 13) envWritten = true;
	}
	void Snapshot(double clock, ChanTick *out, int insIndex)
	{
		for(int i = 0; i < 3; ++i)
		{
			auto &t = out[i];
			const int tp = std::max(1, r[2 * i] | ((r[2 * i + 1] & 15) << 8));
			const bool tone = !((r[7] >> i) & 1), noise = !((r[7] >> (i + 3)) & 1);
			const bool env = (r[8 + i] & 0x10) != 0;
			const int vol = env ? 15 : (r[8 + i] & 15);
			t.on = (tone || noise) && vol > 0;
			t.trigger = t.on && (!on[i] || (env && envWritten));
			on[i] = t.on;
			t.hz = clock / (div * tp);
			t.vol = vol;
			t.ins = insIndex;
			t.mode = (tone ? 1 : 0) | (noise ? 2 : 0) | (env ? 4 : 0);
			t.noiseFreq = r[6] & 31;
			if(env)
			{
				t.envShape = r[13] & 15;
				t.envPeriod = r[11] | (r[12] << 8);
			}
		}
		envWritten = false;
	}
};

// A Furnace system whose ticks another decoder writes (FDS of the NES APU).
struct SideChannel final : Chip
{
	void Write(int, int, int) override {}
	void Snapshot(std::vector<ChanTick> &, Instruments &) override {}
};

struct AY8910 final : Chip
{
	SSG ssg;
	void Write(int, int reg, int value) override { ssg.Write(reg, value); }
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		const int i = ins.Get("ay", [] { auto *x = new DivInstrument; x->type = DIV_INS_AY; x->name = "AY"; return x; });
		ssg.Snapshot(clock, &out[first], i);
	}
};

struct SN76489 final : Chip
{
	int tone[3]{1, 1, 1}, att[4]{15, 15, 15, 15}, noise = 0, latch = 0;
	bool latchVol = false, noiseWritten = false, wasOn[4]{};
	int stereo = 0xFF;
	void Write(int port, int, int v) override
	{
		if(port == 1)
		{
			stereo = v;  // Game Gear stereo
			return;
		}
		if(v & 0x80)
		{
			latch = (v >> 5) & 3;
			latchVol = (v & 0x10) != 0;
			if(latchVol)
				att[latch] = v & 15;
			else if(latch < 3)
				tone[latch] = (tone[latch] & 0x3F0) | (v & 15);
			else
			{
				noise = v & 7;
				noiseWritten = true;
			}
		} else if(latchVol)
			att[latch] = v & 15;
		else if(latch < 3)
			tone[latch] = (tone[latch] & 15) | ((v & 0x3F) << 4);
		else
		{
			noise = v & 7;
			noiseWritten = true;
		}
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		const int i = ins.Get("sn", [] { auto *x = new DivInstrument; x->type = DIV_INS_STD; x->name = "PSG"; return x; });
		for(int c = 0; c < 4; ++c)
		{
			auto &t = out[first + c];
			t.on = att[c] < 15;
			t.trigger = t.on && (!wasOn[c] || (c == 3 && noiseWritten));
			wasOn[c] = t.on;
			t.vol = 15 - att[c];
			t.ins = i;
			const bool l = (stereo >> (c + 4)) & 1, r = (stereo >> c) & 1;
			t.pan = l == r ? 128 : (l ? 0 : 255);
			if(!l && !r) t.on = false;
			const int n = c < 3 ? tone[c] : tone[2];
			t.hz = clock / (32.0 * (n ? n : 1024));
			if(c == 3)
			{
				// Furnace mode: x=1 takes the period from tone 3, y=1 is white noise.
				const int rate = noise & 3;
				t.mode = (rate == 3 ? 0x10 : 0) | ((noise & 4) ? 1 : 0);
				if(rate < 3) t.note = noteC4 + 2 - rate;  // Furnace maps note % 12 to the preset rates
			}
		}
		noiseWritten = false;
	}
};

// OPN-family FM part. YM2612 also has the DAC on channel 6.
struct OPN : Chip
{
	uint8_t r[2][256]{};
	int curIns[6]{-1, -1, -1, -1, -1, -1};
	int key[6]{};
	bool edge[6]{};
	int fmChannels = 6, ssgFirst = -1;
	double fmDiv = 144;
	bool stereo = true;
	SSG ssg;
	bool dacEnabled = false;
	// YM2608: rhythm unit and ADPCM-B; YM2610: ADPCM-A and ADPCM-B. Furnace
	// puts the six rhythm or ADPCM-A channels at 9-14 and ADPCM-B at 15.
	bool ym2608 = false, ym2610 = false;
	std::unique_ptr<Chip> adpcmA, adpcmB;
	// Channel 3 special mode: Furnace's extended systems split FM 3 into four
	// operator channels, which moves every later channel up by ext = 3.
	int ext = 0;
	bool extEdge[4]{};
	int extIns = -1;
	int Index(int c) const { return c < 2 ? c : (c == 2 ? 2 : c + ext); }
	// CSM mode: timer A keys channel 3's operators on at each overflow.
	// Furnace's CSM systems are extended ones with a "CSM Timer" channel after
	// the FM channels, which moves the SSG, rhythm and ADPCM channels up once more.
	bool csm = false, csmWasOn = false;
	int After() const { return ext + (csm ? 1 : 0); }
	uint8_t rhythm[0x10]{};
	bool rhythmOn[6]{}, rhythmEdge[6]{};
	void Part(Chip &p, int offset)
	{
		p.time = time;
		p.clock = clock;
		p.first = first + offset;
	}
	void Memory(int type, uint32_t start, const uint8_t *data, size_t size, uint32_t total) override
	{
		Chip *p = type == 0x82 ? adpcmA.get() : adpcmB.get();
		if(p) p->Memory(type, start, data, size, total);
	}
	void Advance(double t) override
	{
		if(adpcmA) adpcmA->Advance(t);
		if(adpcmB) adpcmB->Advance(t);
	}
	void Write(int port, int reg, int v) override
	{
		if(port == 0 && reg < 0x10 && ssgFirst >= 0)
		{
			ssg.Write(reg, v);
			return;
		}
		if(ym2610 && port == 0 && reg >= 0x10 && reg < 0x1D && adpcmB)
		{
			Part(*adpcmB, 15 + After());
			adpcmB->Write(0, reg - 0x10, v);
			return;
		}
		if(ym2610 && port == 1 && reg < 0x30 && adpcmA)
		{
			Part(*adpcmA, 9 + After());
			adpcmA->Write(0, reg, v);
			return;
		}
		if(ym2608 && port == 1 && reg < 0x11 && adpcmB)
		{
			Part(*adpcmB, 15 + After());
			adpcmB->Write(0, reg, v);
			return;
		}
		if(ym2608 && port == 0 && reg >= 0x10 && reg < 0x20)
		{
			rhythm[reg - 0x10] = static_cast<uint8_t>(v);
			if(reg == 0x10)
				for(int i = 0; i < 6; ++i)
					if((v >> i) & 1)
					{
						rhythmOn[i] = !(v & 0x80);
						rhythmEdge[i] = rhythmOn[i];
					}
			return;
		}
		r[port & 1][reg & 0xFF] = static_cast<uint8_t>(v);
		if(port == 0 && reg == 0x28)
		{
			int c = v & 3;
			if(c == 3) return;
			if(v & 4) c += 3;
			if(c >= fmChannels) return;
			const int mask = (v >> 4) & 15;
			if(mask && !key[c]) edge[c] = true;
			if(c == 2)
				for(int k = 0; k < 4; ++k)
					if(((mask >> k) & 1) && !((key[c] >> k) & 1)) extEdge[k] = true;
			key[c] = mask;
		}
		if(port == 0 && reg == 0x2B) dacEnabled = (v & 0x80) != 0;
	}
	static int DT(int reg)
	{
		static constexpr int inv[8] = {3, 4, 5, 6, 7, 2, 1, 0};
		return inv[reg & 7];
	}
	// FM 3 as four operator channels. In special mode each operator has its
	// own frequency and key; otherwise all four play channel 3's note.
	void Extended(std::vector<ChanTick> &out, Instruments &ins)
	{
		const auto *p = r[0];
		const int n = 2;
		// Bits 7-6 of 0x27: 01 and 11 special mode, 10 CSM (special mode too).
		const bool special = (p[0x27] & 0xC0) != 0;
		const bool csmOn = csm && (p[0x27] & 0xC0) == 0x80 && (p[0x27] & 1);
		const bool csmStart = csmOn && !csmWasOn;
		csmWasOn = csmOn;
		const int alg = p[0xB0 + n] & 7, fb = (p[0xB0 + n] >> 3) & 7;
		const int lr = stereo ? p[0xB4 + n] >> 6 : 3;
		bool anyEdge = edge[2] || csmStart;
		for(bool e : extEdge) anyEdge |= e;
		std::ostringstream patch;
		patch << "opnx" << alg << ',' << fb << ',' << int(stereo ? (p[0xB4 + n] & 0x37) : 0);
		for(int j = 0; j < 4; ++j)
		{
			const int o = j * 4 + n;
			patch << ':' << int(p[0x30 + o]) << ',' << int(p[0x40 + o] & 127) << ',' << int(p[0x50 + o]) << ',' << int(p[0x60 + o]) << ',' << int(p[0x70 + o]) << ',' << int(p[0x80 + o]) << ',' << int(p[0x90 + o] & 15);
		}
		// Operator levels stay in the patch; each operator channel plays at full volume.
		if(anyEdge || extIns < 0) extIns = ins.Get(patch.str(), [&] {
			auto *x = new DivInstrument;
			x->type = DIV_INS_FM;
			x->name = "OPN channel 3";
			auto &fm = x->fm;
			fm.ops = 4;
			fm.alg = static_cast<unsigned char>(alg);
			fm.fb = static_cast<unsigned char>(fb);
			fm.ams = static_cast<unsigned char>((p[0xB4 + n] >> 4) & 3);
			fm.fms = static_cast<unsigned char>(p[0xB4 + n] & 7);
			for(int j = 0; j < 4; ++j)
			{
				const int o = j * 4 + n;
				auto &op = fm.op[j];
				op = DivInstrumentFM::Operator();
				op.dt = static_cast<unsigned char>(DT(p[0x30 + o] >> 4));
				op.mult = p[0x30 + o] & 15;
				op.tl = p[0x40 + o] & 127;
				op.rs = p[0x50 + o] >> 6;
				op.ar = p[0x50 + o] & 31;
				op.am = p[0x60 + o] >> 7;
				op.dr = p[0x60 + o] & 31;
				op.d2r = p[0x70 + o] & 31;
				op.sl = p[0x80 + o] >> 4;
				op.rr = p[0x80 + o] & 15;
				op.ssgEnv = p[0x90 + o] & 15;
			}
			return x;
		});
		// Operator k's frequency registers in special mode (OP4 uses channel 3's).
		static constexpr int low[4] = {0xA9, 0xAA, 0xA8, 0xA2}, high[4] = {0xAD, 0xAE, 0xAC, 0xA6};
		for(int k = 0; k < 4; ++k)
		{
			auto &t = out[first + 2 + k];
			t = ChanTick{};
			t.fm = true;
			// In CSM mode the timer keys all four operators, so they play
			// while it runs; Furnace keys them the same way from the CSM channel.
			t.on = csmOn || (special ? ((key[2] >> k) & 1) || extEdge[k] : key[2] != 0 || edge[2]);
			t.trigger = csmOn ? csmStart : (special ? extEdge[k] : edge[2]);
			const int lo = special ? low[k] : 0xA2, hi = special ? high[k] : 0xA6;
			const int fnum = p[lo] | ((p[hi] & 7) << 8), block = (p[hi] >> 3) & 7;
			t.hz = fnum * clock / (fmDiv * double(1 << (21 - block)));
			t.pan = lr == 2 ? 0 : (lr == 1 ? 255 : 128);
			t.vol = 127;
			t.ins = extIns;
		}
		if(csm)
		{
			// The CSM channel's note is timer A's overflow rate, one count per FM
			// sample: clock / (FM divider * (1024 - N)). Furnace's CSM pitch
			// table maps notes the same way tone notes are named, so no offset.
			auto &t = out[first + fmChannels + ext];
			t = ChanTick{};
			t.on = csmOn;
			t.trigger = csmStart;
			const int timerA = (p[0x24] << 2) | (p[0x25] & 3);
			t.hz = clock / (fmDiv * double(1024 - timerA));
			t.vol = 127;
			t.ins = extIns;
		}
		edge[2] = false;
		for(auto &e : extEdge) e = false;
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		static constexpr bool isOut[8][4] = {
			{false, false, false, true}, {false, false, false, true}, {false, false, false, true}, {false, false, false, true},
			{false, false, true, true}, {false, true, true, true}, {false, true, true, true}, {true, true, true, true}};
		if(ext) Extended(out, ins);
		for(int c = 0; c < fmChannels; ++c)
		{
			if(ext && c == 2) continue;
			auto &t = out[first + Index(c)];
			const auto *p = r[c / 3];
			const int n = c % 3;
			t.fm = true;
			t.on = key[c] != 0 || edge[c];
			t.trigger = edge[c];
			edge[c] = false;
			const int fnum = p[0xA0 + n] | ((p[0xA4 + n] & 7) << 8), block = (p[0xA4 + n] >> 3) & 7;
			t.hz = fnum * clock / (fmDiv * double(1 << (21 - block)));
			const int alg = p[0xB0 + n] & 7, fb = (p[0xB0 + n] >> 3) & 7;
			const int lr = stereo ? p[0xB4 + n] >> 6 : 3;
			t.pan = lr == 2 ? 0 : (lr == 1 ? 255 : 128);
			int minTL = 127;
			for(int j = 0; j < 4; ++j)
				if(isOut[alg][j]) minTL = std::min(minTL, p[0x40 + j * 4 + n] & 127);
			t.vol = 127 - minTL;
			std::ostringstream key;
			key << "opn" << alg << ',' << fb << ',' << int(stereo ? (p[0xB4 + n] & 0x37) : 0);
			for(int j = 0; j < 4; ++j)
			{
				const int o = j * 4 + n;
				const int tl = (p[0x40 + o] & 127) - (isOut[alg][j] ? minTL : 0);
				key << ':' << int(p[0x30 + o]) << ',' << tl << ',' << int(p[0x50 + o]) << ',' << int(p[0x60 + o]) << ',' << int(p[0x70 + o]) << ',' << int(p[0x80 + o]) << ',' << int(p[0x90 + o] & 15);
			}
			// Read the patch at key-on only; level changes between notes are volume.
			if(t.trigger || curIns[c] < 0) curIns[c] = ins.Get(key.str(), [&] {
				auto *x = new DivInstrument;
				x->type = DIV_INS_FM;
				x->name = "OPN";
				auto &fm = x->fm;
				fm.ops = 4;
				fm.alg = static_cast<unsigned char>(alg);
				fm.fb = static_cast<unsigned char>(fb);
				fm.ams = static_cast<unsigned char>((p[0xB4 + n] >> 4) & 3);
				fm.fms = static_cast<unsigned char>(p[0xB4 + n] & 7);
				for(int j = 0; j < 4; ++j)
				{
					const int o = j * 4 + n;
					auto &op = fm.op[j];
					op = DivInstrumentFM::Operator();
					op.dt = static_cast<unsigned char>(DT(p[0x30 + o] >> 4));
					op.mult = p[0x30 + o] & 15;
					op.tl = static_cast<unsigned char>((p[0x40 + o] & 127) - (isOut[alg][j] ? minTL : 0));
					op.rs = p[0x50 + o] >> 6;
					op.ar = p[0x50 + o] & 31;
					op.am = p[0x60 + o] >> 7;
					op.dr = p[0x60 + o] & 31;
					op.d2r = p[0x70 + o] & 31;
					op.sl = p[0x80 + o] >> 4;
					op.rr = p[0x80 + o] & 15;
					op.ssgEnv = p[0x90 + o] & 15;
				}
				return x;
			});
			t.ins = curIns[c];
		}
		if(ssgFirst >= 0)
		{
			const int i = ins.Get("ay", [] { auto *x = new DivInstrument; x->type = DIV_INS_AY; x->name = "SSG"; return x; });
			ssg.Snapshot(clock, &out[first + ssgFirst + After()], i);
		}
		if(adpcmA)
		{
			Part(*adpcmA, 9 + After());
			adpcmA->Snapshot(out, ins);
		}
		if(adpcmB)
		{
			Part(*adpcmB, 15 + After());
			adpcmB->Snapshot(out, ins);
		}
		if(ym2608)
		{
			// The rhythm unit plays drums from the chip's own ROM.
			const int i = ins.Get("opna rhythm", [] { auto *x = new DivInstrument; x->type = DIV_INS_ADPCMA; x->name = "Rhythm"; return x; });
			for(int k = 0; k < 6; ++k)
			{
				auto &t = out[first + 9 + After() + k];
				t = ChanTick{};
				t.on = rhythmOn[k];
				t.trigger = rhythmEdge[k];
				rhythmEdge[k] = false;
				t.note = noteC4;
				t.ins = i;
				t.vol = std::max(0, 31 - ((31 - (rhythm[8 + k] & 31)) + (63 - (rhythm[1] & 63))));
				const bool l = rhythm[8 + k] & 0x80, r = rhythm[8 + k] & 0x40;
				t.pan = l == r ? 128 : (l ? 0 : 255);
				if(!l && !r) t.on = false;
			}
		}
	}
};

struct OPM final : Chip
{
	uint8_t r[256]{};
	int curIns[8]{-1, -1, -1, -1, -1, -1, -1, -1};
	int key[8]{};
	bool edge[8]{};
	void Write(int, int reg, int v) override
	{
		r[reg & 0xFF] = static_cast<uint8_t>(v);
		if(reg == 0x08)
		{
			const int c = v & 7, mask = (v >> 3) & 15;
			if(mask && !key[c]) edge[c] = true;
			key[c] = mask;
		}
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		static constexpr int semitone[16] = {1, 2, 3, 3, 4, 5, 6, 6, 7, 8, 9, 9, 10, 11, 12, 12};  // C# = 1 ... C = 12
		static constexpr bool isOut[8][4] = {
			{false, false, false, true}, {false, false, false, true}, {false, false, false, true}, {false, false, false, true},
			{false, false, true, true}, {false, true, true, true}, {false, true, true, true}, {true, true, true, true}};
		for(int c = 0; c < 8; ++c)
		{
			auto &t = out[first + c];
			t.fm = true;
			t.on = key[c] != 0 || edge[c];
			t.trigger = edge[c];
			edge[c] = false;
			// KC: octave and note code, KF: 1/64 semitone. Octave 4, A is 440 Hz at 3.58 MHz.
			const int kc = r[0x28 + c];
			const double semis = ((kc >> 4) & 7) * 12.0 + semitone[kc & 15] - (4 * 12 + 9) + (r[0x30 + c] >> 2) / 64.0;
			t.hz = 440.0 * std::pow(2.0, semis / 12) * clock / 3579545.0;
			const int con = r[0x20 + c] & 7, fb = (r[0x20 + c] >> 3) & 7, rl = r[0x20 + c] >> 6;
			t.pan = rl == 1 ? 0 : (rl == 2 ? 255 : 128);  // bit 6 left, bit 7 right
			int minTL = 127;
			for(int j = 0; j < 4; ++j)
				if(isOut[con][j]) minTL = std::min(minTL, r[0x60 + j * 8 + c] & 127);
			t.vol = 127 - minTL;
			std::ostringstream key;
			key << "opm" << con << ',' << fb << ',' << int(r[0x38 + c]);
			for(int j = 0; j < 4; ++j)
			{
				const int o = j * 8 + c;
				const int tl = (r[0x60 + o] & 127) - (isOut[con][j] ? minTL : 0);
				key << ':' << int(r[0x40 + o]) << ',' << tl << ',' << int(r[0x80 + o]) << ',' << int(r[0xA0 + o]) << ',' << int(r[0xC0 + o]) << ',' << int(r[0xE0 + o]);
			}
			if(t.trigger || curIns[c] < 0) curIns[c] = ins.Get(key.str(), [&] {
				auto *x = new DivInstrument;
				x->type = DIV_INS_OPM;
				x->name = "OPM";
				auto &fm = x->fm;
				fm.ops = 4;
				fm.alg = static_cast<unsigned char>(con);
				fm.fb = static_cast<unsigned char>(fb);
				fm.fms = static_cast<unsigned char>((r[0x38 + c] >> 4) & 7);
				fm.ams = static_cast<unsigned char>(r[0x38 + c] & 3);
				for(int j = 0; j < 4; ++j)
				{
					const int o = j * 8 + c;
					auto &op = fm.op[j];
					op = DivInstrumentFM::Operator();
					op.dt = static_cast<unsigned char>(OPN::DT(r[0x40 + o] >> 4));
					op.mult = r[0x40 + o] & 15;
					op.tl = static_cast<unsigned char>((r[0x60 + o] & 127) - (isOut[con][j] ? minTL : 0));
					op.rs = r[0x80 + o] >> 6;
					op.ar = r[0x80 + o] & 31;
					op.am = r[0xA0 + o] >> 7;
					op.dr = r[0xA0 + o] & 31;
					op.dt2 = r[0xC0 + o] >> 6;
					op.d2r = r[0xC0 + o] & 31;
					op.sl = r[0xE0 + o] >> 4;
					op.rr = r[0xE0 + o] & 15;
				}
				return x;
			});
			t.ins = curIns[c];
		}
	}
};

// OPL, OPL2, Y8950 and OPL3 (2-operator channels).
struct OPL final : Chip
{
	uint8_t r[2][256]{};
	int curIns[18]{-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
	bool edge[18]{}, keyOn[18]{}, curFour[18]{};
	double div = 72;  // 288 for OPL3's 14.3 MHz clock
	bool opl3 = false, fourOpWarned = false;
	std::unique_ptr<Chip> adpcm;  // Y8950's DELTA-T ADPCM, Furnace channel 9 (11 with drums)
	// Rhythm mode: Furnace's drum variants put kick, snare, tom, top and hi-hat
	// at 6-10, or at 15-19 on the OPL3 after its other channels.
	bool drums = false, drumEdge[5]{};
	int Kick() const { return opl3 ? 15 : 6; }
	void Memory(int type, uint32_t start, const uint8_t *data, size_t size, uint32_t total) override
	{
		if(adpcm) adpcm->Memory(type, start, data, size, total);
	}
	void Advance(double t) override
	{
		if(adpcm) adpcm->Advance(t);
	}
	void Write(int port, int reg, int v) override
	{
		if(adpcm && port == 0 && reg >= 0x07 && reg <= 0x12)
		{
			adpcm->time = time;
			adpcm->clock = clock;
			adpcm->Write(0, reg - 0x07, v);
			return;
		}
		const uint8_t old = r[port & 1][reg & 0xFF];
		r[port & 1][reg & 0xFF] = static_cast<uint8_t>(v);
		if((reg & 0xF0) == 0xB0 && (reg & 15) < 9)
		{
			const int c = (port & 1) * 9 + (reg & 15);
			const bool on = (v & 0x20) != 0;
			if(on && !keyOn[c]) edge[c] = true;
			keyOn[c] = on;
		}
		if(reg == 0xBD && port == 0 && drums)
			for(int k = 0; k < 5; ++k)
			{
				const int bit = 0x10 >> k;
				if((v & 0x20) && (v & bit) && !((old & 0x20) && (old & bit))) drumEdge[k] = true;
			}
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		if(adpcm)
		{
			adpcm->time = time;
			adpcm->clock = clock;
			adpcm->first = first + (drums ? 11 : 9);
			adpcm->Snapshot(out, ins);
		}
		// Furnace orders OPL3 channels so 4-operator pairs are neighbours:
		// Furnace channel 2k uses chip channel A of a pair, 2k + 1 its partner.
		static constexpr int opl3Order[18] = {0, 3, 1, 4, 2, 5, 9, 12, 10, 13, 11, 14, 15, 16, 17, 6, 7, 8};
		const int fourOpMask = opl3 && (r[1][0x05] & 1) ? (r[1][0x04] & 0x3F) : 0;  // only in OPL3 mode
		auto fillOp = [&](DivInstrumentFM::Operator &op, const uint8_t *p, int o, int tl) {
			op = DivInstrumentFM::Operator();
			op.am = p[0x20 + o] >> 7;
			op.vib = (p[0x20 + o] >> 6) & 1;
			op.sus = (p[0x20 + o] >> 5) & 1;
			op.ksr = (p[0x20 + o] >> 4) & 1;
			op.mult = p[0x20 + o] & 15;
			op.ksl = p[0x40 + o] >> 6;
			op.tl = static_cast<unsigned char>(tl);
			op.ar = p[0x60 + o] >> 4;
			op.dr = p[0x60 + o] & 15;
			op.sl = p[0x80 + o] >> 4;
			op.rr = p[0x80 + o] & 15;
			op.ws = p[0xE0 + o] & 7;
		};
		const int count = std::min(channels, (opl3 ? 18 : 9) - (drums ? 2 : 0));
		for(int fc = 0; fc < count; ++fc)
		{
			auto &t = out[first + fc];
			const int c = opl3 ? opl3Order[fc] : fc;
			const auto *p = r[c / 9];
			const int n = c % 9, mod = (n % 3) + (n / 3) * 8, car = mod + 3;
			// 4-operator pairs: channels 0-2 with 3-5 of each port.
			const int pair = opl3 && fc < 12 ? (c / 9) * 3 + (n % 3) : -1;
			const bool fourOp = pair >= 0 && n < 6 && ((fourOpMask >> pair) & 1);
			t = ChanTick{};
			t.fm = true;
			if(fourOp && n >= 3)
			{
				// The partner channel is part of the 4-operator voice.
				edge[c] = false;
				continue;
			}
			t.on = keyOn[c] || edge[c];
			t.trigger = edge[c];
			edge[c] = false;
			const int fnum = p[0xA0 + n] | ((p[0xB0 + n] & 3) << 8), block = (p[0xB0 + n] >> 2) & 7;
			t.hz = fnum * clock / (div * double(1 << (20 - block)));
			if(opl3)
			{
				const bool l = p[0xC0 + n] & 0x10, rr = p[0xC0 + n] & 0x20;
				t.pan = l == rr ? 128 : (l ? 0 : 255);
			}
			std::ostringstream key;
			if(fourOp)
			{
				const int n2 = n + 3, mod2 = mod + 8, car2 = mod2 + 3;  // partner: three channels up
				const int alg = (p[0xC0 + n] & 1) | ((p[0xC0 + n2] & 1) << 1);
				const int fb = (p[0xC0 + n] >> 1) & 7;
				static constexpr bool isOut[4][4] = {{false, false, false, true}, {true, false, false, true}, {false, true, false, true}, {true, false, true, true}};
				const int ops[4] = {mod, car, mod2, car2};
				int minTL = 63;
				for(int j = 0; j < 4; ++j)
					if(isOut[alg][j]) minTL = std::min(minTL, p[0x40 + ops[j]] & 63);
				t.vol = 63 - minTL;
				key << "opl4op" << alg << ',' << fb;
				for(int j = 0; j < 4; ++j)
				{
					const int o = ops[j];
					key << ':' << int(p[0x20 + o]) << ',' << int(p[0x40 + o] >> 6) << ',' << (p[0x40 + o] & 63) - (isOut[alg][j] ? minTL : 0) << ',' << int(p[0x60 + o]) << ',' << int(p[0x80 + o]) << ',' << int(p[0xE0 + o] & 7);
				}
				if(t.trigger || curIns[c] < 0 || !curFour[c]) curIns[c] = ins.Get(key.str(), [&] {
					auto *x = new DivInstrument;
					x->type = DIV_INS_OPL;
					x->name = "OPL3 4-op";
					x->fm.ops = 4;
					x->fm.alg = static_cast<unsigned char>(alg);
					x->fm.fb = static_cast<unsigned char>(fb);
					// Furnace stores 4-operator OPL operators in the order 1, 3, 2, 4.
					static constexpr int furnaceOp[4] = {0, 2, 1, 3};
					for(int j = 0; j < 4; ++j) fillOp(x->fm.op[furnaceOp[j]], p, ops[j], (p[0x40 + ops[j]] & 63) - (isOut[alg][j] ? minTL : 0));
					return x;
				});
				curFour[c] = true;
				t.ins = curIns[c];
				continue;
			}
			const int con = p[0xC0 + n] & 1, fb = (p[0xC0 + n] >> 1) & 7;
			int minTL = p[0x40 + car] & 63;
			if(con) minTL = std::min(minTL, p[0x40 + mod] & 63);
			t.vol = 63 - minTL;
			auto tlOf = [&](int o, bool output) { return (p[0x40 + o] & 63) - (output ? minTL : 0); };
			key << "opl" << con << ',' << fb;
			for(int o : {mod, car})
				key << ':' << int(p[0x20 + o]) << ',' << int(p[0x40 + o] >> 6) << ',' << tlOf(o, o == car || con) << ',' << int(p[0x60 + o]) << ',' << int(p[0x80 + o]) << ',' << int(p[0xE0 + o] & 7);
			if(t.trigger || curIns[c] < 0 || curFour[c]) curIns[c] = ins.Get(key.str(), [&] {
				auto *x = new DivInstrument;
				x->type = DIV_INS_OPL;
				x->name = "OPL";
				auto &fm = x->fm;
				fm.ops = 2;
				fm.alg = static_cast<unsigned char>(con);
				fm.fb = static_cast<unsigned char>(fb);
				fillOp(fm.op[0], p, mod, tlOf(mod, con != 0));
				fillOp(fm.op[1], p, car, tlOf(car, true));
				return x;
			});
			curFour[c] = false;
			t.ins = curIns[c];
		}
		if(!drums) return;
		// Rhythm mode: the kick is channel 7's two operators, keyed by 0xBD.
		const uint8_t bd = r[0][0xBD];
		const bool rhythmOn = bd & 0x20;
		{
			auto &t = out[first + Kick()];
			t.on = rhythmOn && (bd & 0x10);
			t.trigger = t.on && drumEdge[0];
		}
		// Snare, tom, top and hi-hat are single operators of channels 8 and 9.
		static constexpr int slot[4] = {0x14, 0x12, 0x15, 0x11}, source[4] = {7, 8, 8, 7};
		static constexpr const char *names[4] = {"snare", "tom", "top", "hi-hat"};
		for(int k = 0; k < 4; ++k)
		{
			auto &t = out[first + Kick() + 1 + k];
			t = ChanTick{};
			const auto *p = r[0];
			const int o = slot[k], n = source[k];
			t.fm = true;
			t.on = rhythmOn && (bd & (0x08 >> k));
			t.trigger = t.on && drumEdge[k + 1];
			const int fnum = p[0xA0 + n] | ((p[0xB0 + n] & 3) << 8), block = (p[0xB0 + n] >> 2) & 7;
			t.hz = fnum * clock / (div * double(1 << (20 - block)));
			t.vol = 63 - (p[0x40 + o] & 63);
			std::ostringstream key;
			key << "opldrum" << k << ':' << int(p[0x20 + o]) << ',' << int(p[0x40 + o] >> 6) << ',' << int(p[0x60 + o]) << ',' << int(p[0x80 + o]) << ',' << int(p[0xE0 + o] & 7);
			t.ins = ins.Get(key.str(), [&] {
				auto *x = new DivInstrument;
				x->type = DIV_INS_OPL;
				x->name = std::string("OPL ") + names[k];
				auto &op = x->fm.op[0];
				op = DivInstrumentFM::Operator();
				op.am = p[0x20 + o] >> 7;
				op.vib = (p[0x20 + o] >> 6) & 1;
				op.sus = (p[0x20 + o] >> 5) & 1;
				op.ksr = (p[0x20 + o] >> 4) & 1;
				op.mult = p[0x20 + o] & 15;
				op.ksl = p[0x40 + o] >> 6;
				op.tl = 0;
				op.ar = p[0x60 + o] >> 4;
				op.dr = p[0x60 + o] & 15;
				op.sl = p[0x80 + o] >> 4;
				op.rr = p[0x80 + o] & 15;
				op.ws = p[0xE0 + o] & 7;
				x->fm.ops = 2;
				return x;
			});
		}
		for(auto &e : drumEdge) e = false;
	}
};

struct OPLL final : Chip
{
	uint8_t r[64]{};
	bool edge[9]{}, keyOn[9]{}, rhythmWarned = false;
	// Rhythm mode (Furnace's OPLL with drums: kick, snare, tom, top, hi-hat at 6-10).
	bool drums = false, drumEdge[5]{};
	void Write(int, int reg, int v) override
	{
		if((reg & 63) == 0x0E && drums)
			for(int k = 0; k < 5; ++k)
			{
				const int bit = 0x10 >> k;
				if((v & 0x20) && (v & bit) && !((r[0x0E] & 0x20) && (r[0x0E] & bit))) drumEdge[k] = true;
			}
		r[reg & 63] = static_cast<uint8_t>(v);
		if(reg >= 0x20 && reg <= 0x28)
		{
			const int c = reg - 0x20;
			const bool on = (v & 0x10) != 0;
			if(on && !keyOn[c]) edge[c] = true;
			keyOn[c] = on;
		}

	}
	double Hz(int c) const
	{
		const int fnum = r[0x10 + c] | ((r[0x20 + c] & 1) << 8), block = (r[0x20 + c] >> 1) & 7;
		return fnum * clock / (72.0 * double(1 << (19 - block)));
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		if(drums)
		{
			// Kick on channel 7's frequency, snare and hi-hat on 8's, tom and top on 9's.
			static constexpr int source[5] = {6, 7, 8, 8, 7};
			const int volume[5] = {r[0x36] & 15, r[0x37] & 15, r[0x38] >> 4, r[0x38] & 15, r[0x37] >> 4};
			const int i = ins.Get("opll drums", [] {
				auto *x = new DivInstrument;
				x->type = DIV_INS_OPLL;
				x->name = "OPLL drums";
				x->fm.opllPreset = 0;
				x->fm.op[0] = DivInstrumentFM::Operator();
				x->fm.op[1] = DivInstrumentFM::Operator();
				x->fm.op[0].tl = 0;
				x->fm.op[1].tl = 0;
				return x;
			});
			for(int k = 0; k < 5; ++k)
			{
				auto &t = out[first + 6 + k];
				t = ChanTick{};
				t.fm = true;
				t.on = (r[0x0E] & 0x20) && (r[0x0E] & (0x10 >> k));
				t.trigger = t.on && drumEdge[k];
				drumEdge[k] = false;
				t.hz = Hz(source[k]);
				t.vol = 15 - volume[k];
				t.ins = i;
			}
		}
		for(int c = 0; c < std::min(drums ? 6 : 9, channels); ++c)
		{
			auto &t = out[first + c];
			t.fm = true;
			t.on = keyOn[c] || edge[c];
			t.trigger = edge[c];
			edge[c] = false;
			const int fnum = r[0x10 + c] | ((r[0x20 + c] & 1) << 8), block = (r[0x20 + c] >> 1) & 7;
			t.hz = fnum * clock / (72.0 * double(1 << (19 - block)));
			const int inst = r[0x30 + c] >> 4;
			t.vol = 15 - (r[0x30 + c] & 15);
			std::string key = "opll" + std::to_string(inst);
			if(inst == 0)
				for(int k = 0; k < 8; ++k) key += ',' + std::to_string(r[k]);
			t.ins = ins.Get(key, [&] {
				auto *x = new DivInstrument;
				x->type = DIV_INS_OPLL;
				x->name = inst ? "OPLL preset " + std::to_string(inst) : "OPLL custom";
				auto &fm = x->fm;
				fm.opllPreset = static_cast<unsigned char>(inst);
				fm.ops = 2;
				// Furnace scales OPLL volume by the carrier's level, which defaults to 48.
				fm.op[0] = DivInstrumentFM::Operator();
				fm.op[1] = DivInstrumentFM::Operator();
				fm.op[0].tl = 0;
				fm.op[1].tl = 0;
				if(inst == 0)
				{
					for(int j = 0; j < 2; ++j)
					{
						auto &op = fm.op[j];
						op = DivInstrumentFM::Operator();
						op.am = r[j] >> 7;
						op.vib = (r[j] >> 6) & 1;
						op.ssgEnv = (r[j] & 0x20) ? 8 : 0;
						op.ksr = (r[j] >> 4) & 1;
						op.mult = r[j] & 15;
						op.ar = r[4 + j] >> 4;
						op.dr = r[4 + j] & 15;
						op.sl = r[6 + j] >> 4;
						op.rr = r[6 + j] & 15;
					}
					fm.op[0].ksl = r[2] >> 6;
					fm.op[0].tl = r[2] & 63;
					fm.op[1].ksl = r[3] >> 6;
					fm.fms = (r[3] >> 4) & 1;
					fm.ams = (r[3] >> 3) & 1;
					fm.fb = r[3] & 7;
				}
				return x;
			});
		}
	}
};

// Envelope and length counter of an NES pulse or noise channel.
struct NESEnvelope
{
	int vol = 0, divider = 0, decay = 0;
	bool start = false;
	void Quarter(uint8_t r0)
	{
		if(start)
		{
			start = false;
			decay = 15;
			divider = r0 & 15;
		} else if(divider-- == 0)
		{
			divider = r0 & 15;
			if(decay) --decay;
			else if(r0 & 0x20) decay = 15;
		}
	}
	int Volume(uint8_t r0) const { return (r0 & 0x10) ? (r0 & 15) : decay; }
};

// NES 2A03 APU: pulse 1-2, triangle, noise and DPCM.
struct NESAPU final : Chip
{
	static constexpr uint8_t lengthTable[32] = {10, 254, 20, 2, 40, 4, 80, 6, 160, 8, 60, 10, 14, 12, 26, 14,
		12, 16, 24, 18, 48, 20, 96, 22, 192, 24, 72, 26, 16, 28, 32, 30};
	static constexpr int dmcRates[16] = {428, 380, 340, 320, 286, 254, 226, 214, 190, 160, 142, 128, 106, 84, 72, 54};
	uint8_t r[0x20]{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x0F};  // players unmute channels 1-4 at reset (libvgm, NSF)
	int length[4]{}, timer[2]{}, sweepDiv[2]{}, linear = 0;
	bool sweepReload[2]{}, linearReload = false, edge[5]{}, wasOn[4]{};
	NESEnvelope env[3];  // pulse 1, pulse 2, noise
	double frameTime = 0;
	int frameStep = 0;
	// Famicom Disk System: VGM registers 0x20-0x3E are $4080-$409E, 0x40-0x7F
	// the wave RAM. Furnace's FDS is a system of its own, at Furnace channel fds.
	int fds = -1;
	uint8_t fdsReg[0x20]{}, fdsWave[64]{}, fdsMod[32]{};
	int fdsModWrite = 0, fdsGain = 0;
	double fdsEnvTime = 0;
	bool fdsWasOn = false;
	// DPCM
	std::string *ram = nullptr;  // 64 KiB of APU memory from data blocks
	int dmcRemaining = 0;
	double dmcEnd = 0;
	std::map<std::pair<int, int>, int> dmcSamples;  // address, length -> instrument
	int dmcIns = -1;
	bool dmcOn = false;
	DacRecorder direct;  // $4011 writes

	void Advance(double t) override
	{
		// 4-step frame sequencer: quarter frames at 240 Hz, half frames at 120 Hz.
		while(frameTime + 1.0 / 240 <= t)
		{
			frameTime += 1.0 / 240;
			for(int c = 0; c < 3; ++c) env[c].Quarter(r[c == 2 ? 0x0C : c * 4]);
			if(linearReload)
				linear = r[8] & 0x7F;
			else if(linear)
				--linear;
			if(!(r[8] & 0x80)) linearReload = false;
			if(++frameStep & 1)
			{
				for(int c = 0; c < 4; ++c)
				{
					const bool halt = c == 2 ? (r[8] & 0x80) : (r[c * 4] & 0x20);
					if(length[c] && !halt) --length[c];
				}
				for(int c = 0; c < 2; ++c)
				{
					const uint8_t s = r[c * 4 + 1];
					const int shift = s & 7;
					if(sweepDiv[c] == 0 && (s & 0x80) && shift && timer[c] >= 8)
					{
						const int delta = timer[c] >> shift;
						const int target = (s & 8) ? timer[c] - delta - (c == 0 ? 1 : 0) : timer[c] + delta;
						if(target <= 0x7FF && target >= 8) timer[c] = target;
					}
					if(sweepDiv[c] == 0 || sweepReload[c])
					{
						sweepDiv[c] = (s >> 4) & 7;
						sweepReload[c] = false;
					} else
						--sweepDiv[c];
				}
			}
		}
	}
	void Write(int, int reg, int v) override
	{
		Advance(time);
		if(reg >= 0x20)
		{
			FdsWrite(reg, v);
			return;
		}
		r[reg] = static_cast<uint8_t>(v);
		const int c = reg / 4;
		switch(reg)
		{
			case 0x01: case 0x05: sweepReload[c] = true; break;
			case 0x11: direct.Add(time, static_cast<int16_t>(((v & 0x7F) - 64) * 512)); break;
			case 0x02: case 0x06: timer[c] = (timer[c] & 0x700) | v; break;
			case 0x03: case 0x07: case 0x0B: case 0x0F:
				if(c < 2) timer[c] = (timer[c] & 0xFF) | ((v & 7) << 8);
				if(r[0x15] & (1 << c)) length[c] = lengthTable[v >> 3];
				if(c != 2) env[c == 3 ? 2 : c].start = true;
				else linearReload = true;
				edge[c] = true;
				break;
			case 0x15:
				for(int k = 0; k < 4; ++k)
					if(!(v & (1 << k))) length[k] = 0;
				if(v & 0x10)
				{
					if(!dmcOn || time >= dmcEnd) StartDMC();
				} else
					dmcOn = false;
				break;
			default: break;
		}
	}
	void FdsWrite(int reg, int v)
	{
		if(reg >= 0x40)
		{
			if(fdsReg[9] & 0x80) fdsWave[reg - 0x40] = static_cast<uint8_t>(v & 63);  // writable while $4089 bit 7 is set
			return;
		}
		if(reg == 0x3F) return;  // $4023 I/O enable
		const int k = reg - 0x20;
		const uint8_t old = fdsReg[k];
		fdsReg[k] = static_cast<uint8_t>(v);
		if(k == 0 && (v & 0x80)) fdsGain = v & 63;  // direct volume
		if(k == 0 && !(v & 0x80)) fdsEnvTime = time;
		if(k == 7 && (v & 0x80) && !(old & 0x80)) fdsModWrite = 0;
		if(k == 8 && (fdsReg[7] & 0x80))
		{
			fdsMod[fdsModWrite] = static_cast<uint8_t>(v & 7);
			fdsModWrite = (fdsModWrite + 1) & 31;
		}
	}
	// Volume envelope: one step per 8 * (master speed + 1) * (speed + 1) CPU cycles.
	void FdsEnvelope(double t)
	{
		const uint8_t e = fdsReg[0];
		if((e & 0x80) || (fdsReg[3] & 0x40) || !fdsReg[10])
		{
			fdsEnvTime = t;
			return;
		}
		const double period = 8.0 * (fdsReg[10] + 1) * ((e & 63) + 1) / clock;
		while(fdsEnvTime + period <= t)
		{
			fdsEnvTime += period;
			if(e & 0x40) { if(fdsGain < 32) ++fdsGain; }
			else if(fdsGain > 0) --fdsGain;
		}
	}
	void FdsSnapshot(std::vector<ChanTick> &out, Instruments &ins)
	{
		FdsEnvelope(time);
		auto &t = out[fds];
		t = ChanTick{};
		const int freq = fdsReg[2] | ((fdsReg[3] & 15) << 8);
		const int vol = std::min(32, fdsGain);
		t.on = freq > 0 && vol > 0 && !(fdsReg[3] & 0x80) && !(fdsReg[9] & 0x80);
		t.trigger = t.on && !fdsWasOn;
		fdsWasOn = t.on;
		t.hz = clock * freq / (65536.0 * 64);
		t.vol = vol;
		std::string key = "fds";
		for(uint8_t m : fdsMod) key += char('0' + m);
		t.ins = ins.Get(key, [&] {
			auto *x = new DivInstrument;
			x->type = DIV_INS_FDS;
			x->name = "FDS";
			for(int i = 0; i < 32; ++i) x->fds.modTable[i] = static_cast<signed char>(fdsMod[i]);
			x->fds.initModTableWithFirstWave = false;
			return x;
		});
		t.sticky.push_back({0x10, ins.Wave(std::vector<int>(fdsWave, fdsWave + 64), 63)});
		const int modFreq = fdsReg[6] | ((fdsReg[7] & 15) << 8);
		const bool modOn = !(fdsReg[7] & 0x80) && modFreq > 0;
		t.sticky.push_back({0x11, (fdsReg[4] & 0x80) ? (fdsReg[4] & 63) : 0});
		t.sticky.push_back({0x12, (modOn ? 0x10 : 0) | ((modFreq >> 8) & 15)});
		t.sticky.push_back({0x13, modFreq & 0xFF});
	}
	void StartDMC()
	{
		const int address = 0xC000 + r[0x12] * 64, bytes = r[0x13] * 16 + 1;
		const double rate = clock / dmcRates[r[0x10] & 15];
		dmcOn = true;
		dmcEnd = (r[0x10] & 0x40) ? 1e30 : time + bytes * 8 / rate;
		edge[4] = true;
		const auto key = std::make_pair(address, bytes);
		if(auto it = dmcSamples.find(key); it != dmcSamples.end())
		{
			dmcIns = it->second;
			return;
		}
		dmcIns = -1;
		dmcSamples[key] = -1;
		pendingDMC.push_back({address, bytes, rate});
	}
	struct Pending
	{
		int address, bytes;
		double rate;
	};
	std::vector<Pending> pendingDMC;
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		const int base = ins.Get("nes", [] { auto *x = new DivInstrument; x->type = DIV_INS_NES; x->name = "NES"; return x; });
		for(int c = 0; c < 4; ++c)
		{
			auto &t = out[first + c];
			t = ChanTick{};
			t.ins = base;
			if(c < 2)
			{
				const int vol = env[c].Volume(r[c * 4]);
				t.on = length[c] > 0 && timer[c] >= 8 && vol > 0;
				t.hz = clock / (16.0 * (timer[c] + 1));
				t.vol = vol;
				t.sticky.push_back({0x12, r[c * 4] >> 6});
			} else if(c == 2)
			{
				const int period = r[0x0A] | ((r[0x0B] & 7) << 8);
				t.on = length[2] > 0 && linear > 0 && period >= 2;
				t.hz = clock / (32.0 * (period + 1));
				t.vol = 15;
			} else
			{
				const int vol = env[2].Volume(r[0x0C]);
				t.on = length[3] > 0 && vol > 0;
				t.note = 123 - (r[0x0E] & 15);  // Furnace noise note layout: 15 - ((note - 60) & 15)
				t.vol = vol;
				t.sticky.push_back({0x12, (r[0x0E] >> 7) & 1});
			}
			t.trigger = t.on && (edge[c] || !wasOn[c]);
			wasOn[c] = t.on;
			edge[c] = false;
		}
		// DPCM: resolve samples from APU memory on first use.
		for(const auto &p : pendingDMC)
		{
			if(!ram || ram->size() < 0x10000) break;
			auto *s = new DivSample;
			s->name = "DPCM " + std::to_string(p.address);
			s->depth = DIV_SAMPLE_DEPTH_1BIT_DPCM;
			s->init(p.bytes * 8);
			std::copy(ram->begin() + p.address, ram->begin() + std::min(0x10000, p.address + p.bytes), reinterpret_cast<char *>(s->dataDPCM));
			s->centerRate = static_cast<int>(std::lround(p.rate));
			const int index = ins.Sample(s);
			const int i = ins.Get("dpcm" + std::to_string(index), [&] {
				auto *x = new DivInstrument;
				x->type = DIV_INS_AMIGA;
				x->name = s->name;
				x->amiga.initSample = static_cast<short>(index);
				return x;
			});
			dmcSamples[{p.address, p.bytes}] = i;
			dmcIns = i;
		}
		pendingDMC.clear();
		auto &t = out[first + 4];
		t = ChanTick{};
		t.on = dmcOn && dmcIns >= 0 && time < dmcEnd;
		t.trigger = t.on && edge[4];
		edge[4] = false;
		t.hz = clock / dmcRates[r[0x10] & 15];
		t.note = -2;
		t.vol = 15;
		t.ins = dmcIns;
		t.sticky.push_back({0x18, 1});  // DPCM mode
		if(fds >= 0) FdsSnapshot(out, ins);
	}
	std::vector<DacSegment> Segments() override
	{
		direct.Flush();
		std::vector<DacSegment> out;
		for(const auto &n : direct.notes) out.push_back({first + 4, n.start, n.end, n.rate, &n.pcm, 15, 128, {{0x18, 0}}, "NES PCM"});
		return out;
	}
};

// Game Boy DMG: pulse 1 with sweep, pulse 2, wave and noise.
struct GameBoy final : Chip
{
	uint8_t r[0x30]{};
	int vol[4]{}, envTimer[4]{}, length[4]{}, freq[3]{}, sweepTimer = 0;
	int envStart[4]{}, envMode[4]{};  // envelope at the last trigger or NRx2 write
	bool on[4]{}, edge[4]{};
	double frameTime = 0;
	int frameStep = 0;
	static double NoiseRate(int nr43)
	{
		const int ratio = nr43 & 7, shift = nr43 >> 4;
		return 524288.0 / (ratio ? ratio : 0.5) / double(2 << shift);
	}
	void Advance(double t) override
	{
		// 512 Hz frame sequencer: length at 256 Hz, sweep at 128 Hz, envelope at 64 Hz.
		while(frameTime + 1.0 / 512 <= t)
		{
			frameTime += 1.0 / 512;
			const int step = frameStep++ & 7;
			if(!(step & 1))
				for(int c = 0; c < 4; ++c)
					if(on[c] && (r[c * 5 + 4] & 0x40) && length[c] && !--length[c]) on[c] = false;
			if((step == 2 || step == 6) && on[0])
			{
				const int period = (r[0] >> 4) & 7, shift = r[0] & 7;
				if(period && --sweepTimer <= 0)
				{
					sweepTimer = period;
					const int delta = freq[0] >> shift;
					const int next = (r[0] & 8) ? freq[0] - delta : freq[0] + delta;
					if(next > 2047) on[0] = false;
					else if(shift && next >= 0) freq[0] = next;
				}
			}
			if(step == 7)
				for(int c : {0, 1, 3})
				{
					const int period = r[c * 5 + 2] & 7;
					if(on[c] && period && --envTimer[c] <= 0)
					{
						envTimer[c] = period;
						if(r[c * 5 + 2] & 8) { if(vol[c] < 15) ++vol[c]; }
						else if(vol[c] > 0) --vol[c];
					}
				}
		}
	}
	void Write(int, int reg, int v) override
	{
		Advance(time);
		if(reg >= 0x30) return;
		r[reg] = static_cast<uint8_t>(v);
		if(reg < 0x14 && reg % 5 == 4 && reg / 5 < 3) freq[reg / 5] = r[reg - 1] | ((v & 7) << 8);  // high bits apply without a trigger too
		if(reg < 0x14 + 1 && reg % 5 == 4 && (v & 0x80))
		{
			const int c = reg / 5;
			on[c] = c != 2 || (r[0x0A] & 0x80);
			edge[c] = true;
			if(c < 3) freq[c] = r[c * 5 + 3] | ((v & 7) << 8);
			if(c != 2)
			{
				vol[c] = envStart[c] = r[c * 5 + 2] >> 4;
				envMode[c] = r[c * 5 + 2] & 15;
				envTimer[c] = r[c * 5 + 2] & 7;
				if(!(r[c * 5 + 2] & 0xF8)) on[c] = false;  // DAC off
			}
			const int full = c == 2 ? 256 : 64, l = c == 2 ? r[0x0B] : (r[c * 5 + 1] & 63);
			if(!length[c]) length[c] = full - l;
			if(c == 0) sweepTimer = (r[0] >> 4) & 7;
		} else if(reg % 5 == 1 && reg < 0x14)
			length[reg / 5] = (reg / 5 == 2 ? 256 - v : 64 - (v & 63));
		else if(reg % 5 == 2 && reg < 0x14 && reg / 5 != 2)
		{
			// Envelope writes take effect at once (as in libvgm's core).
			const int c = reg / 5;
			vol[c] = envStart[c] = v >> 4;
			envMode[c] = v & 15;
			envTimer[c] = v & 7;
			if(!(v & 0xF8)) on[c] = false;  // DAC off
			else if(on[c]) edge[c] = true;  // Furnace applies a new envelope at a trigger
		}
		else if(reg % 5 == 3 && reg / 5 < 3)
			freq[reg / 5] = (freq[reg / 5] & 0x700) | v;
		else if(reg == 0x0A && !(v & 0x80))
			on[2] = false;
		else if(reg == 0x16 && !(v & 0x80))
			for(auto &o : on) o = false;
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		static constexpr int waveVol[4] = {0, 15, 7, 3};
		for(int c = 0; c < 4; ++c)
		{
			auto &t = out[first + c];
			t = ChanTick{};
			// Pulse and noise use the chip's envelope: one instrument per
			// direction and step length, started at the trigger's volume.
			const int mode = c == 2 ? -1 : envMode[c];
			t.ins = ins.Get("gb" + std::to_string(mode), [&] {
				auto *x = new DivInstrument;
				x->type = DIV_INS_GB;
				x->name = mode < 0 ? "GB wave" : "GB envelope " + std::string((mode & 8) ? "up " : "down ") + std::to_string(mode & 7);
				x->gb.softEnv = mode < 0;
				x->gb.envVol = 15;
				x->gb.envDir = static_cast<unsigned char>(mode >= 0 ? (mode >> 3) & 1 : 0);
				x->gb.envLen = static_cast<unsigned char>(mode >= 0 ? mode & 7 : 0);
				x->gb.soundLen = 64;
				return x;
			});
			// Silent once a falling envelope reached zero.
			const bool audible = c == 2 || vol[c] > 0 || (envMode[c] & 8);
			const bool l = (r[0x15] >> (c + 4)) & 1, rr = (r[0x15] >> c) & 1;
			t.pan = l == rr ? 128 : (l ? 0 : 255);
			if(c < 2)
			{
				t.on = on[c] && audible && (l || rr);
				t.hz = 131072.0 / (2048 - freq[c]);
				t.vol = envStart[c];
				t.sticky.push_back({0x12, r[c * 5 + 1] >> 6});
			} else if(c == 2)
			{
				const int level = (r[0x0C] >> 5) & 3;
				t.on = on[2] && level && (l || rr);
				t.hz = 65536.0 / (2048 - freq[2]);
				t.vol = waveVol[level];
				std::vector<int> wave(32);
				for(int i = 0; i < 16; ++i)
				{
					wave[2 * i] = r[0x20 + i] >> 4;
					wave[2 * i + 1] = r[0x20 + i] & 15;
				}
				t.sticky.push_back({0x10, ins.Wave(wave, 15)});
			} else
			{
				t.on = on[3] && audible && (l || rr);
				// Pick Furnace's noise note with the nearest LFSR clock.
				// Furnace's table: index 1 is shift 15, ratio 7, down to shift 0, ratio 0.
				int table[69]{};
				int k = 1;
				for(int s = 15; s >= 0; --s)
					for(int q = 7; q >= (s ? 4 : 0); --q) table[k++] = (s << 4) | q;
				const double rate = NoiseRate(r[0x12] & 0xF7);
				int best = 1;
				for(k = 1; k < 69; ++k)
					if(std::abs(std::log(NoiseRate(table[k]) / rate)) < std::abs(std::log(NoiseRate(table[best]) / rate))) best = k;
				t.note = 60 + best;
				t.vol = envStart[3];
				t.sticky.push_back({0x11, (r[0x12] >> 3) & 1});
			}
			t.trigger = t.on && edge[c];
			edge[c] = false;
		}
	}
};

// HuC6280 PSG (PC Engine): six wave channels, noise on channels 5 and 6.
struct HuC6280 final : Chip
{
	uint8_t sel = 0, ctrl[6]{}, bal[6]{}, noise[6]{};
	int period[6]{}, waveIndex[6]{};
	int wave[6][32]{};
	bool wasOn[6]{};
	DacRecorder dda[6];
	// Furnace runs its PC Engine at twice the VGM clock (period divider 64).
	void Flags(DivConfig &flags) const override { flags.set("customClock", static_cast<int>(std::lround(clock * 2))); }
	void Write(int, int reg, int v) override
	{
		const int c = sel;
		switch(reg)
		{
			case 0: sel = static_cast<uint8_t>(std::min(5, v & 7)); break;
			case 2: if(c < 6) period[c] = (period[c] & 0xF00) | v; break;
			case 3: if(c < 6) period[c] = (period[c] & 0xFF) | ((v & 15) << 8); break;
			case 4:
				if(c < 6)
				{
					if((v & 0x40) && !(v & 0x80)) waveIndex[c] = 0;
					ctrl[c] = static_cast<uint8_t>(v);
				}
				break;
			case 5: if(c < 6) bal[c] = static_cast<uint8_t>(v); break;
			case 6:
				if(c < 6 && !(ctrl[c] & 0x40))
				{
					wave[c][waveIndex[c]] = v & 31;
					waveIndex[c] = (waveIndex[c] + 1) & 31;
				} else if(c < 6 && (ctrl[c] & 0x80))
					dda[c].Add(time, static_cast<int16_t>(((v & 31) - 16) * 2048));  // DDA: written straight to the DAC
				break;
			case 7: if(c >= 4 && c < 6) noise[c] = static_cast<uint8_t>(v); break;
			default: break;
		}
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		const int base = ins.Get("pce", [] { auto *x = new DivInstrument; x->type = DIV_INS_PCE; x->name = "PCE"; return x; });
		for(int c = 0; c < 6; ++c)
		{
			auto &t = out[first + c];
			t = ChanTick{};
			const bool noisy = c >= 4 && (noise[c] & 0x80);
			t.on = (ctrl[c] & 0x80) && !(ctrl[c] & 0x40) && (ctrl[c] & 31) && (period[c] || noisy);
			t.trigger = t.on && !wasOn[c];
			wasOn[c] = t.on;
			t.hz = clock / (32.0 * std::max(1, period[c]));
			t.vol = ctrl[c] & 31;
			t.ins = base;
			t.sticky.push_back({0x08, bal[c]});  // split panning, same layout as the chip
			if(noisy) t.note = 96 + (noise[c] & 31);  // Furnace writes (note - 60) & 31
			if(c >= 4) t.sticky.push_back({0x11, noisy ? 1 : 0});
			if(!noisy) t.sticky.push_back({0x10, ins.Wave(std::vector<int>(wave[c], wave[c] + 32), 31)});
		}
	}
	std::vector<DacSegment> Segments() override
	{
		std::vector<DacSegment> out;
		for(int c = 0; c < 6; ++c)
		{
			dda[c].Flush();
			for(const auto &n : dda[c].notes) out.push_back({first + c, n.start, n.end, n.rate, &n.pcm, 31, 128, {{0x08, bal[c]}}, "PCE DDA"});
		}
		return out;
	}
};

// Konami SCC (K051649): five wave channels; channel 5 shares wave 4.
struct SCC final : Chip
{
	int8_t wave[5][32]{};
	int period[5]{}, vol[5]{};
	uint8_t keys = 0;
	bool wasOn[5]{};
	bool plus = false;  // K052539 (SCC+, SCC-I): channel 5 has its own waveform
	void Write(int port, int reg, int v) override
	{
		switch(port)
		{
			case 0: if(reg < 128) wave[reg / 32][reg & 31] = static_cast<int8_t>(v); break;
			case 4: if(reg < 160) wave[reg / 32][reg & 31] = static_cast<int8_t>(v); break;  // K052539 waveforms
			case 1:
				if(reg < 10) period[reg / 2] = (reg & 1) ? (period[reg / 2] & 0xFF) | ((v & 15) << 8) : (period[reg / 2] & 0xF00) | v;
				break;
			case 2: if(reg < 5) vol[reg] = v & 15; break;
			case 3: keys = static_cast<uint8_t>(v); break;
			default: break;
		}
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		const int base = ins.Get("scc", [] { auto *x = new DivInstrument; x->type = DIV_INS_SCC; x->name = "SCC"; return x; });
		for(int c = 0; c < 5; ++c)
		{
			auto &t = out[first + c];
			t = ChanTick{};
			t.on = ((keys >> c) & 1) && vol[c] > 0 && period[c] > 8;
			t.trigger = t.on && !wasOn[c];
			wasOn[c] = t.on;
			t.hz = clock / (16.0 * (period[c] + 1));  // the VGM clock is half the MSX CPU clock
			t.vol = vol[c];
			t.ins = base;
			std::vector<int> w(32);
			for(int i = 0; i < 32; ++i) w[i] = wave[plus ? c : std::min(c, 3)][i] + 128;
			t.sticky.push_back({0x10, ins.Wave(w, 255)});
		}
	}
};
// Atari POKEY: four channels of divided clocks shaped by polynomial counters.
// AUDCTL picks 64 kHz or 15 kHz, 1.79 MHz for channels 1 and 3, 16-bit pairs
// (1+2, 3+4, played by Furnace's channels 1 and 3) and high-pass filters.
// The frequency is the inverse of Furnace's own register formula per
// waveform, so Furnace writes the same AUDF values.
struct POKEY final : Chip
{
	uint8_t r[16]{};
	bool wasOn[4]{};
	bool volumeOnlyWarned = false;
	void Flags(DivConfig &flags) const override
	{
		flags.set("clockSel", clock < 1781000 ? 1 : 0);
		flags.set("customClock", static_cast<int>(std::lround(clock)));
		flags.set("audctlCombine", false);
	}
	void Write(int, int reg, int v) override
	{
		if(reg < 16) r[reg] = static_cast<uint8_t>(v);
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		const int base = ins.Get("pokey", [] { auto *x = new DivInstrument; x->type = DIV_INS_POKEY; x->name = "POKEY"; return x; });
		const int audctl = r[8];
		for(int c = 0; c < 4; ++c)
		{
			auto &t = out[first + c];
			t = ChanTick{};
			const bool pairLow = (c == 0 && (audctl & 16)) || (c == 2 && (audctl & 8));
			const bool pairHigh = (c == 1 && (audctl & 16)) || (c == 3 && (audctl & 8));
			if(c == 0) t.control.push_back({0x11, audctl});
			if(pairHigh)
			{
				wasOn[c] = false;
				continue;  // played by the pair's first channel
			}
			const int ctl = pairLow ? r[2 * c + 3] : r[2 * c + 1];
			const int n = pairLow ? (r[2 * c] | (r[2 * c + 2] << 8)) : r[2 * c];
			const int distortion = ctl >> 5, vol = ctl & 15;
			if((ctl & 16) && vol && !volumeOnlyWarned)
			{
				std::cerr << "Warning: POKEY volume-only output (samples) is not converted.\n";
				volumeOnlyWarned = true;
			}
			// Furnace waveform: distortions 0-5 as they are, pure tone (7) as 5,
			// the 4-bit poly (6) as its short or long buzz, whichever keeps the
			// period through Furnace's snapping.
			int wave = distortion == 7 ? 5 : distortion;
			const bool fast = (c == 0 && (audctl & 64)) || (c == 2 && (audctl & 32));
			if(distortion == 6)
			{
				const int m = n % 15;
				static constexpr bool shortFixed[15] = {0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 0};
				static constexpr bool shortFixed16[15] = {0, 0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 1};
				wave = (pairLow ? shortFixed16[m] : shortFixed[m]) ? 6 : 7;
			}
			// Furnace divides its period by d and subtracts 1 to get AUDF; aim
			// for the middle of the period range that gives n.
			double d;
			if(fast)
				d = wave == 6 ? 2.5 : wave == 7 ? 7.5 : 1;
			else
			{
				d = wave == 6 ? 70 : wave == 7 ? ((audctl & 1) ? 70 : 210) : 28;
				if(audctl & 1) d *= 4;
			}
			t.on = vol > 0 && !(ctl & 16);
			t.trigger = t.on && !wasOn[c];
			wasOn[c] = t.on;
			t.hz = PeriodTableHz(clock / (2 * d * (n + 1.5)));
			t.vol = vol;
			t.ins = base;
			t.sticky.push_back({0x10, wave});
		}
	}
};
// YM2612 DAC notes found in the VGM's PCM data and DAC stream commands.
struct DacNote
{
	int64_t start = 0;  // VGM samples
	uint32_t offset = 0, length = 0;
	double rate = 0;
	bool loop = false;
	int64_t stop = -1;  // stream stop command, -1 if none
};

struct Stream
{
	int chip = -1, bank = 0;
	double freq = 0;
};
}  // namespace

bool IsVGMFile(const std::string &data)
{
	return !Unpack(data).empty();
}

// SongBuilder: shared by VGM input and the other register-log inputs.
namespace vgm
{
SongBuilder::SongBuilder() : host(std::make_unique<EngineHost>()), owned(std::make_unique<DivSong>()), song(*owned), instruments(song)
{
	song.version = DIV_ENGINE_VERSION;
	song.systemLen = 0;
}

SongBuilder::~SongBuilder() = default;

Chip &SongBuilder::Add(std::unique_ptr<Chip> chip, DivSystem sys, double clock)
{
	const auto *def = DivEngine::getSystemDef(sys);
	chip->system = sys;
	chip->clock = clock;
	chip->first = channels;
	chip->frames = &frames;
	if(!chip->channels) chip->channels = def->channels;
	channels += def->channels;
	song.system[song.systemLen] = sys;
	song.systemChans[song.systemLen] = static_cast<unsigned short>(def->channels);
	song.systemVol[song.systemLen] = 1.0f;
	song.systemPan[song.systemLen] = 0.0f;
	song.systemPanFR[song.systemLen] = 0.0f;
	chip->Flags(song.systemFlags[song.systemLen]);
	++song.systemLen;
	chips.push_back(std::move(chip));
	return *chips.back();
}

void SongBuilder::Tick(double seconds)
{
	if(current.size() != static_cast<size_t>(channels)) current.assign(channels, ChanTick{});
	for(auto &chip : chips)
	{
		chip->time = seconds;
		chip->Advance(seconds);
		chip->Snapshot(current, instruments);
	}
	frames.push_back(current);
}

void SongBuilder::TickUntil(double seconds, double tickRate)
{
	while((frames.size() + 1) / tickRate + tickPhase <= seconds) Tick((frames.size() + 1) / tickRate + tickPhase);
}

void SongBuilder::FinishChips()
{
	for(auto &chip : chips) chip->Finish(instruments);
}

std::string SongBuilder::Finish(const std::string &label, double tickRate)
{
	if(instruments.overflow) std::cerr << "Warning: the " << label << " has more than 256 distinct instruments. Later ones are dropped.\n";

	// Notes recorded from direct DAC writes replace their channel's ticks.
	{
		std::map<std::string, int> segmentIns;
		for(auto &chip : chips)
			for(const auto &s : chip->Segments())
			{
				if(!s.pcm || s.pcm->empty() || s.rate <= 0) continue;
				std::string key(reinterpret_cast<const char *>(s.pcm->data()), s.pcm->size() * 2);
				key = std::to_string(s.chan) + Hash(key) + ',' + std::to_string(s.pcm->size());
				const int ins = instruments.Pcm(key, DIV_INS_AMIGA, [&] {
					auto *x = new DivSample;
					x->name = s.name + ' ' + std::to_string(song.sample.size() + 1);
					x->depth = DIV_SAMPLE_DEPTH_16BIT;
					x->init(static_cast<int>(s.pcm->size()));
					std::copy(s.pcm->begin(), s.pcm->end(), x->data16);
					x->centerRate = std::max(1, static_cast<int>(std::lround(s.rate)));
					return x;
				});
				if(ins < 0) continue;
				const size_t f0 = static_cast<size_t>(s.start * tickRate), f1 = std::min(frames.size(), static_cast<size_t>(s.end * tickRate) + 1);
				for(size_t f = f0; f < f1; ++f)
				{
					auto &t = frames[f][s.chan];
					t = ChanTick{};
					t.on = true;
					t.trigger = f == f0;
					t.hz = s.rate;
					t.note = -2;
					t.vol = s.vol;
					t.pan = s.pan;
					t.ins = ins;
					t.sticky = s.sticky;
				}
			}
	}

	// Drop instruments and samples no tick uses, such as key-on sample cuts
	// that streamed recordings replaced.
	{
		std::vector<int> insMap(song.ins.size(), -1), sampleMap(song.sample.size(), -1);
		for(const auto &f : frames)
			for(const auto &t : f)
				if(t.ins >= 0 && t.ins < static_cast<int>(insMap.size())) insMap[t.ins] = 0;
		std::vector<DivInstrument *> keptIns;
		for(size_t i = 0; i < song.ins.size(); ++i)
		{
			if(insMap[i] < 0)
			{
				delete song.ins[i];
				continue;
			}
			insMap[i] = static_cast<int>(keptIns.size());
			keptIns.push_back(song.ins[i]);
			if(const int s = song.ins[i]->amiga.initSample; s >= 0 && s < static_cast<int>(sampleMap.size()) && (song.ins[i]->amiga.useSample || song.ins[i]->type == DIV_INS_AMIGA)) sampleMap[s] = 0;
		}
		std::vector<DivSample *> keptSamples;
		for(size_t s = 0; s < song.sample.size(); ++s)
		{
			if(sampleMap[s] < 0)
			{
				delete song.sample[s];
				continue;
			}
			sampleMap[s] = static_cast<int>(keptSamples.size());
			keptSamples.push_back(song.sample[s]);
		}
		for(auto *x : keptIns)
			if(x->amiga.initSample >= 0 && x->amiga.initSample < static_cast<int>(sampleMap.size())) x->amiga.initSample = static_cast<short>(std::max(0, sampleMap[x->amiga.initSample]));
		song.ins = keptIns;
		song.insLen = static_cast<int>(keptIns.size());
		song.sample = keptSamples;
		song.sampleLen = static_cast<int>(keptSamples.size());
		for(auto &f : frames)
			for(auto &t : f)
				if(t.ins >= 0) t.ins = t.ins < static_cast<int>(insMap.size()) ? insMap[t.ins] : -1;
	}

	// Furnace renders every sample into every sample chip's memory unless told
	// otherwise. Each sample goes only into the memory of the chip channels
	// that play it: QSound keeps PCM (0) and ADPCM (1) apart, the YM2610
	// ADPCM-A (0) and ADPCM-B (1).
	for(auto *s : song.sample)
		for(auto &type : s->renderOn)
			std::fill(std::begin(type), std::end(type), false);
	for(size_t k = 0; k < chips.size() && k < DIV_MAX_CHIPS; ++k)
	{
		const auto &chip = *chips[k];
		const auto *def = DivEngine::getSystemDef(chip.system);
		const bool opnb = chip.system == DIV_SYSTEM_YM2610B || chip.system == DIV_SYSTEM_YM2610B_EXT || chip.system == DIV_SYSTEM_YM2610B_CSM;
		for(int c = 0; c < chip.channels && chip.first + c < channels; ++c)
		{
			int ch = c;
			const int memory = chip.system == DIV_SYSTEM_QSOUND ? (c >= 16) : (opnb && def->getChanDef(ch).insType[0] == DIV_INS_ADPCMB);
			for(const auto &f : frames)
			{
				const int i = f[chip.first + c].ins;
				if(i < 0 || i >= song.insLen) continue;
				const auto *x = song.ins[i];
				const int s = x->amiga.initSample;
				if(s >= 0 && s < song.sampleLen && (x->amiga.useSample || x->type == DIV_INS_AMIGA)) song.sample[s]->renderOn[memory][k] = true;
			}
		}
	}

	// Write Furnace rows.
	song.compatFlags.linearPitch = 1;
	song.recalcChans();
	DivSubSong &sub = *song.subsong[0];
	sub.hz = static_cast<float>(tickRate);
	sub.speeds.val[0] = 1;
	sub.speeds.len = 1;
	PatternWriter writer(sub, channels);
	struct State
	{
		bool playing = false, legato = false, released = false;
		int ins = -1, note = -1, pitch = 0, vol = -1, pan = 128, mode = -1, noise = -1, envShape = -1, envPeriod = -1;
		std::map<int, int> sticky, control;
	};
	std::vector<State> state(channels);
	// Furnace names tone notes per system like DefleMask, so some systems play
	// octaves above the note name. Measured against libvgm (bin/tonetest.py).
	std::vector<int> namingOffset(channels, 0);
	for(const auto &chip : chips)
		for(int c = 0; c < chip->channels && chip->first + c < channels; ++c)
		{
			int o = 0;
			switch(chip->system)
			{
				case DIV_SYSTEM_SMS: o = 24; break;
				case DIV_SYSTEM_NES: o = c < 2 ? 12 : 0; break;  // pulses; the triangle plays as named
				case DIV_SYSTEM_PCE: case DIV_SYSTEM_SCC: case DIV_SYSTEM_SCC_PLUS: case DIV_SYSTEM_FDS: o = 12; break;
				case DIV_SYSTEM_GB: o = c == 2 ? -12 : 0; break;  // the wave channel plays an octave lower
				default: break;
			}
			namingOffset[chip->first + c] = o;
		}
	int loopOrder = 0;
	for(size_t f = 0; f < frames.size(); ++f)
	{
		const bool loopStart = loopSet && f == loopFrame && f != 0;
		writer.BeginFrame(loopStart);
		for(int c = 0; c < channels; ++c)
		{
			const auto &t = frames[f][c];
			auto &st = state[c];
			if(loopStart)
			{
				// The loop jumps here from the song's end: write the channel's
				// state again so it does not carry over from the end.
				st.sticky.clear();
				st.control.clear();
				st.vol = st.pan = st.mode = st.noise = st.envShape = st.envPeriod = -1;
			}
			short *cell = nullptr;
			auto get = [&] { return cell ? cell : (cell = writer.Cell(c)); };
			auto fx = [&](int code, int value) { PatternWriter::SetFx(get(), 0, code, value); };
			// Sticky and chip-wide effects: a key above 0xFF holds a slot in its
			// high byte (several values of one effect, such as 1Exy); a value
			// above 0xFF continues into the effect code (3xxx, 4xxx).
			auto keyed = [&](int key, int value) { PatternWriter::SetFx(get(), 0, (key & 0xFF) + (value >> 8), value & 0xFF, key <= 0xFF); };
			for(const auto &[code, value] : t.control)
				if(auto it = st.control.find(code); it == st.control.end() || it->second != value)
				{
					keyed(code, value);
					st.control[code] = value;
				}
			// A released voice that still sounds keeps following its pitch: the
			// note is released once and later pitch changes are legato notes.
			const bool ringing = !t.on && t.ringing && t.ins >= 0 && st.playing;
			if((!t.on || t.ins < 0) && !ringing)
			{
				if(st.playing && !st.released) get()[DIV_PAT_NOTE] = t.fm ? DIV_NOTE_REL : DIV_NOTE_OFF;
				st.playing = st.released = false;
				continue;
			}
			bool releasedNow = false;
			if(ringing && !st.released)
			{
				get()[DIV_PAT_NOTE] = t.fm ? DIV_NOTE_REL : DIV_NOTE_OFF;
				st.released = releasedNow = true;
			}
			int total;
			if(t.note == -2)
			{
				const double centre = song.sample[song.ins[t.ins]->amiga.initSample]->centerRate;
				total = static_cast<int>(std::lround((noteC4 + 12.0 * std::log2(std::max(t.hz, 1.0) / centre)) * 128));
			} else if(t.note >= 0)
				total = t.note * 128;
			else
				total = static_cast<int>(std::lround((noteC4 + 12.0 * std::log2(std::max(1.0, t.hz) / 261.6255653) - namingOffset[c]) * 128));
			total = std::clamp(total, 0, 179 * 128);
			const bool retrigger = !ringing && (t.trigger || !st.playing || t.ins != st.ins || st.released);
			if(retrigger)
			{
				// A new instrument resets the chip's channel state to its own.
				if(t.ins != st.ins)
					for(const auto &[code, value] : t.preset) st.sticky[code] = value;
				const int note = std::min(179, (total + 64) / 128);
				get()[DIV_PAT_NOTE] = static_cast<short>(note);
				cell[DIV_PAT_INS] = static_cast<short>(t.ins);
				cell[DIV_PAT_VOL] = static_cast<short>(t.vol);
				const int pitch = std::clamp(total - note * 128, -128, 127);
				if(pitch != st.pitch) fx(0xe5, pitch + 0x80);
				if(st.legato) fx(0xea, 0);
				st.playing = true;
				st.released = false;
				st.legato = false;
				st.ins = t.ins;
				st.note = note;
				st.pitch = pitch;
				st.vol = t.vol;
			} else
			{
				int diff = total - st.note * 128;
				if((diff < -128 || diff > 127) && !releasedNow)
				{
					const int note = std::min(179, (total + 64) / 128);
					get()[DIV_PAT_NOTE] = static_cast<short>(note);
					if(!st.legato) fx(0xea, 0xff);
					st.legato = true;
					st.note = note;
					diff = total - note * 128;
				}
				diff = std::clamp(diff, -128, 127);
				if(diff != st.pitch)
				{
					fx(0xe5, diff + 0x80);
					st.pitch = diff;
				}
				if(t.vol != st.vol)
				{
					get()[DIV_PAT_VOL] = static_cast<short>(t.vol);
					st.vol = t.vol;
				}
			}
			if(t.pan != st.pan)
			{
				fx(0x80, t.pan);
				st.pan = t.pan;
			}
			for(const auto &[code, value] : t.sticky)
				if(auto it = st.sticky.find(code); it == st.sticky.end() || it->second != value)
				{
					keyed(code, value);
					st.sticky[code] = value;
				}
			if(t.mode >= 0 && t.mode != st.mode)
			{
				fx(0x20, (t.mode + 7) & 7);  // Furnace's 20xx sets mode xx + 1 (1 tone, 2 noise, 4 envelope)
				st.mode = t.mode;
			}
			if(t.noiseFreq >= 0 && (t.mode & 2) && t.noiseFreq != st.noise)
			{
				fx(0x21, t.noiseFreq);
				st.noise = t.noiseFreq;
			}
			if(t.envShape >= 0 && (t.envShape != st.envShape || (t.trigger && (t.mode & 4))))
			{
				fx(0x22, (t.envShape << 4) | 1);
				st.envShape = t.envShape;
			}
			if(t.envPeriod >= 0 && t.envPeriod != st.envPeriod)
			{
				fx(0x23, t.envPeriod & 0xFF);
				fx(0x24, (t.envPeriod >> 8) & 0xFF);
				st.envPeriod = t.envPeriod;
			}
		}
		writer.EndFrame();
		if(loopSet && f == loopFrame) loopOrder = std::max(0, writer.Order());
	}
	const int orders = writer.Finish(loopOrder);
	std::cerr << label << ": " << frames.size() / tickRate << " s at " << tickRate << " Hz ticks, " << chips.size() << " chips, " << channels << " channels, "
			  << song.ins.size() << " instruments, " << song.sample.size() << " samples, " << orders << " orders.\n";
	host->e.song.unload();
	host->e.song = song;
	SafeWriter *w = host->e.saveFur();
	if(!w) throw std::runtime_error("Furnace could not build the song from the " + label + ".");
	std::string bytes(reinterpret_cast<const char *>(w->getFinalBuf()), w->size());
	w->finish();
	delete w;
	host->e.song.unload();
	return bytes;
}

double PickTickRate(const std::vector<double> &times, bool raise)
{
	// Bursts start after a pause of 1 ms. Their spacing is the driver's tick;
	// the mean of the spacings near the most common one keeps its fraction
	// (50.12 Hz rather than 50).
	std::vector<double> starts;
	for(size_t i = 0; i < times.size(); ++i)
		if(i == 0 || times[i] - times[i - 1] > 0.001) starts.push_back(times[i]);
	std::map<int64_t, int> spacing;  // in VGM samples
	for(size_t i = 1; i < starts.size(); ++i)
	{
		const int64_t gap = static_cast<int64_t>(std::llround((starts[i] - starts[i - 1]) * vgmRate));
		if(gap >= 100 && gap <= 4410) ++spacing[gap];
	}
	int64_t best = 735;
	int count = 0;
	for(const auto &[g, n] : spacing)
		if(n > count)
		{
			best = g;
			count = n;
		}
	double sum = 0, n = 0;
	for(const auto &[g, k] : spacing)
		if(std::abs(g - best) <= std::max<int64_t>(1, best / 100))
		{
			sum += double(g) * k;
			n += k;
		}
	double rate = std::clamp(vgmRate / (n > 0 ? sum / n : best), 10.0, 300.0);
	if(raise && rate < 45) rate *= std::ceil(50 / rate);
	return rate;
}

double PickTickPhase(const std::vector<double> &times, double tickRate)
{
	// Circular mean of the burst starts within a tick, then half a tick later.
	double c = 0, s = 0;
	for(size_t i = 0; i < times.size(); ++i)
		if(i == 0 || times[i] - times[i - 1] > 0.001)
		{
			const double a = 2 * 3.14159265358979323846 * std::fmod(times[i] * tickRate, 1.0);
			c += std::cos(a);
			s += std::sin(a);
		}
	const double start = std::atan2(s, c) / (2 * 3.14159265358979323846);
	return std::fmod(start + 0.5 + 1.0, 1.0) / tickRate;
}
}  // namespace vgm

std::string VGMToFurnace(const std::string &input, double tickRate)
{
	const std::string d = Unpack(input);
	if(d.empty()) throw std::runtime_error("Not a VGM file.");
	const uint32_t version = U32(d, 0x08);
	const size_t dataStart = version >= 0x150 && U32(d, 0x34) ? 0x34 + U32(d, 0x34) : 0x40;
	const size_t eof = std::min<size_t>(d.size(), U32(d, 0x04) ? 0x04 + U32(d, 0x04) : d.size());
	const size_t loopOffset = U32(d, 0x1C) ? 0x1C + U32(d, 0x1C) : 0;
	// Clock fields exist up to the header size of the file's version and end
	// where the extra header (v1.70) or the data starts.
	size_t headerEnd = dataStart;
	if(version >= 0x170 && U32(d, 0xBC) && dataStart > 0xC0) headerEnd = std::min<size_t>(headerEnd, 0xBC + U32(d, 0xBC));
	if(version < 0x171) headerEnd = std::min<size_t>(headerEnd, 0xBC);
	if(version < 0x161) headerEnd = std::min<size_t>(headerEnd, 0x80);
	if(version < 0x151) headerEnd = std::min<size_t>(headerEnd, 0x38);
	auto header8 = [&](size_t off) -> int { return off < headerEnd && off < d.size() ? uint8_t(d[off]) : 0; };
	auto clockAt = [&](size_t off) -> uint32_t {
		if(off + 4 > headerEnd) return 0;
		if(off == 0x2C || off == 0x30) return version >= 0x110 ? U32(d, off) : U32(d, 0x10);
		return U32(d, off);
	};

	SongBuilder builder;
	DivSong &song = builder.song;
	Instruments &instruments = builder.instruments;

	// Length of the command at pos (VGM 1.71 command table).
	auto commandLength = [&](size_t pos) -> size_t {
		const uint8_t cmd = uint8_t(d[pos]);
		if(cmd == 0x61) return 3;
		if(cmd == 0x67) return 7 + (U32(d, pos + 3) & 0x7FFFFFFF);
		if(cmd >= 0x30 && cmd <= 0x3F) return 2;
		if(cmd == 0x4F || cmd == 0x50) return 2;
		if((cmd >= 0x40 && cmd <= 0x4E) || (cmd >= 0x51 && cmd <= 0x5F) || (cmd >= 0xA0 && cmd <= 0xBF)) return 3;
		if(cmd >= 0xC0 && cmd <= 0xDF) return 4;
		if(cmd >= 0xE0) return 5;
		if(cmd == 0x90 || cmd == 0x91 || cmd == 0x95) return 5;
		if(cmd == 0x92) return 6;
		if(cmd == 0x93) return 11;
		if(cmd == 0x94) return 2;
		if(cmd == 0x68) return 12;
		return 1;
	};
	// Chips that switch on rhythm mode get Furnace's drum variant.
	std::set<std::pair<int, int>> rhythm;  // (command, chip index)
	std::set<int> fdsUsed;                 // NES APUs with Famicom Disk System writes
	std::set<std::pair<int, int>> ch3Special;  // OPN chips that use channel 3 special mode
	std::set<std::pair<int, int>> csmUsed;     // OPN chips that use CSM mode
	for(size_t pos = dataStart; pos < eof && uint8_t(d[pos]) != 0x66; pos += commandLength(pos))
	{
		const uint8_t cmd = uint8_t(d[pos]);
		if(pos + 2 >= d.size()) break;
		const uint8_t reg = uint8_t(d[pos + 1]), value = uint8_t(d[pos + 2]);
		if((cmd == 0x51 || cmd == 0xA1) && reg == 0x0E && (value & 0x20)) rhythm.insert({0x51, cmd == 0xA1});
		if(cmd == 0xB4 && (reg & 0x7F) >= 0x20 && (reg & 0x7F) != 0x3F) fdsUsed.insert(reg >> 7);
		if((cmd == 0x52 || cmd == 0x55 || cmd == 0x56 || cmd == 0x58 || cmd == 0xA2 || cmd == 0xA5 || cmd == 0xA6 || cmd == 0xA8) && reg == 0x27 && (value & 0xC0))
		{
			ch3Special.insert({cmd >= 0xA0 ? cmd - 0x50 : cmd, cmd >= 0xA0});
			if((value & 0xC1) == 0x81) csmUsed.insert({cmd >= 0xA0 ? cmd - 0x50 : cmd, cmd >= 0xA0});
		}
		if((cmd == 0x5A || cmd == 0x5B || cmd == 0x5C || cmd == 0x5E || cmd == 0xAA || cmd == 0xAB || cmd == 0xAC || cmd == 0xAE) && reg == 0xBD && (value & 0x20)) rhythm.insert({cmd >= 0xA0 ? cmd - 0x50 : cmd, cmd >= 0xA0});
	}

	// Chips in a fixed order. Index 0/1 is the first/second chip of a kind.
	auto &chips = builder.chips;
	std::map<std::pair<int, int>, Chip *> byCommand;  // (VGM chip id, index) -> chip
	OPN *ym2612[2]{};
	int &channels = builder.channels;
	// Furnace system for an OPN chip: plain, extended channel 3, or CSM.
	auto opnSystem = [&](OPN &chip, int cmd, int i, DivSystem plain, DivSystem extended, DivSystem withCsm) {
		chip.csm = csmUsed.count({cmd, i}) != 0;
		chip.ext = chip.csm || ch3Special.count({cmd, i}) ? 3 : 0;
		return chip.csm ? withCsm : (chip.ext ? extended : plain);
	};
	std::vector<std::string> unsupported;
	auto add = [&](int id, int index, std::unique_ptr<Chip> chip, DivSystem sys, double clock) {
		byCommand[{id, index}] = &builder.Add(std::move(chip), sys, clock);
	};
	auto each = [&](size_t off, auto make) {
		const uint32_t c = clockAt(off);
		if(!c) return;
		const double clock = c & 0x3FFFFFFF;
		for(int i = 0; i < ((c & 0x40000000) ? 2 : 1); ++i) make(i, clock, c);
	};
	each(0x0C, [&](int i, double clock, uint32_t) { add(0x50, i, std::make_unique<SN76489>(), DIV_SYSTEM_SMS, clock); });
	each(0x2C, [&](int i, double clock, uint32_t) {
		auto chip = std::make_unique<OPN>();
		ym2612[i] = chip.get();
		const DivSystem sys = opnSystem(*chip, 0x52, i, DIV_SYSTEM_YM2612, DIV_SYSTEM_YM2612_EXT, DIV_SYSTEM_YM2612_CSM);
		add(0x52, i, std::move(chip), sys, clock);
	});
	each(0x30, [&](int i, double clock, uint32_t) { add(0x54, i, std::make_unique<OPM>(), DIV_SYSTEM_YM2151, clock); });
	each(0x44, [&](int i, double clock, uint32_t) {
		auto chip = std::make_unique<OPN>();
		chip->fmChannels = 3;
		chip->fmDiv = 72;
		chip->stereo = false;
		chip->ssgFirst = 3;
		chip->ssg.div = 32;  // vgm-conv: YM2203 SSG tone = clock / (32 * period)
		const DivSystem sys = opnSystem(*chip, 0x55, i, DIV_SYSTEM_YM2203, DIV_SYSTEM_YM2203_EXT, DIV_SYSTEM_YM2203_CSM);
		add(0x55, i, std::move(chip), sys, clock);
	});
	each(0x48, [&](int i, double clock, uint32_t) {
		auto chip = std::make_unique<OPN>();
		chip->ssgFirst = 6;
		chip->ssg.div = 64;
		chip->ym2608 = true;
		chip->adpcmB = MakeDeltaT(5, 144, false, true);
		const DivSystem sys = opnSystem(*chip, 0x56, i, DIV_SYSTEM_YM2608, DIV_SYSTEM_YM2608_EXT, DIV_SYSTEM_YM2608_CSM);
		add(0x56, i, std::move(chip), sys, clock);
	});
	each(0x4C, [&](int i, double clock, uint32_t) {
		auto chip = std::make_unique<OPN>();
		chip->ssgFirst = 6;
		chip->ssg.div = 64;
		chip->ym2610 = true;
		chip->adpcmA = MakeAdpcmA();
		chip->adpcmB = MakeDeltaT(8, 144, true, true);
		const DivSystem sys = opnSystem(*chip, 0x58, i, DIV_SYSTEM_YM2610B, DIV_SYSTEM_YM2610B_EXT, DIV_SYSTEM_YM2610B_CSM);
		add(0x58, i, std::move(chip), sys, clock);
	});
	auto opl = [&](int cmd, int i, double clock, DivSystem plain, DivSystem withDrums, std::unique_ptr<OPL> chip) {
		chip->drums = rhythm.count({cmd, i}) != 0;
		const DivSystem sys = chip->drums ? withDrums : plain;
		add(cmd, i, std::move(chip), sys, clock);
	};
	each(0x50, [&](int i, double clock, uint32_t) { opl(0x5A, i, clock, DIV_SYSTEM_OPL2, DIV_SYSTEM_OPL2_DRUMS, std::make_unique<OPL>()); });
	each(0x54, [&](int i, double clock, uint32_t) { opl(0x5B, i, clock, DIV_SYSTEM_OPL, DIV_SYSTEM_OPL_DRUMS, std::make_unique<OPL>()); });
	each(0x58, [&](int i, double clock, uint32_t) {
		auto chip = std::make_unique<OPL>();
		chip->adpcm = MakeDeltaT(5, 72, false, false);
		opl(0x5C, i, clock, DIV_SYSTEM_Y8950, DIV_SYSTEM_Y8950_DRUMS, std::move(chip));
	});
	each(0x5C, [&](int i, double clock, uint32_t) {
		auto chip = std::make_unique<OPL>();
		chip->opl3 = true;
		chip->div = 288;
		opl(0x5E, i, clock, DIV_SYSTEM_OPL3, DIV_SYSTEM_OPL3_DRUMS, std::move(chip));
	});
	// Bit 31 of the YM2413 clock marks the VRC7 variant with its own patch set.
	each(0x10, [&](int i, double clock, uint32_t c) {
		auto chip = std::make_unique<OPLL>();
		chip->drums = !(c & 0x80000000) && rhythm.count({0x51, i});
		const DivSystem sys = (c & 0x80000000) ? DIV_SYSTEM_VRC7 : (chip->drums ? DIV_SYSTEM_OPLL_DRUMS : DIV_SYSTEM_OPLL);
		add(0x51, i, std::move(chip), sys, clock);
	});
	std::string nesRam(0x10000, '\0');
	each(0x84, [&](int i, double clock, uint32_t) {
		auto chip = std::make_unique<NESAPU>();
		chip->ram = &nesRam;
		NESAPU *apu = chip.get();
		add(0xB4, i, std::move(chip), DIV_SYSTEM_NES, clock);
		if(fdsUsed.count(i))
		{
			// The FDS channel gets its own Furnace system; the APU decoder fills it.
			apu->fds = channels;
			add(0x1B4, i, std::make_unique<SideChannel>(), DIV_SYSTEM_FDS, clock);
		}
	});
	each(0x80, [&](int i, double clock, uint32_t) { add(0xB3, i, std::make_unique<GameBoy>(), DIV_SYSTEM_GB, clock); });
	each(0xA4, [&](int i, double clock, uint32_t) { add(0xB9, i, std::make_unique<HuC6280>(), DIV_SYSTEM_PCE, clock); });
	each(0x9C, [&](int i, double clock, uint32_t c) {
		auto chip = std::make_unique<SCC>();
		chip->plus = (c & 0x80000000) != 0;
		const DivSystem sys = chip->plus ? DIV_SYSTEM_SCC_PLUS : DIV_SYSTEM_SCC;
		add(0xD2, i, std::move(chip), sys, clock);
	});
	each(0x74, [&](int i, double clock, uint32_t) { add(0xA0, i, std::make_unique<AY8910>(), DIV_SYSTEM_AY8910, clock); });
	each(0xB0, [&](int i, double clock, uint32_t) { add(0xBB, i, std::make_unique<POKEY>(), DIV_SYSTEM_POKEY, clock); });
	// Sample chips, with libvgm's fixes for clocks stored by older VGM tools.
	each(0x38, [&](int i, double clock, uint32_t) { add(0xC0, i, MakeSegaPCM(header8(0x3C), header8(0x3E)), DIV_SYSTEM_SEGAPCM, clock); });
	each(0x40, [&](int i, double clock, uint32_t) { add(0xB0, i, MakeRF5C(false), DIV_SYSTEM_RF5C68, clock); });
	each(0x6C, [&](int i, double clock, uint32_t) { add(0xB1, i, MakeRF5C(true), DIV_SYSTEM_RF5C68, clock); });
	each(0x98, [&](int i, double clock, uint32_t c) { add(0xB8, i, MakeOKIM6295((c & 0x80000000) != 0), DIV_SYSTEM_MSM6295, clock); });
	each(0x68, [&](int i, double clock, uint32_t) { add(0x5D, i, MakeYMZ280B(), DIV_SYSTEM_YMZ280B, clock); });
	each(0xA8, [&](int i, double clock, uint32_t) {
		const int type = header8(0x96);
		if(type == 2) clock = clock == 44100 ? 25056500 : (clock < 1e6 ? clock * 576 : clock);
		else clock = clock == 21390 ? 12288000 : (clock < 1e6 ? clock * 576 : clock);
		add(0xD4, i, MakeC140(type), type == 2 ? DIV_SYSTEM_C219 : DIV_SYSTEM_C140, clock);
	});
	each(0xB4, [&](int i, double clock, uint32_t) { add(0xC4, i, MakeQSound(clock < 5e6), DIV_SYSTEM_QSOUND, clock < 5e6 ? clock * 15 : clock); });
	each(0x88, [&](int i, double clock, uint32_t) { add(0xB5, i, MakeMultiPCM(), DIV_SYSTEM_MULTIPCM, clock); });
	each(0x70, [&](int i, double clock, uint32_t) {
		auto [left, right] = MakePWM();
		Chip *decoder = left.get();
		add(0xB2, i, std::move(left), DIV_SYSTEM_PCM_DAC, clock);
		add(0x1B2, i, std::move(right), DIV_SYSTEM_PCM_DAC, clock);
		byCommand[{0xB2, i}] = decoder;
	});
	for(const auto &[off, name] : std::initializer_list<std::pair<size_t, const char *>>{{0x60, "YMF278B"},
			{0x64, "YMF271"}, 
			{0x8C, "uPD7759"}, {0x90, "OKIM6258"}, {0xA0, "K054539"},
			{0xAC, "K053260"}, {0xB8, "SCSP"}, {0xC0, "WonderSwan"}, {0xC4, "VSU"}, {0xC8, "SAA1099"},
			{0xCC, "ES5503"}, {0xD0, "ES5506"}, {0xD8, "X1-010"}, {0xDC, "C352"}, {0xE0, "GA20"}})
		if(clockAt(off)) unsupported.push_back(name);
	if(!unsupported.empty())
	{
		std::string list;
		for(const auto &u : unsupported) list += (list.empty() ? "" : ", ") + u;
		std::cerr << "Warning: these VGM chips are not converted: " << list << ".\n";
	}
	if(chips.empty()) throw std::runtime_error("The VGM uses no chip that the converter can read.");
	if(channels > DIV_MAX_CHANS) throw std::runtime_error("The VGM uses too many channels for one Furnace song.");

	// Chip balance. VGM players (libvgm) give each chip type a default volume,
	// which the extra header (v1.70) can override per chip. Furnace's VGM
	// export scales its own balance by a factor per chip, so systemVol is the
	// file's chip volume over Furnace's factor, normalized to a maximum of 1.
	{
		static constexpr uint16_t defaultVolume[41] = {0x80, 0x200, 0x100, 0x100, 0x180, 0xB0, 0x100, 0x80, 0x80, 0x100, 0x100, 0x100, 0x100, 0x100,
			0x100, 0x98, 0x80, 0xE0, 0x100, 0xC0, 0x100, 0x40, 0x11E, 0x1C0, 0x100, 0xA0, 0x100, 0x100, 0x100, 0x100, 0x100, 0x100, 0x20, 0x100,
			0x100, 0x100, 0x40, 0x20, 0x100, 0x40, 0x280};
		static const std::map<int, int> vgmType = {{0x50, 0}, {0x51, 1}, {0x52, 2}, {0x54, 3}, {0xC0, 4}, {0xB0, 5}, {0x55, 6}, {0x56, 7}, {0x58, 8},
			{0x5A, 9}, {0x5B, 10}, {0x5C, 11}, {0x5E, 12}, {0x5D, 15}, {0xB1, 16}, {0xA0, 18}, {0xB3, 19}, {0xB4, 20}, {0xB5, 21}, {0xB8, 24},
			{0xD2, 25}, {0xB9, 27}, {0xD4, 28}, {0xBB, 30}, {0xC4, 31}};
		// Furnace's export factors (vgmOps.cpp) where its chip id is right.
		auto furnaceFactor = [](DivSystem s, int type) {
			switch(s)
			{
				case DIV_SYSTEM_SMS: return 4.0;
				case DIV_SYSTEM_GB: return 0.75;
				case DIV_SYSTEM_PCE: return 0.98;
				case DIV_SYSTEM_NES: return 1.7;
				case DIV_SYSTEM_SEGAPCM: return 0.67;
				case DIV_SYSTEM_YM2612: case DIV_SYSTEM_YM2612_EXT: case DIV_SYSTEM_YM2612_CSM: return 1.6;
				case DIV_SYSTEM_OPLL: case DIV_SYSTEM_OPLL_DRUMS: case DIV_SYSTEM_VRC7: return 3.2;
				case DIV_SYSTEM_YMZ280B: return 0.72;
				case DIV_SYSTEM_RF5C68: return type == 16 ? 0.8 : 1.1;
				case DIV_SYSTEM_MULTIPCM: return 1.0;  // Furnace writes the YMF278B's id
				case DIV_SYSTEM_POKEY: return 0.8;
				default: return 1.0;
			}
		};
		std::map<std::pair<int, int>, uint16_t> fileVolume;  // (type, second chip) -> entry
		if(version >= 0x170 && U32(d, 0xBC) && 0xBC + U32(d, 0xBC) + 12 <= dataStart)
		{
			const size_t xh = 0xBC + U32(d, 0xBC);
			if(U32(d, xh) >= 12 && U32(d, xh + 8))
			{
				const size_t at = xh + 8 + U32(d, xh + 8);
				const int count = at < d.size() ? uint8_t(d[at]) : 0;
				for(int k = 0; k < count && at + 5 + 4 * k <= d.size(); ++k)
					fileVolume[{uint8_t(d[at + 1 + 4 * k]), uint8_t(d[at + 2 + 4 * k]) & 1}] = U16(d, at + 3 + 4 * k);
			}
		}
		std::vector<double> vol(song.systemLen, 1.0);
		double top = 0;
		for(size_t k = 0; k < chips.size(); ++k)
		{
			int type = -1, second = 0;
			for(const auto &[key, chip] : byCommand)
				if(chip == chips[k].get())
				{
					type = vgmType.count(key.first) ? vgmType.at(key.first) : -1;
					second = key.second;
				}
			double factor = 1;
			if(auto it = fileVolume.find({type, second}); type >= 0 && it != fileVolume.end())
				factor = (it->second & 0x8000) ? (it->second & 0x7FFF) / 256.0 : it->second / double(defaultVolume[type]);
			vol[k] = factor / furnaceFactor(chips[k]->system, type);
			top = std::max(top, vol[k]);
		}
		for(size_t k = 0; k < chips.size(); ++k) song.systemVol[k] = static_cast<float>(top > 0 ? vol[k] / top : 1.0);
	}
	song.recalcChans();

	// GD3 tag: English track title and author.
	if(const uint32_t gd3 = U32(d, 0x14); gd3 && 0x14 + gd3 + 12 < d.size() && d.compare(0x14 + gd3, 4, "Gd3 ") == 0)
	{
		size_t pos = 0x14 + gd3 + 12;
		auto next = [&] {
			std::string s;
			while(pos + 1 < d.size())
			{
				const uint16_t ch = U16(d, pos);
				pos += 2;
				if(!ch) break;
				if(ch < 0x80)
					s += static_cast<char>(ch);
				else if(ch < 0x800)
				{
					s += static_cast<char>(0xC0 | (ch >> 6));
					s += static_cast<char>(0x80 | (ch & 63));
				} else
				{
					s += static_cast<char>(0xE0 | (ch >> 12));
					s += static_cast<char>(0x80 | ((ch >> 6) & 63));
					s += static_cast<char>(0x80 | (ch & 63));
				}
			}
			return s;
		};
		std::string fields[8];
		for(auto &f : fields) f = next();
		song.name = !fields[0].empty() ? fields[0] : fields[2];
		song.author = fields[6];
	}

	// Pick the tick rate: the most common wait between register write bursts.
	if(tickRate <= 0)
	{
		std::map<int64_t, int> waits;
		int64_t pending = 0, clock = 0;
		std::vector<double> writes;  // seconds
		for(size_t pos = dataStart; pos < eof;)
		{
			const uint8_t cmd = uint8_t(d[pos]);
			int64_t wait = -1;
			size_t len = 1;
			if(cmd == 0x61) wait = U16(d, pos + 1), len = 3;
			else if(cmd == 0x62) wait = 735;
			else if(cmd == 0x63) wait = 882;
			else if(cmd >= 0x70 && cmd <= 0x7F) wait = (cmd & 15) + 1;
			else if(cmd == 0x66) break;
			else if(cmd == 0x67) len = 7 + (U32(d, pos + 3) & 0x7FFFFFFF);
			else if(cmd >= 0x80 && cmd <= 0x8F) wait = cmd & 15;
			else if(cmd >= 0x30 && cmd <= 0x3F) len = 2;
			else if((cmd >= 0x40 && cmd <= 0x4E) || (cmd >= 0x51 && cmd <= 0x5F) || (cmd >= 0xA0 && cmd <= 0xBF)) len = 3;
			else if(cmd == 0x4F || cmd == 0x50) len = 2;
			else if(cmd >= 0xC0 && cmd <= 0xDF) len = 4;
			else if(cmd >= 0xE0) len = 5;
			else if(cmd == 0x90 || cmd == 0x91 || cmd == 0x95) len = 5;
			else if(cmd == 0x92) len = 6;
			else if(cmd == 0x93) len = 11;
			else if(cmd == 0x94) len = 2;
			else if(cmd == 0x68) len = 12;
			const bool isWrite = wait < 0 ? !(cmd == 0x67 || cmd == 0x68 || (cmd >= 0x90 && cmd <= 0x95) || cmd == 0xE0) : (cmd >= 0x80 && cmd <= 0x8F);
			if(isWrite) writes.push_back(clock / vgmRate);
			if(wait >= 0)
			{
				pending += wait;
				clock += wait;
			} else if(pending)
			{
				if(pending >= 100 && pending <= 4410) ++waits[pending];
				pending = 0;
			}
			pos += len;
		}
		int64_t best = 735;
		int count = 0;
		for(const auto &[w, n] : waits)
			if(n > count)
			{
				best = w;
				count = n;
			}
		tickRate = std::clamp(vgmRate / best, 10.0, 300.0);
		// Writers whose bursts take a while (recorded CPU players such as SAP)
		// leave gaps shorter than their tick; the spacing of burst starts gives
		// it with its fraction (49.86 Hz rather than 50).
		const double starts = PickTickRate(writes, false);
		if(std::abs(starts / tickRate - 1) < 0.02)
		{
			tickRate = starts < 45 ? starts * std::ceil(50 / starts) : starts;
			// Sample midway between bursts, so jittery bursts never straddle a
			// tick; tick j samples at j / tickRate plus this phase.
			builder.tickPhase = PickTickPhase(writes, tickRate) - 1 / tickRate;
		}
		// Sparse writers (sample chips started now and then) still need fine
		// timing: use a multiple of the found rate.
		else if(tickRate < 50)
			tickRate *= std::ceil(50 / tickRate);
	}

	// Play the command stream, sampling every chip once per tick.
	auto &frames = builder.frames;
	std::string bank;  // YM2612 PCM data
	std::map<int, std::string> streamData;  // other data banks by type (0x01-0x3F)
	std::vector<std::pair<uint32_t, uint32_t>> blocks;  // offset, length of each PCM block
	std::vector<DacNote> dac[2];
	DacRecorder directDac[2];  // YM2612 register 0x2A writes
	uint32_t dacPos = 0;
	DacNote seekNote;
	int64_t lastDacWrite = -1;
	uint32_t dacWrites = 0;
	std::map<int, Stream> streams;
	int64_t now = 0;
	size_t &loopFrame = builder.loopFrame;
	bool &loopSet = builder.loopSet;
	auto finishSeekNote = [&] {
		if(dacWrites >= 16 && lastDacWrite > seekNote.start)
		{
			seekNote.length = dacWrites;
			seekNote.rate = dacWrites * vgmRate / double(lastDacWrite - seekNote.start);
			dac[0].push_back(seekNote);
		}
		dacWrites = 0;
	};
	auto advance = [&](int64_t samples) {
		const int64_t target = now + samples;
		while(true)
		{
			const int64_t boundary = static_cast<int64_t>(std::llround(((frames.size() + 1) / tickRate + builder.tickPhase) * vgmRate));
			if(boundary > target) break;
			builder.Tick(boundary / vgmRate);
		}
		now = target;
	};
	size_t pos = dataStart;
	bool ended = false;
	while(pos < eof && !ended)
	{
		if(!loopSet && loopOffset && pos >= loopOffset)
		{
			loopFrame = frames.size();
			loopSet = true;
		}
		const uint8_t cmd = uint8_t(d[pos]);
		auto write = [&](int id, int index, int port, int reg, int value) {
			if(auto it = byCommand.find({id, index}); it != byCommand.end())
			{
				it->second->time = now / vgmRate;
				it->second->Write(port, reg, value);
			}
		};
		auto twoOps = [&](int id, int index, int port) { write(id, index, port, uint8_t(d[pos + 1]), uint8_t(d[pos + 2])); };
		switch(cmd)
		{
			case 0x4F: write(0x50, 0, 1, 0, uint8_t(d[pos + 1])); pos += 2; break;
			case 0x3F: write(0x50, 1, 1, 0, uint8_t(d[pos + 1])); pos += 2; break;
			case 0x50: write(0x50, 0, 0, 0, uint8_t(d[pos + 1])); pos += 2; break;
			case 0x30: write(0x50, 1, 0, 0, uint8_t(d[pos + 1])); pos += 2; break;
			case 0x51: twoOps(0x51, 0, 0); pos += 3; break;
			case 0xA1: twoOps(0x51, 1, 0); pos += 3; break;
			case 0x52: case 0x53: case 0xA2: case 0xA3:
			{
				const int index = cmd >= 0xA0;
				twoOps(0x52, index, cmd & 1);
				// Samples written straight to the DAC register.
				if(!(cmd & 1) && uint8_t(d[pos + 1]) == 0x2A && ym2612[index] && ym2612[index]->dacEnabled)
					directDac[index].Add(now / vgmRate, static_cast<int16_t>((uint8_t(d[pos + 2]) - 128) * 256));
				pos += 3;
				break;
			}
			case 0x54: twoOps(0x54, 0, 0); pos += 3; break;
			case 0xA4: twoOps(0x54, 1, 0); pos += 3; break;
			case 0x55: twoOps(0x55, 0, 0); pos += 3; break;
			case 0xA5: twoOps(0x55, 1, 0); pos += 3; break;
			case 0x56: case 0x57: twoOps(0x56, 0, cmd & 1); pos += 3; break;
			case 0xA6: case 0xA7: twoOps(0x56, 1, cmd & 1); pos += 3; break;
			case 0x58: case 0x59: twoOps(0x58, 0, cmd & 1); pos += 3; break;
			case 0xA8: case 0xA9: twoOps(0x58, 1, cmd & 1); pos += 3; break;
			case 0x5A: twoOps(0x5A, 0, 0); pos += 3; break;
			case 0xAA: twoOps(0x5A, 1, 0); pos += 3; break;
			case 0x5B: twoOps(0x5B, 0, 0); pos += 3; break;
			case 0xAB: twoOps(0x5B, 1, 0); pos += 3; break;
			case 0x5C: twoOps(0x5C, 0, 0); pos += 3; break;
			case 0xAC: twoOps(0x5C, 1, 0); pos += 3; break;
			case 0x5E: case 0x5F: twoOps(0x5E, 0, cmd & 1); pos += 3; break;
			case 0xAE: case 0xAF: twoOps(0x5E, 1, cmd & 1); pos += 3; break;
			case 0xA0:
			{
				const uint8_t reg = uint8_t(d[pos + 1]);
				write(0xA0, reg >> 7, 0, reg & 0x7F, uint8_t(d[pos + 2]));
				pos += 3;
				break;
			}
			case 0xB3: case 0xB4: case 0xB9: case 0xBB:
			{
				const uint8_t reg = uint8_t(d[pos + 1]);
				write(cmd, reg >> 7, 0, reg & 0x7F, uint8_t(d[pos + 2]));
				pos += 3;
				break;
			}
			case 0xD2:
			{
				const uint8_t port = uint8_t(d[pos + 1]);
				write(0xD2, port >> 7, port & 0x7F, uint8_t(d[pos + 2]), uint8_t(d[pos + 3]));
				pos += 4;
				break;
			}
			case 0xC0:
			{
				const uint16_t address = U16(d, pos + 1);
				write(0xC0, address >> 15, 0, address & 0x7FFF, uint8_t(d[pos + 3]));
				pos += 4;
				break;
			}
			case 0xB0: case 0xB1: case 0xB8: case 0xB5:
			{
				const uint8_t reg = uint8_t(d[pos + 1]);
				write(cmd, cmd == 0xB8 || cmd == 0xB5 ? reg >> 7 : 0, 0, reg & 0x7F, uint8_t(d[pos + 2]));
				pos += 3;
				break;
			}
			case 0xC1: case 0xC2: write(cmd == 0xC1 ? 0xB0 : 0xB1, 0, 1, U16(d, pos + 1), uint8_t(d[pos + 3])); pos += 4; break;
			case 0x5D: case 0xAD: write(0x5D, cmd == 0xAD, 0, uint8_t(d[pos + 1]), uint8_t(d[pos + 2])); pos += 3; break;
			case 0xD4:
			{
				const uint8_t hi = uint8_t(d[pos + 1]);
				write(0xD4, hi >> 7, 0, ((hi & 0x7F) << 8) | uint8_t(d[pos + 2]), uint8_t(d[pos + 3]));
				pos += 4;
				break;
			}
			case 0xB2:
			{
				const uint8_t hi = uint8_t(d[pos + 1]);
				write(0xB2, hi >> 7, 0, (hi >> 4) & 7, ((hi & 15) << 8) | uint8_t(d[pos + 2]));
				pos += 3;
				break;
			}
			case 0xC3: write(0xB5, uint8_t(d[pos + 1]) >> 7, 1, uint8_t(d[pos + 1]) & 0x7F, U16(d, pos + 2)); pos += 4; break;
			case 0xC4: write(0xC4, 0, 0, uint8_t(d[pos + 3]), (uint8_t(d[pos + 1]) << 8) | uint8_t(d[pos + 2])); pos += 4; break;
			case 0x61: advance(U16(d, pos + 1)); pos += 3; break;
			case 0x62: advance(735); pos += 1; break;
			case 0x63: advance(882); pos += 1; break;
			case 0x66: ended = true; break;
			case 0x67:
			{
				const uint8_t type = uint8_t(d[pos + 2]);
				const uint32_t size = U32(d, pos + 3) & 0x7FFFFFFF;
				const int second = (U32(d, pos + 3) >> 31) & 1;
				const bool fits = pos + 7 + size <= d.size();
				auto block = [&](size_t at) { return reinterpret_cast<const uint8_t *>(d.data() + at); };
				// Chips by data block type: ROM images (0x80-0xBF) and RAM writes (0xC0-0xDF).
				static const std::map<int, int> blockChip = {{0x80, 0xC0}, {0x81, 0x56}, {0x82, 0x58}, {0x83, 0x58}, {0x86, 0x5D}, {0x88, 0x5C}, {0x89, 0xB5}, {0x8B, 0xB8}, {0x8D, 0xD4}, {0x8F, 0xC4}, {0xC0, 0xB0}, {0xC1, 0xB1}};
				if(type == 0x00 && fits)
				{
					blocks.push_back({static_cast<uint32_t>(bank.size()), size});
					bank.append(d, pos + 7, size);
				} else if(type < 0x40 && fits)
					streamData[type].append(d, pos + 7, size);
				else if(type == 0xC2 && size > 2 && fits)
				{
					// NES APU RAM: start address, then the bytes (DPCM samples).
					const uint32_t start = U16(d, pos + 7);
					for(uint32_t k = 0; k + 2 < size && start + k < nesRam.size(); ++k) nesRam[start + k] = d[pos + 9 + k];
				} else if(auto it = blockChip.find(type); it != blockChip.end() && fits)
				{
					auto target = byCommand.find({it->second, type < 0xC0 ? second : 0});
					if(target != byCommand.end()) target->second->time = now / vgmRate;
					if(target != byCommand.end() && type < 0xC0 && size > 8)
						target->second->Memory(type, U32(d, pos + 11), block(pos + 15), size - 8, U32(d, pos + 7));
					else if(target != byCommand.end() && type >= 0xC0 && size > 2)
						target->second->Memory(type, U16(d, pos + 7), block(pos + 9), size - 2, 0);
				}
				pos += 7 + size;
				break;
			}
			case 0x68:
			{
				// Copy from a data bank into chip RAM: type, read offset, write offset, size.
				auto u24 = [&](size_t at) { return U32(d, at) & 0xFFFFFF; };
				const int type = uint8_t(d[pos + 2]);
				const uint32_t from = u24(pos + 3), to = u24(pos + 6), size = u24(pos + 9) ? u24(pos + 9) : 0x1000000;
				const auto &src = streamData[type];
				if(from < src.size())
				{
					const uint32_t n = std::min<uint32_t>(size, static_cast<uint32_t>(src.size() - from));
					const auto *p = reinterpret_cast<const uint8_t *>(src.data() + from);
					if(type == 0x07)
						for(uint32_t k = 0; k < n && to + k < nesRam.size(); ++k) nesRam[to + k] = static_cast<char>(p[k]);
					else if(auto target = byCommand.find({type == 0x01 ? 0xB0 : 0xB1, 0}); (type == 0x01 || type == 0x02) && target != byCommand.end())
					{
						target->second->time = now / vgmRate;
						target->second->Memory(type == 0x01 ? 0xC0 : 0xC1, to, p, n, 0);
					}
				}
				pos += 12;
				break;
			}
			case 0xE0:
				finishSeekNote();
				dacPos = U32(d, pos + 1);
				pos += 5;
				break;
			case 0x90:
			{
				auto &s = streams[uint8_t(d[pos + 1])];
				const uint8_t type = uint8_t(d[pos + 2]);
				s.chip = (type & 0x7F) == 0x02 ? type >> 7 : -1;  // YM2612, bit 7 selects the second chip
				pos += 5;
				break;
			}
			case 0x91: streams[uint8_t(d[pos + 1])].bank = uint8_t(d[pos + 2]); pos += 5; break;
			case 0x92: streams[uint8_t(d[pos + 1])].freq = U32(d, pos + 2); pos += 6; break;
			case 0x93:
			{
				const auto &s = streams[uint8_t(d[pos + 1])];
				const uint32_t start = U32(d, pos + 2), length = U32(d, pos + 7);
				const int mode = uint8_t(d[pos + 6]);
				if(s.chip >= 0 && s.bank == 0 && start != 0xFFFFFFFF && s.freq > 0)
				{
					// Length in commands (1) or bytes (3); mode 2 is milliseconds.
					uint32_t bytes = length;
					if((mode & 3) == 2) bytes = static_cast<uint32_t>(length * s.freq / 1000);
					if((mode & 3) == 3) bytes = start < bank.size() ? static_cast<uint32_t>(bank.size() - start) : 0;
					dac[s.chip].push_back({now, start, bytes, s.freq, (mode & 0x80) != 0});
				}
				pos += 11;
				break;
			}
			case 0x94:
			{
				const auto &s = streams[uint8_t(d[pos + 1])];
				if(s.chip >= 0 && !dac[s.chip].empty() && dac[s.chip].back().stop < 0) dac[s.chip].back().stop = now;
				pos += 2;
				break;
			}
			case 0x95:
			{
				const auto &s = streams[uint8_t(d[pos + 1])];
				const uint16_t block = U16(d, pos + 2);
				if(s.chip >= 0 && s.bank == 0 && block < blocks.size() && s.freq > 0)
					dac[s.chip].push_back({now, blocks[block].first, blocks[block].second, s.freq, (uint8_t(d[pos + 4]) & 1) != 0});
				pos += 5;
				break;
			}
			default:
				if(cmd >= 0x70 && cmd <= 0x7F)
				{
					advance((cmd & 15) + 1);
					pos += 1;
				} else if(cmd >= 0x80 && cmd <= 0x8F)
				{
					// A pause of 50 ms ends a note; the next write starts one.
					if(dacWrites && now - lastDacWrite > 2205) finishSeekNote();
					if(!dacWrites) seekNote = DacNote{now, dacPos, 0, 0};
					++dacPos;
					++dacWrites;
					lastDacWrite = now;
					advance(cmd & 15);
					pos += 1;
				} else if(cmd >= 0x30 && cmd <= 0x3F)
					pos += 2;
				else if((cmd >= 0x40 && cmd <= 0x4E) || (cmd >= 0xA0 && cmd <= 0xBF))
					pos += 3;
				else if(cmd >= 0xC0 && cmd <= 0xDF)
					pos += 4;
				else if(cmd >= 0xE1)
					pos += 5;
				else
					pos += 1;
		}
	}
	finishSeekNote();
	advance(static_cast<int64_t>(std::ceil(vgmRate / tickRate)));
	builder.FinishChips();
	if(frames.empty()) throw std::runtime_error("The VGM contains no music.");

	// Direct register 0x2A writes join the DAC notes, their bytes appended
	// to the PCM data (identical notes share them).
	for(int i = 0; i < 2; ++i)
	{
		directDac[i].Flush();
		std::map<std::string, uint32_t> where;
		for(const auto &n : directDac[i].notes)
		{
			std::string bytes(n.pcm.size(), '\0');
			for(size_t k = 0; k < n.pcm.size(); ++k) bytes[k] = static_cast<char>(n.pcm[k] / 256 + 128);
			auto [it, fresh] = where.try_emplace(bytes, static_cast<uint32_t>(bank.size()));
			if(fresh) bank += bytes;
			DacNote note;
			note.start = static_cast<int64_t>(std::llround(n.start * vgmRate));
			note.offset = it->second;
			note.length = static_cast<uint32_t>(bytes.size());
			note.rate = n.rate;
			dac[i].push_back(note);
		}
	}

	// DAC notes take over FM channel 6 for their duration.
	std::map<std::pair<uint32_t, uint64_t>, int> dacSample;
	for(int i = 0; i < 2; ++i)
	{
		if(!ym2612[i]) continue;
		const int chan = ym2612[i]->first + 5 + ym2612[i]->ext;
		auto &notes = dac[i];
		std::sort(notes.begin(), notes.end(), [](const DacNote &a, const DacNote &b) { return a.start < b.start; });
		for(size_t k = 0; k < notes.size(); ++k)
		{
			auto n = notes[k];
			if(n.offset >= bank.size() || !n.length || n.rate <= 0) continue;
			n.length = std::min<uint32_t>(n.length, static_cast<uint32_t>(bank.size() - n.offset));
			auto [it, fresh] = dacSample.try_emplace({n.offset, n.length * 2 + (n.loop ? 1 : 0)}, -1);
			if(fresh)
			{
				auto *s = new DivSample;
				s->name = "DAC " + std::to_string(song.sample.size() + 1);
				s->depth = DIV_SAMPLE_DEPTH_8BIT;
				s->init(static_cast<int>(n.length));
				for(uint32_t j = 0; j < n.length; ++j) s->data8[j] = static_cast<signed char>(uint8_t(bank[n.offset + j]) - 128);
				s->centerRate = std::max(1, static_cast<int>(std::lround(n.rate)));
				if(n.loop)
				{
					s->loop = true;
					s->loopStart = 0;
					s->loopEnd = static_cast<int>(n.length);
				}
				const int sampleIndex = static_cast<int>(song.sample.size());
				song.sample.push_back(s);
				song.sampleLen = static_cast<int>(song.sample.size());
				it->second = instruments.Get("dac" + std::to_string(sampleIndex), [&] {
					auto *x = new DivInstrument;
					x->type = DIV_INS_AMIGA;
					x->name = s->name;
					x->amiga.initSample = static_cast<short>(sampleIndex);
					return x;
				});
			}
			const double centre = song.sample[song.ins[it->second]->amiga.initSample]->centerRate;
			size_t f0 = static_cast<size_t>(n.start * tickRate / vgmRate);
			const double duration = n.loop ? 1e9 : n.length / n.rate;
			size_t f1 = static_cast<size_t>(std::min(1e12, (n.start / vgmRate + duration) * tickRate)) + 1;
			if(n.stop >= 0) f1 = std::min(f1, static_cast<size_t>(n.stop * tickRate / vgmRate));
			if(k + 1 < notes.size()) f1 = std::min(f1, static_cast<size_t>(notes[k + 1].start * tickRate / vgmRate));
			for(size_t f = f0; f < std::min(f1, frames.size()); ++f)
			{
				auto &t = frames[f][chan];
				t = ChanTick{};
				t.on = true;
				t.trigger = f == f0;
				t.hz = n.rate;
				t.note = -2;  // marker: pitch relative to the sample
				t.vol = 127;
				t.ins = it->second;
				(void)centre;
			}
		}
	}
	return builder.Finish("VGM", tickRate);
}
}  // namespace conv
