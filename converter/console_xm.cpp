// Nugget's module format (xmplayer's PSXM song and sample files) for the
// PS2, Dreamcast, N64, GBA and DS (specs/xmp.md). pcsx-redux's xm-convert
// reads the module and prepares its samples: its build-tree copy
// (xm-budget.cc, see psx.cmake) is included here with its convert renamed,
// so its loader and helpers serve this file. The song file is written as
// xm-convert writes it, with the console's magic, limits and encodings.
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <iostream>
#include <memory>
#include <numbers>
#include <numeric>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "fmt/format.h"
#include "support/file.h"
#include "supportpsx/adpcm.h"
#include "supportpsx/spu-sample-layout.h"

#define convert reduxConvertCopy
#include "xm-budget.cc"
#undef convert

#include "console_codecs.h"
#include "psx.h"

namespace psx
{
namespace
{
struct Console
{
	const char *magic;
	unsigned voices;
	double maxFrequency;  // Hz a sample may play at, before its rate is halved
	size_t memory;        // bytes of samples
	unsigned maxPoints;   // points a sample may span (0: any)
};

void Put(std::string &s, uint32_t v, int bytes)
{
	for(int i = 0; i < bytes; ++i) s.push_back(static_cast<char>(v >> (8 * i)));
}
void Set(std::string &s, size_t at, uint32_t v, int bytes)
{
	for(int i = 0; i < bytes; ++i) s[at + i] = static_cast<char>(v >> (8 * i));
}
}  // namespace

std::vector<Output> consoleNugget(const std::string &xm, const std::filesystem::path &path, const Options &opt)
{
	using namespace PCSX;
	const std::string &c = opt.console;
	const std::string enc = !opt.encoding.empty() ? opt.encoding : c == "gba" ? "pcm8" : "adpcm";
	const bool okEncoding = c == "ps2" ? enc == "adpcm" : c == "gba" ? enc == "pcm8" : c == "n64" ? enc != "pcm8" : true;
	if(!okEncoding) throw std::invalid_argument("--" + enc + " does not apply to " + c + " .xmp output.");
	const double n64Rate = opt.n64Rate ? opt.n64Rate : 22050;
	const Console con = c == "ps2"   ? Console{"PSXM", 32, 0x3fff * 44100.0 / 4096.0, 0x200000 - 0x5010 - 2 * 0x20000 - opt.reserve, 0}
		: c == "dc"                  ? Console{"DCXM", 32, 1e12, 0x200000 - 0x20000, 65534}
		: c == "n64"                 ? Console{"N6XM", 32, 1.99 * n64Rate, 0x300000, 0}
		: c == "gba"                 ? Console{"GBXM", 16, 1e12, 0x1000000, 0}
		: c == "ds"                  ? Console{"NDXM", 16, 1e12, 0x200000, 0}
									 : throw std::invalid_argument("Unknown console " + c + ".");
	// Points a loop start and length are whole multiples of.
	const unsigned block = c == "n64" ? (enc == "adpcm" ? 16 : 1) : c == "ds" ? (enc == "adpcm" ? 8 : enc == "pcm8" ? 4 : 2) : c == "dc" ? (enc == "adpcm" ? 2 : 1) : 1;
	const int format = c == "ps2" ? 0 : enc == "adpcm" ? 0 : enc == "pcm8" ? 1 : 2;

	std::function<void(std::string_view)> sink = [](std::string_view m) { std::cerr << m; };
	const Log log{sink};
	Module m;
	IO<File> file(new BufferFile(const_cast<char *>(xm.data()), xm.size()));
	const unsigned amplification = 224;
	if(!(modChannels(file) ? loadMOD(file, "module.xm", amplification, m, log) : loadXM(file, "module.xm", amplification, m, log)))
		throw std::runtime_error("The module cannot be read for " + c + " .xmp output.");
	const unsigned channels = m.channels;
	auto &patterns = m.patterns;
	auto &instruments = m.instruments;
	auto &samples = m.samples;

	// Channels that never carry anything are dropped, the rest packed down.
	std::vector<bool> used(channels, false);
	for(auto &p : patterns)
		for(unsigned i = 0; i < p.cells.size(); i++)
			if(!p.cells[i].empty()) used[i % channels] = true;
	std::vector<unsigned> channelMap;
	for(unsigned ch = 0; ch < channels; ch++)
		if(used[ch]) channelMap.push_back(ch);
	if(channelMap.empty()) channelMap.push_back(0);
	if(channelMap.size() > con.voices)
		throw std::runtime_error(fmt::format("{} channels are in use; {} .xmp has {}.", channelMap.size(), c, con.voices));

	// The highest note each sample plays, for the rate limit.
	for(unsigned o : m.orders)
	{
		if(o >= patterns.size()) continue;
		auto &p = patterns[o];
		std::vector<unsigned> current(channels, 0);
		for(unsigned r = 0; r < p.rows; r++)
			for(unsigned ch = 0; ch < channels; ch++)
			{
				const Cell &cell = p.cells[r * channels + ch];
				if(cell.instrument) current[ch] = cell.instrument;
				if(cell.note == 0 || cell.note > 96 || current[ch] == 0 || current[ch] > instruments.size()) continue;
				const unsigned s = instruments[current[ch] - 1].keymap[cell.note - 1];
				if(s >= samples.size()) continue;
				samples[s].maxRealNote = std::max(samples[s].maxRealNote, int(cell.note) - 1 + samples[s].relnote);
			}
	}
	auto frequency = [](const Sample &s) { return 8363.0 * std::pow(2.0, (s.maxRealNote - 48 + s.finetune / 128.0) / 12.0); };
	for(auto &s : samples)
		if(s.maxRealNote >= 0 && !s.pcm.empty())
			while(frequency(s) / (1 << s.rateShift) > con.maxFrequency && s.rateShift < 4) s.rateShift++;

	// The samples as the console reads them: silence in front aligns the loop
	// start, the loop is repeated to whole blocks and ends the data.
	struct Laid
	{
		std::vector<int16_t> pcm;
		unsigned pad = 0, loopStart = 0, loopLength = 0;
		bool loop = false;
	};
	auto lay = [&](const Sample &s) {
		const Prepared p = prepare(s);
		Laid l;
		l.loop = p.hasLoop;
		l.loopStart = p.loopStart, l.loopLength = p.loopLength;
		if(!p.hasLoop)
		{
			l.pcm = p.pcm;
			l.pcm.resize((l.pcm.size() + block - 1) / block * block, 0);
			return l;
		}
		l.pad = (block - p.loopStart % block) % block;
		const unsigned k = block / std::gcd(p.loopLength, block);
		l.pcm.assign(l.pad, 0);
		l.pcm.insert(l.pcm.end(), p.pcm.begin(), p.pcm.begin() + p.loopStart + p.loopLength);
		for(unsigned i = 1; i < k; ++i) l.pcm.insert(l.pcm.end(), p.pcm.begin() + p.loopStart, p.pcm.begin() + p.loopStart + p.loopLength);
		return l;
	};
	auto encodedSize = [&](const Laid &l) -> size_t {
		const size_t n = l.pcm.size() + (c == "gba" ? 1 : 0);
		if(c == "ps2") return 0;
		if(format == 1) return (n + 3) & ~size_t(3);
		if(format == 2) return (2 * n + 3) & ~size_t(3);
		if(c == "dc") return ((n + 1) / 2 + 3) & ~size_t(3);
		if(c == "ds") return (4 + (n + 1) / 2 + 3) & ~size_t(3);
		return 8 + 4 + 2 * 2 * 8 * 5 + 32 + n / 16 * 9 + 8;  // N64: book, state, frames
	};
	auto total = [&]() {
		size_t sum = 0;
		for(auto &s : samples)
		{
			if(s.pcm.empty()) continue;
			if(c == "ps2")
			{
				const auto p = prepare(s);
				s.layout = SPUSampleLayout::compute(p.pcm.size(), p.hasLoop, p.loopStart, p.loopLength, 0, true, static_cast<unsigned>(con.memory), true);
				s.encodedLoopStart = p.loopStart;
				s.encodedLoopLength = p.loopLength;
				sum += s.layout.encodedLength;
				continue;
			}
			Laid l = lay(s);
			while(con.maxPoints && l.pcm.size() > con.maxPoints && s.rateShift < 8) ++s.rateShift, l = lay(s);
			sum += encodedSize(l);
		}
		return sum;
	};
	size_t bytes = total();
	while(opt.fit && bytes > con.memory)
	{
		Sample *biggest = nullptr;
		for(auto &s : samples)
			if(!s.pcm.empty() && s.rateShift < 4 && (!biggest || s.pcm.size() >> s.rateShift > biggest->pcm.size() >> biggest->rateShift)) biggest = &s;
		if(!biggest) break;
		biggest->rateShift++;
		bytes = total();
	}
	if(bytes > con.memory) throw std::runtime_error(fmt::format("The samples need {} bytes; {} .xmp has {}{}.", bytes, c, con.memory, opt.fit ? "" : " (--fit lowers their rates)"));

	// The sample file.
	std::string smp;
	std::vector<unsigned> offset(samples.size()), length(samples.size()), pad(samples.size());
	std::vector<bool> loops(samples.size());
	std::unique_ptr<ADPCM::Encoder> spu;
	if(c == "ps2")
	{
		spu = std::make_unique<ADPCM::Encoder>();
		spu->setCarryCompensation(true);
	}
	for(size_t i = 0; i < samples.size(); ++i)
	{
		auto &s = samples[i];
		if(s.pcm.empty()) continue;
		offset[i] = static_cast<unsigned>(smp.size());
		if(c == "ps2")
		{
			IO<File> encoded(new BufferFile(FileOps::READWRITE));
			spu->reset();
			const auto p = prepare(s);
			SPUSampleLayout::encode(*spu, p.pcm, s.layout, encoded);
			const auto data = encoded.asA<BufferFile>()->borrow();
			smp.append(reinterpret_cast<const char *>(data.data()), data.size());
			length[i] = s.layout.encodedLength;
			pad[i] = s.layout.pad;
			loops[i] = s.layout.hasLoop;
			continue;
		}
		Laid l = lay(s);
		while(con.maxPoints && l.pcm.size() > con.maxPoints && s.rateShift < 8) ++s.rateShift, l = lay(s);
		s.encodedLoopStart = l.loopStart;
		s.encodedLoopLength = l.loopLength;
		pad[i] = l.pad;
		loops[i] = l.loop;
		std::vector<int16_t> pcm = l.pcm;
		if(c == "gba") pcm.push_back(l.loop ? pcm[l.pad + l.loopStart] : 0);
		std::string data;
		if(format == 1)
			for(auto v : pcm) data.push_back(static_cast<char>(std::clamp((v + 128) >> 8, -128, 127)));
		else if(format == 2)
			for(auto v : pcm)
				if(c == "n64")
					data.push_back(static_cast<char>(v >> 8)), data.push_back(static_cast<char>(v));
				else
					Put(data, static_cast<uint16_t>(v), 2);
		else if(c == "dc")
			data = conv::YamahaAdpcm(pcm);
		else if(c == "ds")
			data = conv::DsImaAdpcm(pcm);
		else
		{
			while(smp.size() % 8) smp.push_back('\0');
			offset[i] = static_cast<unsigned>(smp.size());
			data = conv::VadpcmSample(pcm, l.loop ? int64_t(l.pad + l.loopStart) : -1);
		}
		smp += data;
		length[i] = static_cast<unsigned>(data.size());
		while(smp.size() % 4) smp.push_back('\0');
	}

	// The song file, as xm-convert writes it (version 1).
	std::string out = con.magic;
	Put(out, 1, 2);
	Put(out, 64, 2);
	Put(out, static_cast<uint32_t>(channelMap.size()), 1);
	Put(out, m.flags & 1, 1);
	Put(out, std::clamp(m.speed, 1u, 31u), 1);
	Put(out, std::clamp(m.bpm, 32u, 255u), 1);
	Put(out, m.songLength, 2);
	Put(out, m.restart < m.songLength ? m.restart : 0, 2);
	Put(out, static_cast<uint32_t>(patterns.size()), 2);
	Put(out, m.numInstruments, 2);
	Put(out, static_cast<uint32_t>(samples.size()), 2);
	const size_t periodTableAt = out.size();
	Put(out, 0, 2);
	Put(out, static_cast<uint32_t>(smp.size()), 4);
	const size_t offsetsAt = out.size();
	for(int i = 0; i < 4; ++i) Put(out, 0, 4);
	{
		std::string t = m.title.substr(0, 19);
		t.resize(20, '\0');
		out += t;
	}
	if(m.protracker)
	{
		Set(out, periodTableAt, static_cast<uint32_t>(out.size()), 2);
		for(unsigned row = 0; row < 16; row++)
			for(unsigned i = 0; i < 36; i++) Put(out, ptPeriod(row, i), 2);
	}
	auto align = [&] {
		while(out.size() % 4) out.push_back('\0');
	};
	const size_t ordersOffset = out.size();
	for(auto o : m.orders) Put(out, o, 1);
	align();
	const size_t patternTable = out.size();
	out.append(patterns.size() * 8, '\0');
	for(size_t i = 0; i < patterns.size(); i++)
	{
		auto &p = patterns[i];
		align();
		const size_t start = out.size();
		for(unsigned r = 0; r < p.rows; r++)
			for(unsigned ch : channelMap)
			{
				const Cell &cell = p.cells[r * channels + ch];
				const uint8_t mask = (cell.note ? 1 : 0) | (cell.instrument ? 2 : 0) | (cell.volume ? 4 : 0) | (cell.effect ? 8 : 0) | (cell.param ? 16 : 0);
				if(mask == 31)
					Put(out, cell.note, 1);
				else
				{
					Put(out, 0x80 | mask, 1);
					if(cell.note) Put(out, cell.note, 1);
				}
				if(cell.instrument) Put(out, cell.instrument, 1);
				if(cell.volume) Put(out, cell.volume, 1);
				if(cell.effect) Put(out, cell.effect, 1);
				if(cell.param) Put(out, cell.param, 1);
			}
		Set(out, patternTable + i * 8, static_cast<uint32_t>(start), 4);
		Set(out, patternTable + i * 8 + 4, p.rows, 2);
		Set(out, patternTable + i * 8 + 6, static_cast<uint32_t>(out.size() - start), 2);
	}
	align();
	const size_t instrumentsOffset = out.size();
	for(auto &ins : instruments)
	{
		out.append(reinterpret_cast<const char *>(ins.keymap), 96);
		for(auto *e : {&ins.vol, &ins.pan})
			for(auto &pt : e->points) Put(out, pt[0], 2), Put(out, pt[1], 2);
		for(auto *e : {&ins.vol, &ins.pan})
		{
			Put(out, e->count, 1);
			Put(out, e->sustain, 1);
			Put(out, e->loopStart, 1);
			Put(out, e->loopEnd, 1);
			Put(out, e->flags & 7, 1);
		}
		Put(out, ins.vibType, 1);
		Put(out, ins.vibSweep, 1);
		Put(out, ins.vibDepth, 1);
		Put(out, ins.vibRate, 1);
		Put(out, ins.fadeout, 2);
	}
	const size_t samplesOffset = out.size();
	for(size_t i = 0; i < samples.size(); ++i)
	{
		const auto &s = samples[i];
		const bool hasLoop = !s.pcm.empty() && loops[i];
		Put(out, offset[i], 4);
		Put(out, s.pcm.empty() ? 0 : length[i], 4);
		Put(out, s.pcm.empty() ? 0 : static_cast<uint32_t>((s.pcm.size() + (1u << s.rateShift) - 1) >> s.rateShift), 4);
		Put(out, hasLoop ? s.encodedLoopStart : 0, 4);
		Put(out, hasLoop ? s.encodedLoopLength : 0, 4);
		Put(out, pad[i], 2);
		Put(out, (hasLoop ? 1 : 0) | (hasLoop && s.loopType == 2 ? 2 : 0) | (c == "ps2" ? 0 : format << 6), 1);
		Put(out, s.rateShift, 1);
		Put(out, s.volume, 1);
		Put(out, static_cast<uint8_t>(s.finetune), 1);
		Put(out, s.pan, 1);
		Put(out, static_cast<uint8_t>(s.relnote), 1);
		Put(out, 0, 4);
	}
	Set(out, offsetsAt, static_cast<uint32_t>(ordersOffset), 4);
	Set(out, offsetsAt + 4, static_cast<uint32_t>(patternTable), 4);
	Set(out, offsetsAt + 8, static_cast<uint32_t>(instrumentsOffset), 4);
	Set(out, offsetsAt + 12, static_cast<uint32_t>(samplesOffset), 4);
	std::cerr << con.magic << ": " << channelMap.size() << " channels, " << samples.size() << " samples (" << enc << "), " << smp.size() << " of " << con.memory << " bytes; song file "
			  << out.size() << " bytes.\n";
	auto samplesPath = path;
	return {{path, out}, {samplesPath.replace_extension(".smp"), smp}};
}
}  // namespace psx
