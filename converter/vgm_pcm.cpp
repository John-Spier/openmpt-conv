// VGM decoders for sample-playing chips. When a voice starts, the sample it
// plays is cut out of the chip's ROM or RAM image, deduplicated, and becomes
// one Furnace instrument on the same chip. Pitch is the playback rate relative
// to the sample's rate at first use.
//
// Register semantics follow libvgm's cores (https://github.com/ValleyBell/libvgm,
// BSD-3-Clause, derived from MAME) and its VGM player's header handling.
#include "vgm_chip.h"

#include <array>
#include <cstring>
#include <iostream>
#include <sstream>

namespace conv::vgm
{
namespace
{
constexpr uint32_t maxImage = 64u << 20;

void Store(std::string &image, uint32_t start, const uint8_t *data, size_t size, uint32_t total, char fill)
{
	if(start >= maxImage) return;
	size = std::min<size_t>(size, maxImage - start);
	const size_t need = std::max<size_t>(std::min(total, maxImage), start + size);
	if(image.size() < need) image.resize(need, fill);
	std::copy(data, data + size, image.begin() + start);
}

// Smallest power of two minus one that covers the image, like MAME's ROM masks.
uint32_t Mask(const std::string &image)
{
	uint32_t m = 1;
	while(m < image.size() && m < maxImage) m <<= 1;
	return m - 1;
}

std::string Hex(uint32_t v)
{
	std::ostringstream s;
	s << std::hex << std::uppercase << v;
	return s.str();
}

DivSample *NewSample(const std::string &name, DivSampleDepth depth, int samples, double rate, int loopStart, int loopEnd)
{
	auto *s = new DivSample;
	s->name = name;
	s->depth = depth;
	s->init(std::max(1, samples));
	s->centerRate = std::max(1, static_cast<int>(std::lround(rate)));
	if(loopStart >= 0 && loopStart < loopEnd)
	{
		s->loop = true;
		s->loopStart = loopStart;
		s->loopEnd = loopEnd;
		s->loopMode = DIV_SAMPLE_LOOP_FORWARD;
	}
	return s;
}

// Sample cut from 8-bit memory: bytes are converted by decode(). A loop that
// starts outside [start, end) is appended, so the result plays the same.
template<typename Read, typename Decode>
DivSample *Cut8(const std::string &name, Read read, uint32_t length, int64_t loop, uint32_t loopLength, double rate, Decode decode)
{
	const uint32_t total = length + loopLength;
	auto *s = NewSample(name, DIV_SAMPLE_DEPTH_16BIT, static_cast<int>(total), rate, static_cast<int>(loop), static_cast<int>(total));
	for(uint32_t i = 0; i < total; ++i) s->data16[i] = static_cast<short>(decode(read(i)));
	return s;
}

int SignedByte(uint8_t b) { return static_cast<int8_t>(b) * 256; }

// Sega PCM (315-5218): 16 voices of 8-bit unsigned PCM.
struct SegaPCM final : Chip
{
	uint8_t ram[0x800];
	std::string rom;
	int bankShift, bankMask;
	PcmVoice voice[16];
	bool pending[16]{};
	double startTime[16]{};
	SegaPCM(int shift, int mask) : bankShift(shift)
	{
		std::memset(ram, 0xFF, sizeof(ram));
		bankMask = (mask ? mask : 0x70) & (0x1FFFFF >> shift);
	}
	void Memory(int, uint32_t start, const uint8_t *data, size_t size, uint32_t total) override { Store(rom, start, data, size, total, char(0x80)); }
	void Advance(double t) override
	{
		for(int c = 0; c < 16; ++c)
		{
			const bool was = voice[c].on;
			voice[c].Run(t);
			if(was && !voice[c].on && !pending[c]) ram[0x86 + 8 * c] |= 1;  // the chip disables a finished one-shot
		}
	}
	void Write(int, int reg, int value) override
	{
		Advance(time);
		reg &= 0x7FF;
		if(reg >= 0x100)
		{
			ram[reg] = static_cast<uint8_t>(value);
			return;
		}
		const int c = (reg & 0x7F) >> 3, r = (reg & 7) | (reg & 0x80);
		const uint8_t old = ram[reg];
		ram[reg] = static_cast<uint8_t>(value);
		auto start = [&] {
			pending[c] = true;
			startTime[c] = time;
		};
		if(r == 0x86)
		{
			if((old & 1) && !(value & 1)) start();
			else if(!(old & 1) && (value & 1)) voice[c].on = pending[c] = false;
		} else if((r == 0x84 || r == 0x85) && !(ram[0x86 + 8 * c] & 1))
			start();
		Refresh(c);
	}
	void Refresh(int c)
	{
		const uint8_t *r = ram + 8 * c;
		auto &v = voice[c];
		v.rate = clock / 128 * r[7] / 256.0;
		const int l = r[2] & 0x7F, rr = r[3] & 0x7F;
		v.vol = std::max(l, rr);
		v.pan = Pan(l, rr);
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		for(int c = 0; c < 16; ++c)
		{
			auto &v = voice[c];
			if(pending[c])
			{
				pending[c] = false;
				const uint8_t *r = ram + 8 * c;
				const uint32_t bank = static_cast<uint32_t>(r[0x86] & bankMask) << bankShift;
				const uint32_t from = r[0x84] | (r[0x85] << 8), loop = r[4] | (r[5] << 8);
				// The voice ends when the address's high byte reaches the end register + 1.
				const uint32_t end = ((r[6] + 1) & 0xFF) << 8;
				const uint32_t length = (from >> 8) == (end >> 8) ? 0 : ((end - from - 1) & 0xFFFF) + 1;
				int64_t loopStart = -1;
				uint32_t extra = 0, loopFrom = from;
				if(!(r[0x86] & 2))
				{
					const uint32_t rel = (loop - from) & 0xFFFF;
					if(rel < length) loopStart = rel;
					else
					{
						loopStart = length;
						extra = ((end - loop - 1) & 0xFFFF) + 1;
						loopFrom = loop;
					}
				}
				const std::string key = std::to_string(first) + "spcm" + Hex(bank | from) + ',' + Hex(length) + ',' + std::to_string(loopStart) + ',' + Hex(loopFrom);
				const double rate = v.rate > 0 ? v.rate : clock / 128;
				const int i = !length ? -1 : ins.Pcm(key, DIV_INS_SEGAPCM, [&] {
					auto read = [&](uint32_t k) {
						const uint32_t a = k < length ? from + k : loopFrom + (k - length);
						const uint32_t at = bank | (a & 0xFFFF);
						return at < rom.size() ? uint8_t(rom[at]) : uint8_t(0x80);
					};
					return Cut8("SegaPCM " + Hex(bank | from), read, length, loopStart, extra, rate, [](uint8_t b) { return (int(b) - 128) * 256; });
				});
				v.Start(startTime[c], length + extra, static_cast<double>(loopStart), i);
				v.Run(time);
			}
			v.Tick(out[first + c]);
		}
	}
};

// Ricoh RF5C68 and RF5C164: 8 voices playing from 64 KiB of RAM, 8-bit
// sign-magnitude samples ended by 0xFF.
//
// Drivers that stream audio rewrite RAM while a voice plays it (ring
// buffers). Every voice therefore records the bytes it reads as it plays. If
// RAM it reads changes during the note, the recording replaces the sample cut
// at key-on, so the note sounds as it did on the chip.
struct RF5C final : Chip
{
	bool rf5c164;
	std::string ram = std::string(0x10000, '\0');
	struct Regs
	{
		uint8_t env = 0, pan = 0, start = 0;
		uint16_t step = 0, loop = 0;
	} ch[8];
	uint8_t cbank = 0, wbank = 0, keys = 0xFF;
	bool enable = false;
	PcmVoice voice[8];
	struct Play
	{
		bool pending = false, dirty = false;
		double startTime = 0, frac = 0, rate = 0;
		uint32_t addr = 0;
		std::string read;            // bytes played so far
		uint32_t from = 0, length = 0, loopFrom = 0, loopLength = 0;  // RAM the key-on cut covers
		size_t startFrame = 0;
		int staticIns = -1;          // instrument of the key-on cut
		std::string cut;             // its bytes
		int64_t cutLoop = -1;
		int stream = -1;             // instrument of the recording, once dirty
	} play[8];
	struct Recording
	{
		int ins;
		std::string data;
	};
	std::vector<Recording> recordings;
	std::vector<int> spare;  // stream instruments to reuse
	struct CutUse
	{
		std::string data;
		size_t played = 0;
		bool full = false;  // some note played the whole cut
	};
	std::map<int, CutUse> cutUse;
	Instruments *table = nullptr;
	int streams = 0;
	explicit RF5C(bool rf5c164) : rf5c164(rf5c164) {}
	void Flags(DivConfig &flags) const override
	{
		Chip::Flags(flags);
		flags.set("chipType", rf5c164 ? 1 : 0);
	}
	static bool Covers(uint32_t from, uint32_t length, uint32_t a) { return ((a - from) & 0xFFFF) < length; }
	void Touch(uint32_t a)
	{
		for(int i = 0; i < 8; ++i)
		{
			auto &p = play[i];
			if(!voice[i].on || p.dirty || !(Covers(p.from, p.length, a) || Covers(p.loopFrom, p.loopLength, a))) continue;
			// A one-shot that already played to its end does not hear the write.
			if(p.cutLoop < 0 && !p.cut.empty() && p.read.size() >= p.cut.size()) continue;
			p.dirty = true;
		}
	}
	void Memory(int, uint32_t start, const uint8_t *data, size_t size, uint32_t) override
	{
		Advance(time);
		start |= wbank << 12;  // libvgm adds the current memory bank to RAM writes
		for(size_t i = 0; i < size; ++i)
		{
			const uint32_t a = (start + i) & 0xFFFF;
			if(uint8_t(ram[a]) != data[i]) Touch(a);
			ram[a] = static_cast<char>(data[i]);
		}
	}
	// Plays voice i up to time t like the chip: one byte per address step,
	// jumping to the loop address at the 0xFF marker.
	void Step(int i, double t)
	{
		auto &v = voice[i];
		auto &p = play[i];
		const double dt = t - v.last;
		v.last = t;
		if(!v.on || dt <= 0 || v.rate <= 0) return;
		p.frac += v.rate * dt;
		while(p.frac >= 1)
		{
			uint8_t b = uint8_t(ram[p.addr]);
			if(b == 0xFF)
			{
				p.addr = ch[i].loop;
				b = uint8_t(ram[p.addr]);
				if(b == 0xFF)
				{
					Stop(i);
					return;
				}
			}
			if(p.read.size() < (64u << 20)) p.read += static_cast<char>(b);
			p.addr = (p.addr + 1) & 0xFFFF;
			p.frac -= 1;
		}
	}
	void Advance(double t) override
	{
		for(int i = 0; i < 8; ++i) Step(i, t);
	}
	// Ends voice i. A streamed note keeps the key-on sample if it played the
	// same bytes, shares an earlier recording that starts the same way, or
	// gets its own recording.
	void Stop(int i)
	{
		auto &p = play[i];
		voice[i].on = false;
		p.pending = false;
		const std::string &rec = p.read;
		if(p.stream < 0 && p.staticIns >= 0)
		{
			auto &use = cutUse[p.staticIns];
			use.played = std::max(use.played, rec.size());
			use.full |= rec.size() >= p.cut.size();
			if(use.data.empty()) use.data = p.cut;
		}
		if(p.stream < 0 || !table) return;
		auto retarget = [&](int to) {
			if(frames)
				for(size_t f = p.startFrame; f < frames->size(); ++f)
					if((*frames)[f][first + i].ins == p.stream) (*frames)[f][first + i].ins = to;
			spare.push_back(p.stream);
			p.stream = -1;
		};
		// The key-on cut is kept if the note played all of it unchanged. A note
		// that played part of it shares recordings instead, which take less memory.
		bool same = p.staticIns >= 0 && rec.size() >= p.cut.size();
		for(size_t k = 0; same && k < rec.size(); ++k)
		{
			char expect = 0;
			if(k < p.cut.size()) expect = p.cut[k];
			else if(p.cutLoop >= 0 && p.cutLoop < static_cast<int64_t>(p.cut.size())) expect = p.cut[p.cutLoop + (k - p.cut.size()) % (p.cut.size() - p.cutLoop)];
			same = (uint8_t(rec[k]) & 0x7F) == 0 ? (uint8_t(expect) & 0x7F) == 0 : rec[k] == expect;
		}
		if(same)
		{
			retarget(p.staticIns);
			cutUse[p.staticIns].full = true;
			if(cutUse[p.staticIns].data.empty()) cutUse[p.staticIns].data = p.cut;
			return;
		}
		for(auto &r : recordings)
		{
			const size_t n = std::min(r.data.size(), rec.size());
			if(r.data.compare(0, n, rec, 0, n) != 0) continue;
			if(rec.size() > r.data.size())
			{
				r.data = rec;
				Fill(r.ins, rec);
			}
			retarget(r.ins);
			return;
		}
		recordings.push_back({p.stream, rec});
		Fill(p.stream, rec);
		p.stream = -1;
	}
	void Fill(int insIndex, const std::string &data)
	{
		DivSong &song = table->Song();
		DivSample *s = song.sample[song.ins[insIndex]->amiga.initSample];
		s->init(std::max<int>(1, static_cast<int>(data.size())));
		s->loop = false;
		for(size_t k = 0; k < data.size(); ++k)
		{
			const uint8_t b = uint8_t(data[k]);
			s->data16[k] = static_cast<short>(((b & 0x80) ? (b & 0x7F) : -(b & 0x7F)) * 256);
		}
	}
	void Finish(Instruments &) override
	{
		for(int i = 0; i < 8; ++i) Stop(i);
		// Key-on cuts that no note played to the end hold RAM the song never
		// hears (stale ring buffer contents). Trim them to what was played and
		// merge them with recordings that start the same way.
		for(auto &[insIndex, use] : cutUse)
		{
			if(use.full || !table || use.played >= use.data.size()) continue;
			const size_t keep = std::min(use.data.size(), use.played + use.played / 64 + 64);
			const std::string trimmed = use.data.substr(0, keep);
			int target = -1;
			for(auto &r : recordings)
			{
				const size_t n = std::min(r.data.size(), trimmed.size());
				if(r.data.compare(0, n, trimmed, 0, n) != 0) continue;
				if(trimmed.size() > r.data.size())
				{
					r.data = trimmed;
					Fill(r.ins, trimmed);
				}
				target = r.ins;
				break;
			}
			if(target < 0)
			{
				Fill(insIndex, trimmed);
				recordings.push_back({insIndex, trimmed});
				continue;
			}
			if(frames)
				for(auto &f : *frames)
					for(int c = 0; c < 8; ++c)
						if(f[first + c].ins == insIndex) f[first + c].ins = target;
		}
		if(streams)
		{
			size_t bytes = 0;
			for(const auto &r : recordings) bytes += r.data.size();
			std::cerr << (rf5c164 ? "RF5C164" : "RF5C68") << ": " << streams << " notes play audio streamed into RAM. With the samples they share, that is " << recordings.size() << " samples of " << (bytes + 1023) / 1024 << " KiB.\n";
			if(bytes > 0x10000) std::cerr << "Warning: that is more than the chip's 64 KiB, so hardware cannot hold them. Assign them to a chip with more sample memory with --chips.\n";
		}
		for(int s : spare) table->Song().ins[s]->name = "(unused)";
	}
	void Write(int port, int reg, int value) override
	{
		Advance(time);
		if(port == 1)
		{
			const uint32_t a = (wbank << 12) | (reg & 0xFFF);
			if(uint8_t(ram[a]) != value) Touch(a);
			ram[a] = static_cast<char>(value);
			return;
		}
		auto &c = ch[cbank];
		switch(reg)
		{
			case 0: c.env = static_cast<uint8_t>(value); break;
			case 1: c.pan = static_cast<uint8_t>(value); break;
			case 2: c.step = static_cast<uint16_t>((c.step & 0xFF00) | value); break;
			case 3: c.step = static_cast<uint16_t>((c.step & 0x00FF) | (value << 8)); break;
			case 4: c.loop = static_cast<uint16_t>((c.loop & 0xFF00) | value); break;
			case 5: c.loop = static_cast<uint16_t>((c.loop & 0x00FF) | (value << 8)); break;
			case 6: c.start = static_cast<uint8_t>(value); break;
			case 7:
				enable = (value & 0x80) != 0;
				if(value & 0x40) cbank = value & 7;
				else wbank = value & 15;
				break;
			case 8:
				for(int i = 0; i < 8; ++i)
				{
					const bool on = !((value >> i) & 1), was = !((keys >> i) & 1);
					if(on && !was)
					{
						Stop(i);
						auto &p = play[i];
						p = Play{};
						p.pending = true;
						p.startTime = time;
						p.addr = ch[i].start << 8;
						voice[i].on = true;
						voice[i].last = time;
					} else if(!on && was)
						Stop(i);
				}
				keys = static_cast<uint8_t>(value);
				break;
			default: break;
		}
		for(int i = 0; i < 8; ++i) Refresh(i);
	}
	void Refresh(int i)
	{
		auto &v = voice[i];
		v.rate = clock / 384 * ch[i].step / 2048.0;
		const double l = ch[i].env * (ch[i].pan & 15) / 15.0, r = ch[i].env * (ch[i].pan >> 4) / 15.0;
		v.vol = static_cast<int>(std::lround(std::max(l, r)));
		v.pan = Pan(l, r);
	}
	// The sample RAM holds at key-on: up to the 0xFF marker, then the loop.
	int Cut(int i, Instruments &ins)
	{
		auto &p = play[i];
		std::string data;
		const uint32_t from = ch[i].start << 8;
		for(uint32_t a = from; data.size() < 0x10000 && uint8_t(ram[a]) != 0xFF; a = (a + 1) & 0xFFFF) data += ram[a];
		p.from = from;
		p.length = static_cast<uint32_t>(data.size());
		int64_t loopStart = -1;
		const uint32_t loop = ch[i].loop, rel = (loop - from) & 0xFFFF;
		if(uint8_t(ram[loop]) != 0xFF)
		{
			if(rel < data.size())
				loopStart = rel;
			else
			{
				loopStart = static_cast<int64_t>(data.size());
				for(uint32_t a = loop; data.size() < 0x20000 && uint8_t(ram[a]) != 0xFF; a = (a + 1) & 0xFFFF) data += ram[a];
				p.loopFrom = loop;
				p.loopLength = static_cast<uint32_t>(data.size() - loopStart);
			}
			// A loop over silence is how drivers end a sample.
			bool silent = true;
			for(size_t k = static_cast<size_t>(loopStart); k < data.size() && silent; ++k) silent = (uint8_t(data[k]) & 0x7F) == 0;
			if(silent)
			{
				data.resize(static_cast<size_t>(loopStart));
				loopStart = -1;
			}
		}
		p.cut = data;
		p.cutLoop = loopStart;
		if(data.empty()) return -1;
		const double rate = voice[i].rate > 0 ? voice[i].rate : clock / 384;
		const uint32_t length = static_cast<uint32_t>(data.size());
		return ins.Pcm(std::to_string(first) + "rf5c" + Hash(data) + ',' + std::to_string(loopStart), DIV_INS_RF5C68, [&] {
			return Cut8(std::string(rf5c164 ? "RF5C164 " : "RF5C68 ") + Hex(from), [&](uint32_t k) { return uint8_t(data[k]); }, length, loopStart, 0, rate,
				[](uint8_t b) { return ((b & 0x80) ? (b & 0x7F) : -(b & 0x7F)) * 256; });
		});
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		const size_t frame = frames ? frames->size() : 0;
		table = &ins;
		for(int i = 0; i < 8; ++i)
		{
			auto &v = voice[i];
			auto &p = play[i];
			if(p.pending)
			{
				p.pending = false;
				p.startFrame = frame;
				p.rate = v.rate > 0 ? v.rate : clock / 384;
				v.ins = p.staticIns = Cut(i, ins);
				v.edge = true;
				if(v.ins < 0) p.dirty = true;  // nothing there yet: the driver fills RAM as it plays
			}
			if(v.on && p.dirty && p.stream < 0)
			{
				// Switch the note to a recording, also in the ticks already written.
				const std::string name = std::string(rf5c164 ? "RF5C164 stream " : "RF5C68 stream ") + std::to_string(++streams);
				const double rate = p.rate;
				if(!spare.empty())
				{
					p.stream = spare.back();
					spare.pop_back();
					DivSong &song = ins.Song();
					song.ins[p.stream]->name = name;
					DivSample *s = song.sample[song.ins[p.stream]->amiga.initSample];
					s->name = name;
					s->centerRate = std::max(1, static_cast<int>(std::lround(rate)));
				} else
					p.stream = ins.Pcm(std::to_string(first) + name, DIV_INS_RF5C68, [&] { return NewSample(name, DIV_SAMPLE_DEPTH_16BIT, 1, rate, -1, -1); });
				if(frames)
					for(size_t f = p.startFrame; f < frames->size(); ++f)
						if((*frames)[f][first + i].ins == v.ins) (*frames)[f][first + i].ins = p.stream;
				v.ins = p.stream;
			}
			v.Tick(out[first + i]);
			if(!enable) out[first + i].on = false;
		}
	}
};

// OKI MSM6295: 4 voices of 4-bit ADPCM at a fixed rate, started by phrase number.
struct OKIM6295 final : Chip
{
	std::string rom;
	bool pin7;
	int command = -1;
	uint32_t bankOffset = 0;
	uint8_t nmkMode = 0, nmkBank[4]{}, clockBytes[4]{};
	PcmVoice voice[4];
	explicit OKIM6295(bool pin7) : pin7(pin7) {}
	double Rate() const { return clock / (pin7 ? 132 : 165); }
	void Flags(DivConfig &flags) const override
	{
		Chip::Flags(flags);
		flags.set("rateSel", !pin7);
	}
	void Memory(int, uint32_t start, const uint8_t *data, size_t size, uint32_t total) override { Store(rom, start, data, size, total, char(0xFF)); }
	uint8_t Read(uint32_t offset) const
	{
		uint32_t at;
		if(!nmkMode)
			at = bankOffset | offset;
		else
		{
			uint32_t bank;
			if(offset < 0x400 && (nmkMode & 0x80))
			{
				bank = offset >> 8;
				at = offset & 0x3FF;
			} else
			{
				bank = offset >> 16;
				at = offset & 0xFFFF;
			}
			at |= nmkBank[bank & 3] << 16;
		}
		return at < rom.size() ? uint8_t(rom[at]) : 0;
	}
	void Advance(double t) override
	{
		for(auto &v : voice) v.Run(t);
	}
	void Write(int, int reg, int value) override
	{
		Advance(time);
		switch(reg)
		{
			case 0x00: Command(static_cast<uint8_t>(value)); break;
			case 0x08: case 0x09: case 0x0A: clockBytes[reg & 3] = static_cast<uint8_t>(value); break;
			case 0x0B:
				clockBytes[3] = static_cast<uint8_t>(value);
				if(const uint32_t c = clockBytes[0] | clockBytes[1] << 8 | clockBytes[2] << 16 | uint32_t(clockBytes[3]) << 24) clock = c;
				break;
			case 0x0C: pin7 = value != 0; break;
			case 0x0E: nmkMode = static_cast<uint8_t>(value); break;
			case 0x0F: bankOffset = static_cast<uint32_t>(value) << 18; break;
			case 0x10: case 0x11: case 0x12: case 0x13: nmkBank[reg & 3] = static_cast<uint8_t>(value); break;
			default: break;
		}
		for(auto &v : voice) v.rate = Rate();
	}
	struct Start
	{
		int voice;
		uint32_t start, stop;
		int vol;
		double time;
	};
	std::vector<Start> starts;
	void Command(uint8_t data)
	{
		if(command >= 0)
		{
			const int mask = data >> 4;
			for(int i = 0; i < 4; ++i)
			{
				if(!((mask >> i) & 1) || voice[i].on) continue;
				const uint32_t base = command * 8;
				const uint32_t start = ((Read(base) << 16) | (Read(base + 1) << 8) | Read(base + 2)) & 0x3FFFF;
				const uint32_t stop = ((Read(base + 3) << 16) | (Read(base + 4) << 8) | Read(base + 5)) & 0x3FFFF;
				if(start >= stop) continue;
				static constexpr int levels[16] = {8, 7, 6, 5, 4, 3, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0};
				starts.push_back({i, start, stop, levels[data & 15], time});
				// Mark the voice busy now: the chip ignores starts on playing voices.
				voice[i].on = true;
				voice[i].length = 1e30;
			}
			command = -1;
		} else if(data & 0x80)
			command = data & 0x7F;
		else
			for(int i = 0; i < 4; ++i)
				if((data >> (3 + i)) & 1)
				{
					voice[i].on = false;
					starts.erase(std::remove_if(starts.begin(), starts.end(), [&](const Start &s) { return s.voice == i; }), starts.end());
				}
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		for(const auto &s : starts)
		{
			std::string data;
			for(uint32_t a = s.start; a <= s.stop; ++a) data += static_cast<char>(Read(a));
			const int nibbles = static_cast<int>(data.size() * 2);
			const double rate = Rate();
			const int index = ins.Pcm(std::to_string(first) + "oki" + Hash(data), DIV_INS_MSM6295, [&] {
				auto *x = NewSample("MSM6295 " + Hex(s.start), DIV_SAMPLE_DEPTH_VOX, nibbles, rate, -1, -1);
				std::copy(data.begin(), data.end(), x->dataVOX);
				return x;
			});
			auto &v = voice[s.voice];
			v.rate = rate;
			v.Start(s.time, nibbles, -1, index);
			v.vol = s.vol;
			v.Run(time);
		}
		starts.clear();
		for(int i = 0; i < 4; ++i)
		{
			voice[i].Tick(out[first + i]);
			out[first + i].sticky.push_back({0x20, pin7 ? 0 : 1});  // output rate select
		}
	}
};

// Yamaha YMZ280B: 8 voices of ADPCM, 8-bit or 16-bit PCM with loop points.
struct YMZ280B final : Chip
{
	std::string rom;
	struct Regs
	{
		int fnum = 0, mode = 0, level = 0, pan = 8;
		bool looping = false, keyon = false;
		uint32_t start = 0, loopStart = 0, loopEnd = 0, stop = 0;  // nibble addresses
	} ch[8];
	bool keyonEnable = true;
	PcmVoice voice[8];
	void Memory(int, uint32_t start, const uint8_t *data, size_t size, uint32_t total) override { Store(rom, start, data, size, total, char(0)); }
	void Advance(double t) override
	{
		for(auto &v : voice) v.Run(t);
	}
	std::vector<std::pair<int, double>> starts;
	void Write(int, int reg, int value) override
	{
		Advance(time);
		if(reg < 0x80)
		{
			const int i = (reg >> 2) & 7;
			auto &c = ch[i];
			auto set = [&](uint32_t &addr, int shift) { addr = (addr & ~(0xFFu << shift)) | (uint32_t(value) << shift); };
			switch(reg & 0xE3)
			{
				case 0x00: c.fnum = (c.fnum & 0x100) | value; break;
				case 0x01:
				{
					c.fnum = (c.fnum & 0xFF) | ((value & 1) << 8);
					c.looping = (value & 0x10) != 0;
					if(!(value & 0x60)) value &= 0x7F;
					else c.mode = (value >> 5) & 3;
					const bool key = (value & 0x80) != 0;
					if(key && !c.keyon && keyonEnable) starts.push_back({i, time});
					else if(!key && c.keyon) voice[i].on = false;
					c.keyon = key;
					break;
				}
				case 0x02: c.level = value; break;
				case 0x03: c.pan = value & 15; break;
				case 0x20: set(c.start, 17); break;
				case 0x21: set(c.loopStart, 17); break;
				case 0x22: set(c.loopEnd, 17); break;
				case 0x23: set(c.stop, 17); break;
				case 0x40: set(c.start, 9); break;
				case 0x41: set(c.loopStart, 9); break;
				case 0x42: set(c.loopEnd, 9); break;
				case 0x43: set(c.stop, 9); break;
				case 0x60: set(c.start, 1); break;
				case 0x61: set(c.loopStart, 1); break;
				case 0x62: set(c.loopEnd, 1); break;
				case 0x63: set(c.stop, 1); break;
				default: break;
			}
			Refresh(i);
		} else if(reg == 0xFF)
		{
			const bool enable = (value & 0x80) != 0;
			if(keyonEnable && !enable)
				for(auto &v : voice) v.on = false;
			keyonEnable = enable;
		}
	}
	void Refresh(int i)
	{
		const auto &c = ch[i];
		auto &v = voice[i];
		v.rate = clock / 384 * ((c.mode == 1 ? (c.fnum & 0xFF) : c.fnum) + 1) / 256.0;
		double l = c.level, r = c.level;
		if(c.pan < 8) r = c.pan == 0 ? 0 : c.level * (c.pan - 1) / 7.0;
		else if(c.pan > 8) l = c.level * (15 - c.pan) / 7.0;
		v.vol = c.level;
		v.pan = Pan(l, r);
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		for(const auto &[i, t] : starts)
		{
			const auto &c = ch[i];
			if(!c.mode) continue;
			const uint32_t end = c.looping && c.loopEnd > c.start && c.loopEnd <= c.stop ? c.loopEnd : c.stop;
			if(end <= c.start) continue;
			const int unit = c.mode == 1 ? 1 : (c.mode == 2 ? 2 : 4);  // nibbles per sample
			const int length = static_cast<int>((end - c.start) / unit);
			const int loop = c.looping && c.loopStart >= c.start && c.loopStart < end ? static_cast<int>((c.loopStart - c.start) / unit) : -1;
			const uint32_t byte0 = c.start / 2;
			auto at = [&](uint32_t k) { return byte0 + k < rom.size() ? uint8_t(rom[byte0 + k]) : uint8_t(0); };
			const double rate = voice[i].rate;
			const std::string key = std::to_string(first) + "ymz" + Hex(c.start) + ',' + Hex(end) + ',' + std::to_string(loop) + ',' + std::to_string(c.mode);
			const int index = ins.Pcm(key, DIV_INS_YMZ280B, [&] {
				const std::string name = "YMZ280B " + Hex(byte0);
				DivSample *s;
				if(c.mode == 1)
				{
					s = NewSample(name, DIV_SAMPLE_DEPTH_YMZ_ADPCM, length, rate, loop, length);
					for(int k = 0; k < (length + 1) / 2; ++k) s->dataZ[k] = at(k);
				} else if(c.mode == 2)
				{
					s = NewSample(name, DIV_SAMPLE_DEPTH_8BIT, length, rate, loop, length);
					for(int k = 0; k < length; ++k) s->data8[k] = static_cast<signed char>(at(k));
				} else
				{
					s = NewSample(name, DIV_SAMPLE_DEPTH_16BIT, length, rate, loop, length);
					for(int k = 0; k < length; ++k) s->data16[k] = static_cast<short>((at(2 * k) << 8) | at(2 * k + 1));
				}
				return s;
			});
			voice[i].Start(t, length, loop, index);
			voice[i].Run(time);
		}
		starts.clear();
		for(int i = 0; i < 8; ++i) voice[i].Tick(out[first + i]);
	}
};

// Namco C140 (24 voices) and ASIC 219 (16 voices): 8-bit linear or
// compressed samples with loop points and bank registers.
struct C140 final : Chip
{
	int type;
	bool is219;
	std::string rom;
	uint8_t reg[0x200]{};
	PcmVoice voice[24];
	struct Start
	{
		int voice;
		double time;
	};
	std::vector<Start> starts;
	bool noise[24]{}, hadNoise[24]{};  // 219 voice plays noise now / has played noise
	explicit C140(int type) : type(type), is219(type == 2) {}
	void Flags(DivConfig &flags) const override
	{
		// libvgm plays C140 and 219 VGMs at clock / 288. Furnace's C140 runs at
		// clock / 192 and its 219 at clock / 1136.
		const double furnace = clock / 288 * (is219 ? 1136 : 192);
		flags.set("customClock", static_cast<int>(std::lround(std::min(furnace, 100e6))));
	}
	void Memory(int, uint32_t start, const uint8_t *data, size_t size, uint32_t total) override { Store(rom, start, data, size, total, char(0)); }
	void Advance(double t) override
	{
		for(auto &v : voice) v.Run(t);
	}
	int Voices() const { return is219 ? 16 : 24; }
	void Write(int, int offset, int value) override
	{
		Advance(time);
		offset &= 0x1FF;
		reg[offset] = static_cast<uint8_t>(value);
		const int i = offset >> 4;
		if(i < Voices() && (offset & 15) == 5)
		{
			if(value & 0x80) starts.push_back({i, time});
			else voice[i].on = false;
		}
		if(i < Voices()) Refresh(i);
	}
	void Refresh(int i)
	{
		const uint8_t *r = reg + i * 16;
		auto &v = voice[i];
		v.rate = clock / 288 * ((r[2] << 8) | r[3]) / 65536.0;
		v.vol = std::max(r[0], r[1]);
		v.pan = Pan(r[1], r[0]);
	}
	uint32_t Address(uint32_t adrs, uint8_t bank, int i) const
	{
		if(is219)
		{
			static constexpr uint16_t banks[4] = {0x1F7, 0x1F1, 0x1F3, 0x1F5};
			return (uint32_t(reg[banks[i / 4]]) << 17) | adrs;
		}
		adrs += uint32_t(bank) << 16;
		if(type == 0) return ((adrs & 0x200000) >> 2) | (adrs & 0x7FFFF);
		if(type == 1) return ((adrs & 0x300000) >> 1) + (adrs & 0x7FFFF);
		return adrs;
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		const uint32_t mask = Mask(rom);
		for(const auto &s : starts)
		{
			const uint8_t *r = reg + s.voice * 16;
			const int scale = is219 ? 2 : 1;  // 219 addresses are in words
			const uint32_t start = ((r[6] << 8) | r[7]) * scale, end = ((r[8] << 8) | r[9]) * scale, loop = ((r[10] << 8) | r[11]) * scale;
			const bool compressed = is219 ? (r[5] & 1) : (r[5] & 8);
			auto &vc = voice[s.voice];
			noise[s.voice] = is219 && (r[5] & 4);
			if(noise[s.voice])
			{
				// The 219 plays its noise generator instead of memory, one new
				// value per sample step, until key-off. Furnace's noise mode
				// (11xx) does the same with any sample; a short silent one is
				// used, and its rate sets the pitch like a sample's.
				const double rate = vc.rate > 0 ? vc.rate : clock / 288;
				const int index = ins.Pcm(std::to_string(first) + "c219noise", DIV_INS_C219, [&] {
					auto *x = NewSample("C219 noise", DIV_SAMPLE_DEPTH_8BIT, 16, rate, 0, 16);
					std::fill(x->data8, x->data8 + 16, 0);
					return x;
				});
				hadNoise[s.voice] = true;
				vc.Start(s.time, 16, 0, index);
				vc.Run(time);
				continue;
			}
			if(end <= start) continue;
			const uint32_t base = Address(start, r[4], s.voice);
			const uint32_t length = end - start;
			const int64_t loopStart = (r[5] & 0x10) && loop >= start && loop < end ? int64_t(loop - start) : -1;
			auto at = [&](uint32_t k) { const uint32_t a = (base + k) & mask; return a < rom.size() ? uint8_t(rom[a]) : uint8_t(0); };
			const double rate = voice[s.voice].rate > 0 ? voice[s.voice].rate : clock / 288;
			const std::string key = std::to_string(first) + (is219 ? "c219" : "c140") + Hex(base) + ',' + Hex(length) + ',' + std::to_string(loopStart) + (compressed ? "c" : "");
			const int index = ins.Pcm(key, is219 ? DIV_INS_C219 : DIV_INS_C140, [&] {
				const std::string name = std::string(is219 ? "C219 " : "C140 ") + Hex(base);
				if(is219 && compressed)
				{
					// Furnace stores the 219's companded format as is.
					auto *x = NewSample(name, DIV_SAMPLE_DEPTH_C219, static_cast<int>(length), rate, static_cast<int>(loopStart), static_cast<int>(length));
					for(uint32_t k = 0; k < length; ++k) x->dataC219[k] = at(k);
					return x;
				}
				if(compressed)
					return Cut8(name, at, length, loopStart, 0, rate, [](uint8_t b) {
						// C140 compression table from libvgm.
						const int s1 = b & 7, s2 = std::abs(int(int8_t(b)) >> 3) & 0x1F;
						int v = ((0x80 << s1) & 0xFF00) + (s2 << (s1 ? s1 + 3 : 4));
						return (b & 0x80) ? -v : v;
					});
				return Cut8(name, at, length, loopStart, 0, rate, SignedByte);
			});
			voice[s.voice].Start(s.time, length, static_cast<double>(loopStart), index);
			voice[s.voice].Run(time);
		}
		starts.clear();
		for(int i = 0; i < Voices(); ++i)
		{
			voice[i].Tick(out[first + i]);
			if(hadNoise[i]) out[first + i].sticky.push_back({0x11, noise[i] ? 1 : 0});
		}
	}
};

// Capcom QSound (DL-1425): 16 PCM voices of signed 8-bit samples and three
// ADPCM voices (Furnace channels 16-18) at a fixed third of the PCM rate.
struct QSound final : Chip
{
	bool oldVGM;
	std::string rom;
	uint16_t r[0x80]{};
	uint16_t adpcm[3][4]{};  // start, end, bank, volume
	uint32_t bank[16]{};
	int panLevel[19];
	PcmVoice voice[19];
	bool pending[19]{};
	double startTime[19]{};
	explicit QSound(bool oldVGM) : oldVGM(oldVGM)
	{
		std::fill(std::begin(panLevel), std::end(panLevel), 16);
		for(auto &a : adpcm) a[2] = 0x8000;
	}
	void Flags(DivConfig &) const override {}  // Furnace's QSound has a fixed clock
	void Memory(int, uint32_t start, const uint8_t *data, size_t size, uint32_t total) override { Store(rom, start, data, size, total, char(0)); }
	void Advance(double t) override
	{
		for(auto &v : voice) v.Run(t);
	}
	void Write(int, int reg, int value) override
	{
		Advance(time);
		if(reg >= 0x80 && reg < 0x93)
		{
			// 0x80-0x8F pan the PCM voices, 0x90-0x92 the ADPCM voices.
			panLevel[reg - 0x80] = std::clamp((value & 0x3F) - 0x10, 0, 32);
			Refresh(reg - 0x80);
			return;
		}
		if(reg >= 0xCA && reg < 0xD6)
		{
			const int c = (reg - 0xCA) >> 2;
			adpcm[c][(reg - 0xCA) & 3] = static_cast<uint16_t>(value);
			Refresh(16 + c);
			return;
		}
		if(reg >= 0xD6 && reg < 0xD9)
		{
			// A non-zero flag starts the voice at its next update.
			if(value)
			{
				pending[16 + reg - 0xD6] = true;
				startTime[16 + reg - 0xD6] = time;
			}
			return;
		}
		if(reg >= 0x80) return;  // echo and filters are not converted
		const int c = reg >> 3, k = reg & 7;
		const uint16_t old = r[reg];
		r[reg] = static_cast<uint16_t>(value);
		auto start = [&] {
			pending[c] = true;
			startTime[c] = time;
		};
		switch(k)
		{
			case 0: bank[(c + 1) & 15] = static_cast<uint32_t>(value) << 16; break;  // the bank register is the next voice's
			case 1: start(); break;
			case 2: if(oldVGM && !old && value) start(); break;
			case 3: if(oldVGM) start(); break;
			default: break;
		}
		Refresh(c);
	}
	void Refresh(int c)
	{
		static const auto table = [] {
			std::array<double, 33> t{};
			for(int i = 0; i < 33; ++i) t[i] = std::sqrt(i / 32.0);
			return t;
		}();
		auto &v = voice[c];
		v.pan = Pan(table[32 - panLevel[c]], table[panLevel[c]]);
		if(c >= 16)
		{
			// ADPCM volume is read at key-on (StartAdpcm).
			v.rate = clock / 2496 / 3;
			return;
		}
		v.rate = clock / 2496 * r[c * 8 + 2] / 4096.0;
		v.vol = Volume(r[c * 8 + 6]);
	}
	// Furnace writes volume registers as vol * 16383 / 255, for PCM and ADPCM.
	// The ADPCM decoder scales its predictor by the volume, so the register
	// must match for the voice to sound the same, not only its level.
	static int Volume(uint16_t reg) { return std::min(255, static_cast<int>(std::lround(std::min<int>(reg, 0x7FFF) * 255 / 16383.0))); }
	// ADPCM voice c (0-2) starts: it plays 4-bit samples, high nibble first,
	// from start up to the end address, and cannot loop.
	void StartAdpcm(int c, Instruments &ins)
	{
		auto &v = voice[16 + c];
		const uint16_t start = adpcm[c][0], end = adpcm[c][1], bankReg = adpcm[c][2];
		const uint32_t bytes = uint16_t(end - start);
		if(!bytes || !(bankReg & 0x8000)) return v.on = false, void();
		const uint32_t mask = Mask(rom), base = uint32_t(bankReg & 0x7FFF) << 16;
		const std::string key = std::to_string(first) + "qsa" + Hex(base | start) + ',' + Hex(bytes);
		const int index = ins.Pcm(key, DIV_INS_QSOUND, [&] {
			auto *x = NewSample("QSound ADPCM " + Hex(base | start), DIV_SAMPLE_DEPTH_QSOUND_ADPCM, static_cast<int>(bytes * 2), v.rate, -1, -1);
			for(uint32_t k = 0; k < bytes; ++k)
			{
				const uint32_t a = (base | uint16_t(start + k)) & mask;
				x->dataQSoundA[k] = a < rom.size() ? uint8_t(rom[a]) : uint8_t(0);
			}
			return x;
		});
		v.vol = Volume(adpcm[c][3]);
		v.Start(startTime[16 + c], bytes * 2, -1, index);
		v.Run(time);
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		const uint32_t mask = Mask(rom);
		for(int c = 16; c < 19; ++c)
		{
			if(pending[c]) StartAdpcm(c - 16, ins);
			pending[c] = false;
			voice[c].Tick(out[first + c]);
		}
		for(int c = 0; c < 16; ++c)
		{
			auto &v = voice[c];
			if(pending[c])
			{
				pending[c] = false;
				const uint32_t start = r[c * 8 + 1], end = r[c * 8 + 5], loopLength = r[c * 8 + 4];
				if(end > start)
				{
					const uint32_t length = end - start;
					const int64_t loop = loopLength && loopLength <= end && end - loopLength >= start ? int64_t(end - loopLength - start) : -1;
					const uint32_t base = bank[c] | start;
					const double rate = v.rate > 0 ? v.rate : clock / 2496;
					const std::string key = std::to_string(first) + "qs" + Hex(base) + ',' + Hex(length) + ',' + std::to_string(loop);
					const int index = ins.Pcm(key, DIV_INS_QSOUND, [&] {
						auto at = [&](uint32_t k) { const uint32_t a = (bank[c] | ((start + k) & 0xFFFF)) & mask; return a < rom.size() ? uint8_t(rom[a]) : uint8_t(0); };
						return Cut8("QSound " + Hex(base), at, length, loop, 0, rate, SignedByte);
					});
					v.Start(startTime[c], length, static_cast<double>(loop), index);
					v.Run(time);
				}
			}
			v.Tick(out[first + c]);
		}
	}
};

// Sega/Yamaha MultiPCM (YMW258-F): 28 slots playing 8-bit or 12-bit samples
// described by 12-byte headers at the start of ROM, with envelopes.
struct MultiPCM final : Chip
{
	std::string rom;
	int slot = -1, address = 0;
	bool segaBanking = false;
	uint32_t bank0 = 0, bank1 = 0;
	struct Slot
	{
		uint8_t regs[11]{};
		uint32_t base = 0, loop = 0, end = 0;
		bool twelve = false, playing = false;
	} slots[28];
	PcmVoice voice[28];
	std::vector<std::pair<int, double>> starts;
	std::map<std::string, int> samples;  // sample key -> song sample
	void Flags(DivConfig &flags) const override
	{
		// libvgm plays MultiPCM VGMs at clock / 180, Furnace at clock / 224.
		flags.set("customClock", static_cast<int>(std::lround(clock * 224 / 180)));
	}
	void Memory(int, uint32_t start, const uint8_t *data, size_t size, uint32_t total) override { Store(rom, start, data, size, total, char(0)); }
	void Advance(double t) override
	{
		for(auto &v : voice) v.Run(t);
	}
	uint8_t At(uint32_t a) const { const uint32_t m = Mask(rom); return (a & m) < rom.size() ? uint8_t(rom[a & m]) : 0; }
	void LoadSample(Slot &s)
	{
		const uint32_t a = (s.regs[1] | ((s.regs[2] & 1) << 8)) * 12;
		const uint32_t start = (At(a) << 16) | (At(a + 1) << 8) | At(a + 2);
		s.twelve = ((start >> 20) & 0xFE) & 4;
		s.base = start & 0x3FFFFF;
		s.loop = (At(a + 3) << 8) | At(a + 4);
		s.end = 0x10000 - ((At(a + 5) << 8) | At(a + 6));
		s.regs[6] = At(a + 7);
		s.regs[7] = At(a + 8);
		s.regs[8] = At(a + 9);
		s.regs[9] = At(a + 10);
		s.regs[10] = At(a + 11) & 15;
		if(segaBanking)
		{
			s.base &= 0x1FFFFF;
			if(s.base & 0x100000) s.base = (s.base & 0x7FFFF) | ((s.base & 0x80000) ? bank1 : bank0);
		}
	}
	void Write(int port, int reg, int value) override
	{
		Advance(time);
		if(port == 1)
		{
			// Bank command (0xC3), as libvgm translates it: 1 MB or 512 KB banks.
			const int mask = reg & 3, low = value & 0xFF;
			segaBanking = true;
			if(mask == 3 && !(low & 8))
			{
				bank0 = uint32_t(low / 0x10) << 20;
				bank1 = bank0 | 0x80000;
			} else
			{
				if(mask & 2) bank0 = uint32_t(low / 8) << 19;
				if(mask & 1) bank1 = uint32_t(low / 8) << 19;
			}
			return;
		}
		static constexpr int slotOf[32] = {0, 1, 2, 3, 4, 5, 6, -1, 7, 8, 9, 10, 11, 12, 13, -1, 14, 15, 16, 17, 18, 19, 20, -1, 21, 22, 23, 24, 25, 26, 27, -1};
		switch(reg)
		{
			case 0:
				if(slot >= 0 && address < 11) WriteSlot(slot, address, value);
				break;
			case 1: slot = slotOf[value & 0x1F]; break;
			case 2: address = value; break;
			default: break;
		}
	}
	void WriteSlot(int i, int r, int value)
	{
		auto &s = slots[i];
		s.regs[r] = static_cast<uint8_t>(value);
		switch(r)
		{
			case 1:
				LoadSample(s);
				if(s.playing) starts.push_back({i, time});
				break;
			case 4:
				if(value & 0x80)
				{
					s.playing = true;
					starts.push_back({i, time});
				} else if(s.playing)
				{
					s.playing = false;
					voice[i].on = false;
					starts.erase(std::remove_if(starts.begin(), starts.end(), [&](const auto &x) { return x.first == i; }), starts.end());
				}
				break;
			default: break;
		}
		Refresh(i);
	}
	void Refresh(int i)
	{
		const auto &s = slots[i];
		auto &v = voice[i];
		const int octave = s.regs[3] >> 4, pitch = ((s.regs[3] & 15) << 6) | (s.regs[2] >> 2);
		int e = (octave - 1) & 15;
		if(e & 8) e -= 16;
		v.rate = clock / 180 * (1024 + pitch) / 1024.0 * std::ldexp(1.0, e);
		v.vol = 127 - (s.regs[5] >> 1);
		const int pan = s.regs[0] >> 4;
		double l = 1, r = 1;
		if(pan == 8) l = r = 0;
		else if(pan >= 1 && pan <= 7) l = pan == 7 ? 0 : std::pow(10.0, -3.0 * pan / 20);
		else if(pan >= 9) r = pan == 9 ? 0 : std::pow(10.0, -3.0 * (16 - pan) / 20);
		v.pan = Pan(l, r);
		if(pan == 8) v.vol = 0;
		v.release = true;
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		for(const auto &[i, t] : starts)
		{
			const auto &s = slots[i];
			if(!s.end) continue;
			const std::string sampleKey = Hex(s.base) + ',' + Hex(s.end) + ',' + Hex(s.loop) + (s.twelve ? "t" : "");
			const double rate = voice[i].rate > 0 ? voice[i].rate : clock / 180;
			const int loop = s.loop < s.end ? static_cast<int>(s.loop) : -1;
			const std::string envKey = std::to_string(s.regs[6]) + ',' + std::to_string(s.regs[7]) + ',' + std::to_string(s.regs[8]) + ',' + std::to_string(s.regs[9]) + ',' + std::to_string(s.regs[10]);
			const int index = ins.Get(std::to_string(first) + "mpcm" + sampleKey + ':' + envKey, [&] {
				int sampleIndex;
				if(auto it = samples.find(sampleKey); it != samples.end())
					sampleIndex = it->second;
				else
				{
					auto *x = NewSample("MultiPCM " + Hex(s.base), DIV_SAMPLE_DEPTH_16BIT, static_cast<int>(s.end), rate, loop, static_cast<int>(s.end));
					for(uint32_t k = 0; k < s.end; ++k)
					{
						int v;
						if(s.twelve)
						{
							const uint32_t a = s.base + (k >> 1) * 3;
							v = (k & 1) ? int16_t((At(a + 2) << 8) | (At(a + 1) & 0xF0)) : int16_t((At(a) << 8) | ((At(a + 1) & 15) << 4));
						} else
							v = int8_t(At(s.base + k)) * 256;
						x->data16[k] = static_cast<short>(v);
					}
					sampleIndex = samples[sampleKey] = ins.Sample(x);
				}
				auto *x = new DivInstrument;
				x->type = DIV_INS_MULTIPCM;
				x->name = "MultiPCM " + Hex(s.base);
				x->amiga.initSample = static_cast<short>(sampleIndex);
				x->amiga.useSample = true;
				auto &m = x->multipcm;
				m.ar = s.regs[7] >> 4;
				m.d1r = s.regs[7] & 15;
				m.dl = s.regs[8] >> 4;
				m.d2r = s.regs[8] & 15;
				m.rc = s.regs[9] >> 4;
				m.rr = s.regs[9] & 15;
				m.lfo = (s.regs[6] >> 3) & 7;
				m.vib = s.regs[6] & 7;
				m.am = s.regs[10] & 7;
				return x;
			});
			voice[i].Start(t, s.end, loop, index);
			voice[i].Run(time);
		}
		starts.clear();
		for(int i = 0; i < 28; ++i) voice[i].Tick(out[first + i]);
	}
};

// Sega 32X PWM: two 12-bit DAC channels written directly. Furnace has no PWM
// chip, so each side becomes a generic PCM DAC channel (left, then right).
struct PWMSide final : Chip
{
	void Flags(DivConfig &) const override {}
	void Write(int, int, int) override {}
	void Snapshot(std::vector<ChanTick> &out, Instruments &) override { out[first] = ChanTick{}; }
};

struct PWM final : Chip
{
	Chip *right = nullptr;
	int cycle = 0;
	DacRecorder side[2];
	bool warned = false;
	void Flags(DivConfig &) const override {}
	void Write(int, int reg, int value) override
	{
		switch(reg)
		{
			case 1: cycle = (value - 1) & 0xFFF; break;
			case 2: Add(0, value); break;
			case 3: Add(1, value); break;
			case 4: Add(0, value); Add(1, value); break;
			default: break;
		}
	}
	void Add(int s, int v)
	{
		const double mid = std::max(1, cycle) / 2.0;
		side[s].Add(time, static_cast<int16_t>(std::clamp((v - mid) / mid * 32767, -32768.0, 32767.0)));
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &) override { out[first] = ChanTick{}; }
	std::vector<DacSegment> Segments() override
	{
		std::vector<DacSegment> out;
		for(int s = 0; s < 2; ++s)
		{
			side[s].Flush();
			for(const auto &n : side[s].notes) out.push_back({s ? right->first : first, n.start, n.end, n.rate, &n.pcm, 255, s ? 255 : 0, {}, "PWM"});
		}
		if(!out.empty()) std::cerr << "Note: 32X PWM becomes Furnace's generic PCM DAC, which VGM output cannot hold. Move it to a VGM chip with --chips.\n";
		return out;
	}
};
// Yamaha DELTA-T ADPCM: the YM2608's and YM2610's ADPCM-B and the Y8950's
// ADPCM. One voice playing 4-bit ADPCM from memory at clock / divider *
// delta-N / 65536. Memory comes from data blocks or, on the YM2608 and Y8950,
// from CPU writes through the data register.
struct DeltaT final : Chip
{
	int portShift;
	double divider;
	bool ym2610, stereo;
	std::string mem;
	uint8_t reg[0x10]{};
	uint32_t writeAddr = 0;  // nibbles, for writes through register 8
	bool memread = false;
	PcmVoice voice;
	bool pending = false;
	double startTime = 0;
	DeltaT(int portShift, double divider, bool ym2610, bool stereo) : portShift(portShift), divider(divider), ym2610(ym2610), stereo(stereo) {}
	void Flags(DivConfig &) const override {}
	void Memory(int, uint32_t start, const uint8_t *data, size_t size, uint32_t total) override { Store(mem, start, data, size, total, char(0)); }
	void Advance(double t) override { voice.Run(t); }
	int Shift() const
	{
		static constexpr int dramShift[4] = {3, 0, 0, 0};
		return ym2610 ? portShift : portShift - dramShift[reg[1] & 3];
	}
	uint32_t Start() const { return uint32_t((reg[3] << 8) | reg[2]) << Shift(); }
	uint32_t End() const { return (uint32_t((reg[5] << 8) | reg[4]) << Shift()) | ((1u << Shift()) - 1); }
	void Write(int, int r, int v) override
	{
		Advance(time);
		if(r < 0 || r >= 0x10) return;
		const uint8_t old = reg[r];
		reg[r] = static_cast<uint8_t>(v);
		switch(r)
		{
			case 0:
				if(ym2610) v |= 0x20;  // always external memory
				reg[0] = static_cast<uint8_t>(v);
				if(v & 1)
				{
					voice.on = pending = false;  // reset
					break;
				}
				if((v & 0x20) && !(old & 0xC0)) memread = true;  // the next data write starts at the start address
				if((v & 0x80) && !(old & 0x80) && (v & 0x20) && !(v & 0x40))
				{
					pending = true;
					startTime = time;
				} else if(!(v & 0x80))
					voice.on = pending = false;
				break;
			case 8:
				// CPU writes into ADPCM memory (memory write mode).
				if(!ym2610 && (reg[0] & 0xE0) == 0x60)
				{
					if(memread) writeAddr = Start() << 1;
					memread = false;
					if(writeAddr == End() << 1) break;
					const uint32_t a = writeAddr >> 1;
					if(a < maxImage)
					{
						if(mem.size() <= a) mem.resize(a + 1, '\0');
						mem[a] = static_cast<char>(v);
					}
					writeAddr += 2;
				}
				break;
			default: break;
		}
		Refresh();
	}
	void Refresh()
	{
		voice.rate = clock / divider * ((reg[10] << 8) | reg[9]) / 65536.0;
		voice.vol = reg[11];
		const bool l = !stereo || (reg[1] & 0x80), r = !stereo || (reg[1] & 0x40);
		voice.pan = l == r ? 128 : (l ? 0 : 255);
		if(!l && !r) voice.vol = 0;
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		if(pending)
		{
			pending = false;
			const uint32_t start = Start(), end = End();
			if(end >= start && start < mem.size())
			{
				const uint32_t bytes = std::min<uint32_t>(end - start + 1, static_cast<uint32_t>(mem.size() - start));
				const std::string data = mem.substr(start, bytes);
				const bool loop = (reg[0] & 0x10) != 0;
				const int nibbles = static_cast<int>(bytes * 2);
				const double rate = voice.rate > 0 ? voice.rate : clock / divider;
				const int index = ins.Pcm(std::to_string(first) + "deltat" + Hash(data) + (loop ? "l" : ""), DIV_INS_ADPCMB, [&] {
					auto *x = NewSample("ADPCM-B " + Hex(start), DIV_SAMPLE_DEPTH_ADPCM_B, nibbles, rate, loop ? 0 : -1, nibbles);
					std::copy(data.begin(), data.end(), x->dataB);
					return x;
				});
				voice.Start(startTime, nibbles, loop ? 0 : -1, index);
				voice.Run(time);
			}
		}
		voice.Tick(out[first]);
	}
};

// YM2610 ADPCM-A: six voices of fixed-rate 4-bit ADPCM from ROM.
struct AdpcmA final : Chip
{
	std::string rom;
	uint8_t reg[0x30]{};
	PcmVoice voice[6];
	std::vector<std::pair<int, double>> starts;
	void Flags(DivConfig &) const override {}
	void Memory(int, uint32_t start, const uint8_t *data, size_t size, uint32_t total) override { Store(rom, start, data, size, total, char(0)); }
	void Advance(double t) override
	{
		for(auto &v : voice) v.Run(t);
	}
	void Write(int, int r, int v) override
	{
		Advance(time);
		if(r < 0 || r >= 0x30) return;
		reg[r] = static_cast<uint8_t>(v);
		if(r == 0)
			for(int i = 0; i < 6; ++i)
			{
				if(!((v >> i) & 1)) continue;
				if(v & 0x80)
				{
					voice[i].on = false;
					starts.erase(std::remove_if(starts.begin(), starts.end(), [&](const auto &s) { return s.first == i; }), starts.end());
				} else
					starts.push_back({i, time});
			}
		for(int i = 0; i < 6; ++i)
		{
			auto &x = voice[i];
			x.rate = clock / 432;
			// Channel level (0-31) and total level (0-63) attenuate in the same steps.
			x.vol = std::max(0, 31 - ((31 - (reg[0x08 + i] & 31)) + (63 - (reg[0x01] & 63))));
			const bool l = reg[0x08 + i] & 0x80, rr = reg[0x08 + i] & 0x40;
			x.pan = l == rr ? 128 : (l ? 0 : 255);
			if(!l && !rr) x.vol = 0;
		}
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		for(const auto &[i, t] : starts)
		{
			const uint32_t start = uint32_t((reg[0x18 + i] << 8) | reg[0x10 + i]) << 8;
			const uint32_t end = (uint32_t((reg[0x28 + i] << 8) | reg[0x20 + i]) << 8) | 0xFF;
			if(end < start || start >= rom.size()) continue;
			const uint32_t bytes = std::min<uint32_t>(end - start + 1, static_cast<uint32_t>(rom.size() - start));
			const int nibbles = static_cast<int>(bytes * 2);
			const double rate = clock / 432;
			const int index = ins.Pcm(std::to_string(first) + "adpcma" + Hex(start) + ',' + Hex(bytes), DIV_INS_ADPCMA, [&] {
				auto *x = NewSample("ADPCM-A " + Hex(start), DIV_SAMPLE_DEPTH_ADPCM_A, nibbles, rate, -1, -1);
				std::copy(rom.begin() + start, rom.begin() + start + bytes, x->dataA);
				return x;
			});
			voice[i].Start(t, nibbles, -1, index);
			voice[i].Run(time);
		}
		starts.clear();
		for(int i = 0; i < 6; ++i) voice[i].Tick(out[first + i]);
	}
};
}  // namespace

std::unique_ptr<Chip> MakeSegaPCM(int bankShift, int bankMask) { return std::make_unique<SegaPCM>(bankShift, bankMask); }
std::unique_ptr<Chip> MakeRF5C(bool rf5c164) { return std::make_unique<RF5C>(rf5c164); }
std::unique_ptr<Chip> MakeOKIM6295(bool pin7) { return std::make_unique<OKIM6295>(pin7); }
std::unique_ptr<Chip> MakeYMZ280B() { return std::make_unique<YMZ280B>(); }
std::unique_ptr<Chip> MakeC140(int type) { return std::make_unique<C140>(type); }
std::unique_ptr<Chip> MakeQSound(bool oldVGM) { return std::make_unique<QSound>(oldVGM); }
std::unique_ptr<Chip> MakeMultiPCM() { return std::make_unique<MultiPCM>(); }
std::unique_ptr<Chip> MakeDeltaT(int portShift, double divider, bool ym2610, bool stereo) { return std::make_unique<DeltaT>(portShift, divider, ym2610, stereo); }
std::unique_ptr<Chip> MakeAdpcmA() { return std::make_unique<AdpcmA>(); }
std::pair<std::unique_ptr<Chip>, std::unique_ptr<Chip>> MakePWM()
{
	auto left = std::make_unique<PWM>();
	auto right = std::make_unique<PWMSide>();
	left->right = right.get();
	return {std::move(left), std::move(right)};
}
}  // namespace conv::vgm
