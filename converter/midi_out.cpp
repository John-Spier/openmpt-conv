// Standard MIDI file export with a matching SoundFont 2 or DLS bank. Each
// captured sample becomes one instrument, so a synthesizer loading the bank
// plays the song's own samples. Voices get a MIDI channel of their own so
// that pitch bend and expression follow every tracker effect.
#include "timeline.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>

namespace conv
{
namespace
{
constexpr int ticksPerQuarter = 960;
constexpr int usPerQuarter = 500000;  // 120 BPM: 1920 MIDI ticks per second
constexpr int bendRange = 12;         // semitones, set with RPN 0
constexpr int midiChannels = 15;      // channel 10 is reserved for drums

int MidiChannel(int index) { return index < 9 ? index : index + 1; }

class Bytes
{
public:
	std::string data;
	void u8(int v) { data.push_back(static_cast<char>(v)); }
	void le16(unsigned v) { u8(v & 0xFF); u8((v >> 8) & 0xFF); }
	void le32(uint32_t v) { le16(v & 0xFFFF); le16(v >> 16); }
	void be16(unsigned v) { u8((v >> 8) & 0xFF); u8(v & 0xFF); }
	void be32(uint32_t v) { be16(v >> 16); be16(v & 0xFFFF); }
	void str(const std::string &s) { data += s; }
	void fixed(const std::string &s, size_t n)
	{
		std::string t = s.substr(0, n - 1);
		t.resize(n, '\0');
		data += t;
	}
};

std::string Chunk(const char *id, const std::string &body)
{
	Bytes b;
	b.str(std::string(id, 4));
	b.le32(static_cast<uint32_t>(body.size()));
	b.str(body);
	if(body.size() & 1) b.u8(0);
	return b.data;
}

std::string List(const char *type, const std::string &body)
{
	return Chunk("LIST", std::string(type, 4) + body);
}

std::string Ascii(const std::string &s)
{
	std::string out;
	for(char c : s) out += (c >= 32 && c < 127) ? c : '_';
	return out.empty() ? std::string("sample") : out;
}

// A bank sample with forward loops only: ping-pong loops are unrolled.
struct BankSample
{
	std::string name;
	std::vector<int16_t> pcm;
	uint32_t rate;
	bool loop = false;
	uint32_t loopStart = 0, loopEnd = 0;
	int bank = 0, program = 0;
};

BankSample MakeBankSample(const Sample &s, int index)
{
	BankSample b;
	b.name = Ascii(s.name);
	b.rate = static_cast<uint32_t>(std::clamp(std::lround(s.rate), 1L, 1000000L));
	b.bank = index / 128;
	b.program = index % 128;
	b.pcm = s.pcm;
	if(s.loopEnd > s.loopStart && s.loopEnd <= static_cast<int>(s.pcm.size()))
	{
		b.pcm.resize(s.loopEnd);
		b.loop = true;
		b.loopStart = s.loopStart;
		if(s.pingPong)
			for(int i = s.loopEnd - 2; i > s.loopStart; --i) b.pcm.push_back(s.pcm[i]);
		b.loopEnd = static_cast<uint32_t>(b.pcm.size());
	}
	if(b.pcm.empty()) b.pcm.push_back(0);
	return b;
}

std::string SoundFont(const std::vector<BankSample> &samples, const std::string &title)
{
	Bytes smpl, phdr, pbag, pgen, inst, ibag, igen, shdr;
	uint32_t pos = 0;
	for(size_t i = 0; i < samples.size(); ++i)
	{
		const auto &s = samples[i];
		for(auto v : s.pcm) smpl.le16(static_cast<uint16_t>(v));
		for(int z = 0; z < 46; ++z) smpl.le16(0);  // required padding after each sample
		const uint32_t start = pos, end = pos + static_cast<uint32_t>(s.pcm.size());
		shdr.fixed(s.name, 20);
		shdr.le32(start);
		shdr.le32(end);
		shdr.le32(s.loop ? start + s.loopStart : start);
		shdr.le32(s.loop ? start + s.loopEnd : end);
		shdr.le32(s.rate);
		shdr.u8(60);  // original pitch: middle C plays at the sample rate
		shdr.u8(0);
		shdr.le16(0);
		shdr.le16(1);  // mono
		pos = end + 46;

		phdr.fixed(s.name, 20);
		phdr.le16(s.program);
		phdr.le16(s.bank);
		phdr.le16(static_cast<unsigned>(i));
		phdr.le32(0);
		phdr.le32(0);
		phdr.le32(0);
		pbag.le16(static_cast<unsigned>(i));
		pbag.le16(0);
		pgen.le16(41);  // instrument
		pgen.le16(static_cast<unsigned>(i));

		inst.fixed(s.name, 20);
		inst.le16(static_cast<unsigned>(i));
		ibag.le16(static_cast<unsigned>(i * 2));
		ibag.le16(0);
		igen.le16(54);  // sampleModes
		igen.le16(s.loop ? 1 : 0);
		igen.le16(53);  // sampleID, last generator of the zone
		igen.le16(static_cast<unsigned>(i));
	}
	const auto n = static_cast<unsigned>(samples.size());
	phdr.fixed("EOP", 20);
	phdr.le16(0); phdr.le16(0); phdr.le16(n); phdr.le32(0); phdr.le32(0); phdr.le32(0);
	pbag.le16(n); pbag.le16(0);
	pgen.le16(0); pgen.le16(0);
	inst.fixed("EOI", 20);
	inst.le16(n);
	ibag.le16(n * 2); ibag.le16(0);
	igen.le16(0); igen.le16(0);
	shdr.fixed("EOS", 20);
	shdr.data.append(26, '\0');
	const std::string modTerminal(10, '\0');

	Bytes ifil;
	ifil.le16(2);
	ifil.le16(1);
	const std::string info = Chunk("ifil", ifil.data) + Chunk("isng", std::string("EMU8000", 8))
		+ Chunk("INAM", Ascii(title.empty() ? "openmpt-conv" : title) + '\0') + Chunk("ISFT", std::string("openmpt-conv", 13));
	const std::string pdta = Chunk("phdr", phdr.data) + Chunk("pbag", pbag.data) + Chunk("pmod", modTerminal) + Chunk("pgen", pgen.data)
		+ Chunk("inst", inst.data) + Chunk("ibag", ibag.data) + Chunk("imod", modTerminal) + Chunk("igen", igen.data) + Chunk("shdr", shdr.data);
	const std::string body = "sfbk" + List("INFO", info) + List("sdta", Chunk("smpl", smpl.data)) + List("pdta", pdta);
	Bytes riff;
	riff.str("RIFF");
	riff.le32(static_cast<uint32_t>(body.size()));
	riff.str(body);
	return riff.data;
}

std::string DownloadableSounds(const std::vector<BankSample> &samples, const std::string &title)
{
	std::string lins, wvpl;
	Bytes ptbl;
	ptbl.le32(8);
	ptbl.le32(static_cast<uint32_t>(samples.size()));
	for(size_t i = 0; i < samples.size(); ++i)
	{
		const auto &s = samples[i];
		Bytes insh, rgnh, wsmp, wlnk;
		insh.le32(1);  // one region
		insh.le32(static_cast<uint32_t>(s.bank) << 8);  // bank select MSB
		insh.le32(static_cast<uint32_t>(s.program));
		rgnh.le16(0); rgnh.le16(127);  // key range
		rgnh.le16(0); rgnh.le16(127);  // velocity range
		rgnh.le16(0); rgnh.le16(0);
		wsmp.le32(20);
		wsmp.le16(60);  // unity note
		wsmp.le16(0);
		wsmp.le32(0);
		wsmp.le32(0);
		wsmp.le32(s.loop ? 1 : 0);
		if(s.loop)
		{
			wsmp.le32(16);
			wsmp.le32(0);  // forward loop
			wsmp.le32(s.loopStart);
			wsmp.le32(s.loopEnd - s.loopStart);
		}
		wlnk.le16(0); wlnk.le16(0);
		wlnk.le32(1);
		wlnk.le32(static_cast<uint32_t>(i));
		const std::string rgn = List("rgn ", Chunk("rgnh", rgnh.data) + Chunk("wsmp", wsmp.data) + Chunk("wlnk", wlnk.data));
		lins += List("ins ", Chunk("insh", insh.data) + List("lrgn", rgn) + List("INFO", Chunk("INAM", s.name + '\0')));

		ptbl.le32(static_cast<uint32_t>(wvpl.size()));
		Bytes fmt, data;
		fmt.le16(1);  // PCM
		fmt.le16(1);
		fmt.le32(s.rate);
		fmt.le32(s.rate * 2);
		fmt.le16(2);
		fmt.le16(16);
		for(auto v : s.pcm) data.le16(static_cast<uint16_t>(v));
		wvpl += List("wave", Chunk("fmt ", fmt.data) + Chunk("data", data.data));
	}
	Bytes colh;
	colh.le32(static_cast<uint32_t>(samples.size()));
	const std::string body = std::string("DLS ") + Chunk("colh", colh.data) + List("lins", lins) + Chunk("ptbl", ptbl.data)
		+ List("wvpl", wvpl) + List("INFO", Chunk("INAM", Ascii(title.empty() ? "openmpt-conv" : title) + '\0'));
	Bytes riff;
	riff.str("RIFF");
	riff.le32(static_cast<uint32_t>(body.size()));
	riff.str(body);
	return riff.data;
}

struct Event
{
	uint32_t tick;
	int order;  // keeps note-offs before note-ons at the same tick
	std::string bytes;
};

void VarLen(std::string &out, uint32_t v)
{
	char buf[5];
	int n = 0;
	buf[n++] = static_cast<char>(v & 0x7F);
	while(v >>= 7) buf[n++] = static_cast<char>(0x80 | (v & 0x7F));
	while(n) out.push_back(buf[--n]);
}

std::string Track(std::vector<Event> events, uint32_t end)
{
	std::stable_sort(events.begin(), events.end(), [](const Event &a, const Event &b) { return std::tie(a.tick, a.order) < std::tie(b.tick, b.order); });
	std::string body;
	uint32_t now = 0;
	for(const auto &e : events)
	{
		VarLen(body, e.tick - now);
		body += e.bytes;
		now = e.tick;
	}
	VarLen(body, end > now ? end - now : 0);
	body += std::string("\xFF\x2F\x00", 3);
	Bytes b;
	b.str("MTrk");
	b.be32(static_cast<uint32_t>(body.size()));
	return b.data + body;
}

std::string Meta(int type, const std::string &text)
{
	std::string s;
	s.push_back(static_cast<char>(0xFF));
	s.push_back(static_cast<char>(type));
	VarLen(s, static_cast<uint32_t>(text.size()));
	return s + text;
}

std::string Msg(int status, int a, int b = -1)
{
	std::string s;
	s.push_back(static_cast<char>(status));
	s.push_back(static_cast<char>(a));
	if(b >= 0) s.push_back(static_cast<char>(b));
	return s;
}
}  // namespace

std::vector<Output> BuildMidi(const Timeline &tl, const ChipOptions &options, const std::filesystem::path &output, bool dls, bool quiet)
{
	// Voices take MIDI channels like chip channels: fixed mode gives each
	// pattern channel one MIDI channel, priority mode shares all of them.
	std::vector<int> prio(tl.voices.size(), 0);
	for(size_t v = 0; v < tl.voices.size(); ++v)
		for(const auto &[src, value] : options.priorities)
			if(MatchesSource(src, tl.voices[v]))
			{
				prio[v] = value;
				break;
			}
	if(!options.priority && tl.channels > midiChannels)
		std::cerr << "Warning: " << tl.channels << " pattern channels share " << midiChannels << " MIDI channels.\n";

	std::vector<int> holder(midiChannels, -1);
	std::vector<size_t> since(midiChannels);
	std::vector<int> chanOf(tl.voices.size(), -1);
	size_t dropped = 0;

	struct ChanState
	{
		int note = -1, program = -1, bank = -1, bend = -1, expr = -1, pan = -1;
	};
	std::vector<ChanState> st(midiChannels);
	std::vector<std::vector<Event>> tracks(midiChannels);
	std::map<int, int> bankIndex;  // timeline sample -> bank sample
	std::vector<BankSample> bank;
	auto tickOf = [&](double seconds) { return static_cast<uint32_t>(std::llround(seconds * ticksPerQuarter * 1e6 / usPerQuarter)); };

	for(int c = 0; c < midiChannels; ++c)
	{
		const int ch = MidiChannel(c);
		auto &t = tracks[c];
		for(auto [cc, val] : {std::pair{101, 0}, {100, 0}, {6, bendRange}, {38, 0}, {101, 127}, {100, 127}, {7, 127}})
			t.push_back({0, 0, Msg(0xB0 | ch, cc, val)});
	}

	for(size_t j = 0; j < tl.ticks.size(); ++j)
	{
		const auto &frame = tl.ticks[j].voices;
		const uint32_t now = tickOf(tl.ticks[j].time);
		std::vector<int> index(tl.voices.size(), -1);
		for(size_t k = 0; k < frame.size(); ++k) index[frame[k].voice] = static_cast<int>(k);
		auto noteOff = [&](int c) {
			if(st[c].note >= 0) tracks[c].push_back({now, 0, Msg(0x80 | MidiChannel(c), st[c].note, 0)});
			st[c].note = -1;
		};
		for(int c = 0; c < midiChannels; ++c)
			if(holder[c] >= 0 && index[holder[c]] < 0)
			{
				chanOf[holder[c]] = -1;
				holder[c] = -1;
				noteOff(c);
			}
		std::vector<size_t> order;
		for(size_t k = 0; k < frame.size(); ++k)
			if(chanOf[frame[k].voice] < 0 && frame[k].trigger && !tl.samples[frame[k].source].pcm.empty()) order.push_back(k);
		std::stable_sort(order.begin(), order.end(), [&](size_t x, size_t y) { return prio[frame[x].voice] > prio[frame[y].voice]; });
		for(size_t k : order)
		{
			const int v = frame[k].voice;
			std::vector<int> pool;
			if(options.priority)
				for(int c = 0; c < midiChannels; ++c) pool.push_back(c);
			else
				pool.push_back(tl.voices[v].channel % midiChannels);
			int best = -1;
			for(int c : pool)
				if(holder[c] < 0)
				{
					best = c;
					break;
				}
			if(best < 0)
			{
				auto score = [&](int c) {
					const auto &s = frame[index[holder[c]]];
					const bool released = s.keyOff || s.volume <= 0.0;
					const bool own = tl.voices[holder[c]].channel == tl.voices[v].channel;
					return std::make_tuple(prio[holder[c]], released ? 0 : 1, own ? 0 : 1, s.volume, static_cast<double>(since[c]));
				};
				for(int c : pool)
				{
					if(prio[holder[c]] > prio[v] || since[c] == j) continue;
					if(best < 0 || score(c) < score(best)) best = c;
				}
				if(best >= 0)
				{
					chanOf[holder[best]] = -1;
					noteOff(best);
				}
			}
			if(best < 0)
			{
				++dropped;
				continue;
			}
			holder[best] = v;
			chanOf[v] = best;
			since[best] = j;
		}

		for(int c = 0; c < midiChannels; ++c)
		{
			if(holder[c] < 0) continue;
			const auto &s = frame[index[holder[c]]];
			auto &cs = st[c];
			auto &t = tracks[c];
			const int ch = MidiChannel(c);
			auto [it, added] = bankIndex.try_emplace(s.source, static_cast<int>(bank.size()));
			if(added) bank.push_back(MakeBankSample(tl.samples[s.source], it->second));
			const auto &b = bank[it->second];
			const double semis = 60.0 + 12.0 * std::log2(std::max(1.0, s.pitch) / b.rate);
			const bool retrigger = s.trigger || cs.note < 0;
			int note = cs.note;
			if(retrigger || std::abs(semis - note) > bendRange - 0.5)
			{
				noteOff(c);
				note = std::clamp(static_cast<int>(std::lround(semis)), 0, 127);
				if(b.bank != cs.bank)
				{
					t.push_back({now, 1, Msg(0xB0 | ch, 0, b.bank)});
					cs.bank = b.bank;
					cs.program = -1;
				}
				if(b.program != cs.program)
				{
					t.push_back({now, 1, Msg(0xC0 | ch, b.program)});
					cs.program = b.program;
				}
			}
			const int bend = std::clamp(static_cast<int>(std::lround(8192 + (semis - note) / bendRange * 8192)), 0, 16383);
			const int expr = std::clamp(static_cast<int>(std::lround(127 * std::sqrt(std::clamp(s.volume, 0.0, 1.0)))), 0, 127);
			const int pan = std::clamp(static_cast<int>(std::lround((s.pan + 1) * 63.5)), 0, 127);
			if(bend != cs.bend)
			{
				t.push_back({now, 1, Msg(0xE0 | ch, bend & 0x7F, bend >> 7)});
				cs.bend = bend;
			}
			if(expr != cs.expr)
			{
				t.push_back({now, 1, Msg(0xB0 | ch, 11, expr)});
				cs.expr = expr;
			}
			if(pan != cs.pan)
			{
				t.push_back({now, 1, Msg(0xB0 | ch, 10, pan)});
				cs.pan = pan;
			}
			if(note != cs.note)
			{
				t.push_back({now, 2, Msg(0x90 | ch, note, 127)});
				cs.note = note;
			}
		}
	}
	const uint32_t end = tickOf(tl.length);
	for(int c = 0; c < midiChannels; ++c)
		if(st[c].note >= 0) tracks[c].push_back({end, 0, Msg(0x80 | MidiChannel(c), st[c].note, 0)});
	if(dropped) std::cerr << "Warning: " << dropped << " notes found no free MIDI channel and were dropped.\n";
	if(bank.empty()) throw std::runtime_error("The song plays no samples, so there is nothing to export as MIDI.");

	std::vector<Event> conductor;
	{
		std::string tempo = std::string("\xFF\x51\x03", 3);
		tempo.push_back(static_cast<char>((usPerQuarter >> 16) & 0xFF));
		tempo.push_back(static_cast<char>((usPerQuarter >> 8) & 0xFF));
		tempo.push_back(static_cast<char>(usPerQuarter & 0xFF));
		conductor.push_back({0, 0, Meta(0x03, Ascii(tl.title.empty() ? "openmpt-conv" : tl.title))});
		conductor.push_back({0, 1, tempo});
		if(tl.loopTick < tl.ticks.size())
			conductor.push_back({tickOf(tl.ticks[tl.loopTick].time), 2, Meta(0x06, "loopStart")});
		conductor.push_back({end, 3, Meta(0x06, "loopEnd")});
	}
	std::string midi;
	{
		Bytes head;
		head.str("MThd");
		head.be32(6);
		head.be16(1);
		int used = 0;
		for(const auto &t : tracks) used += t.size() > 7;
		head.be16(static_cast<unsigned>(1 + used));
		head.be16(ticksPerQuarter);
		midi = head.data + Track(conductor, end);
		for(auto &t : tracks)
			if(t.size() > 7) midi += Track(std::move(t), end);
	}
	auto bankPath = output;
	bankPath.replace_extension(dls ? ".dls" : ".sf2");
	if(!quiet) std::cerr << "MIDI: " << bank.size() << " instruments in " << bankPath.filename().string() << ", " << tl.length << " s.\n";
	return {{output, midi}, {bankPath, dls ? DownloadableSounds(bank, tl.title) : SoundFont(bank, tl.title)}};
}
}  // namespace conv
