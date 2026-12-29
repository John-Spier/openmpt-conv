// Nugget's PSM event stream (ps1dev/standards PSM.md, version 1) for every
// console, with the console's own bank: the PS1/PS2 VAB, the Dreamcast MPB,
// the N64 .ctl/.tbl, the GBA voicegroup (.m4b), the DS SBNK/SWAR
// (specs/psm.md). The banks come from the console sequence writers; each
// NOTE_ON's program and tone are found in the bank as its player would.
#include "nugget.h"
#include "seq_model.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>

namespace conv
{
namespace
{
enum : uint8_t
{
	PsmNoteOn = 0x00,
	PsmNoteOff = 0x01,
	PsmPitchBend = 0x02,
	PsmVolume = 0x03,
	PsmPan = 0x04,
	PsmExpression = 0x05,
	PsmModulation = 0x07,
	PsmReverb = 0x08,
	PsmProgram = 0x09,
	PsmTempo = 0x0A,
	PsmLoopPoint = 0x0B,
	PsmEnd = 0x0C,
	PsmLongWait = 0xFF,
};

// The bank's (program, tone) pairs that play a note of a song program
// (TrackedSong::programs index); empty if none does.
using Tones = std::function<std::vector<std::pair<int, int>>(int program, int note, int velocity)>;

uint32_t Linear(int v)
{
	v = std::clamp(v, 0, 127);
	return static_cast<uint32_t>(std::clamp<long>(std::lround(v * v / 127.0), v > 0 ? 1 : 0, 127));
}

uint32_t TickRate(int division, uint32_t usPerQuarter)
{
	const double rate = division * 1e6 / std::max<uint32_t>(1, usPerQuarter);
	return static_cast<uint32_t>(std::clamp(std::llround(rate * 65536.0), 1LL, 0xFFFFFFFFLL));
}

std::string BuildStream(const MidiSong &midi, const TrackedSong &song, const Tones &tones, std::vector<std::string> &warnings)
{
	struct Event
	{
		uint64_t tick;
		int order;  // at one tick: loop point, tempo, note-offs, controls, note-ons, end
		size_t seq;
		uint8_t type, channel;
		uint32_t data;
	};
	std::vector<Event> ev;
	auto add = [&](uint64_t tick, int order, uint8_t type, int channel, uint32_t data) {
		ev.push_back({tick, order, ev.size(), type, static_cast<uint8_t>(channel), data});
		return ev.size() - 1;
	};
	const bool loop = song.loopStart >= 0 && song.loopEnd > song.loopStart;
	const uint64_t stop = loop ? static_cast<uint64_t>(song.loopEnd) : UINT64_MAX;
	add(0, 1, PsmTempo, 0, TickRate(song.division, song.tempo));
	add(loop ? static_cast<uint64_t>(song.loopStart) : 0, 0, PsmLoopPoint, 0, 0);

	// TrackSong keeps neither reverb nor modulation: take them from the file,
	// with the channels numbered as TrackSong numbers its tracks.
	std::set<int> used;
	for(const auto &e : midi.events)
		if(e.kind == MidiEvent::NoteOn) used.insert(e.channel);
	std::map<int, int> trackOf;
	int n = 0;
	for(int c : used) trackOf[c] = n++ % 16;
	bool reverbSet = false;
	for(const auto &e : midi.events)
		if(e.kind == MidiEvent::Control && (e.a == 91 || e.a == 1) && trackOf.count(e.channel) && e.tick < stop)
		{
			add(e.tick, 3, e.a == 91 ? PsmReverb : PsmModulation, trackOf[e.channel], std::min<int>(e.b, 127));
			reverbSet = reverbSet || e.a == 91;
		}
	// Players start channels at reverb 40; a song that never sets it is dry,
	// as the other console outputs make it.
	if(!reverbSet)
		for(size_t t = 0; t < song.tracks.size(); ++t) add(0, 3, PsmReverb, static_cast<int>(t), 0);

	uint64_t last = 0;
	int dropped = 0, clampedBends = 0;
	for(size_t t = 0; t < song.tracks.size(); ++t)
	{
		const int ch = static_cast<int>(t);
		int program = -1, range = 2, bend = 0;
		std::map<int, size_t> offOf;  // key -> its NOTE_OFF
		auto bendValue = [&] {
			// psmplayer reads 8192 as 2 semitones; the range is applied here.
			const long v = std::lround(bend * range / 2.0);
			if(v > 32767 || v < -32768) ++clampedBends;
			return static_cast<uint32_t>(static_cast<uint16_t>(static_cast<int16_t>(std::clamp<long>(v, -32768, 32767))));
		};
		for(const auto &e : song.tracks[t])
		{
			if(e.tick >= stop) break;
			last = std::max<uint64_t>(last, e.tick);
			switch(e.kind)
			{
			case TrackEvent::Note:
			{
				if(program < 0 || e.a < 0 || e.a > 127) break;
				const auto list = tones(program, e.a, e.b);
				if(list.empty())
				{
					++dropped;
					break;
				}
				const uint64_t end = std::min<uint64_t>(stop, uint64_t(e.tick) + std::max<uint32_t>(1, e.length));
				// A key struck again while it sounds ends the first note there.
				if(const auto it = offOf.find(e.a); it != offOf.end() && ev[it->second].tick > e.tick) ev[it->second].tick = e.tick;
				const int velocity = std::clamp(e.b, 1, 127);
				for(const auto &[p, tone] : list) add(e.tick, 4, PsmNoteOn, ch, static_cast<uint32_t>(e.a | velocity << 8 | (p & 0xFF) << 16 | (tone & 0xFF) << 24));
				offOf[e.a] = add(end, 2, PsmNoteOff, ch, static_cast<uint32_t>(e.a));
				last = std::max(last, end);
				break;
			}
			case TrackEvent::Program:
				program = e.a;
				if(program >= 0 && program < static_cast<int>(song.programs.size()) && !song.programs[program].notes.empty())
				{
					const auto list = tones(program, song.programs[program].notes.front(), 100);
					if(!list.empty()) add(e.tick, 3, PsmProgram, ch, static_cast<uint32_t>(list.front().first));
				}
				break;
			// psmplayer's volume and expression are linear; MIDI's (General MIDI's
			// 40 log10) are squared.
			case TrackEvent::Volume: add(e.tick, 3, PsmVolume, ch, Linear(e.a)); break;
			case TrackEvent::Expression: add(e.tick, 3, PsmExpression, ch, Linear(e.a)); break;
			case TrackEvent::Pan: add(e.tick, 3, PsmPan, ch, static_cast<uint32_t>(std::clamp(e.a, 0, 127))); break;
			case TrackEvent::Bend:
				bend = e.a;
				add(e.tick, 3, PsmPitchBend, ch, bendValue());
				break;
			case TrackEvent::BendRange:
				range = std::max(0, e.a);
				if(bend) add(e.tick, 3, PsmPitchBend, ch, bendValue());
				break;
			case TrackEvent::Tempo: add(e.tick, 1, PsmTempo, 0, TickRate(song.division, e.value)); break;
			}
		}
	}
	add(loop ? static_cast<uint64_t>(song.loopEnd) : std::max<uint64_t>(song.endTick, last), 5, PsmEnd, 0, 0);
	std::sort(ev.begin(), ev.end(), [](const Event &a, const Event &b) { return std::tie(a.tick, a.order, a.seq) < std::tie(b.tick, b.order, b.seq); });
	if(dropped) Warn(warnings, "PSM: " + std::to_string(dropped) + " notes have no tone in the bank and were left out.");
	if(clampedBends) Warn(warnings, "PSM: a bend range above 7 semitones is clamped (" + std::to_string(clampedBends) + " bends).");

	std::string out("PSM\0", 4);
	PutLe(out, 1, 4);
	PutLe(out, TickRate(song.division, song.tempo), 4);
	const size_t countAt = out.size();
	PutLe(out, 0, 4);
	uint32_t count = 0;
	uint64_t now = 0;
	auto put = [&](uint32_t delta, uint8_t type, uint8_t channel, uint32_t data) {
		PutLe(out, delta, 2);
		out.push_back(static_cast<char>(type));
		out.push_back(static_cast<char>(channel));
		PutLe(out, data, 4);
		++count;
	};
	for(const auto &e : ev)
	{
		uint64_t gap = e.tick - now;
		now = e.tick;
		if(gap > 0xFFFF)
		{
			// LONG_WAIT waits its delta, then its data.
			put(0xFFFF, PsmLongWait, 0, static_cast<uint32_t>(std::min<uint64_t>(gap - 0xFFFF, 0xFFFFFFFFu)));
			gap = 0;
		}
		put(static_cast<uint32_t>(gap), e.type, e.channel, e.data);
	}
	for(int i = 0; i < 4; ++i) out[countAt + i] = static_cast<char>(count >> (8 * i));
	return out;
}

// PS1, PS2: programs as the SEQ's VMAP numbers them (melodic, then drum kits
// in groups of notes), VAB program slots (the tone table holds 16 tones for
// each program that has tones, in order) and tone key ranges.
Tones VabTones(const std::string &seq, const std::string &vab, const TrackedSong &song)
{
	struct Entry
	{
		int bank, program, number, lo, hi;
		bool drum;
	};
	std::vector<Entry> map;
	const size_t at = seq.rfind("VMAP");
	if(at == std::string::npos) throw std::logic_error("PSM: the SEQ has no VMAP table.");
	std::istringstream text(seq.substr(at + 8, Le(seq, at + 4, 4)));
	for(std::string line; std::getline(text, line);)
	{
		Entry e{};
		std::string kind;
		std::istringstream fields(line);
		fields >> e.bank >> e.program >> e.number >> kind;
		e.drum = kind.rfind("keys=", 0) == 0;
		e.lo = 0, e.hi = 127;
		if(e.drum) std::sscanf(kind.c_str(), "keys=%d-%d", &e.lo, &e.hi);
		map.push_back(e);
	}
	std::vector<int> slot(128, -1);
	for(int i = 0, s = 0; i < 128; ++i)
		if(Le(vab, 32 + 16 * i, 1)) slot[i] = s++;
	return [map, slot, vab, &song](int p, int note, int) -> std::vector<std::pair<int, int>> {
		const auto &sp = song.programs[p];
		for(const auto &e : map)
		{
			if(e.drum != sp.drum || e.program != sp.program || (sp.drum ? note < e.lo || note > e.hi : e.bank != sp.bank)) continue;
			if(e.number < 0 || e.number >= 128 || slot[e.number] < 0) return {};
			const int tones = static_cast<int>(Le(vab, 32 + 16 * e.number, 1));
			for(int k = 0; k < std::min(tones, 16); ++k)
			{
				const size_t tone = 32 + 2048 + 32 * (16 * size_t(slot[e.number]) + k);
				if(static_cast<int>(Le(vab, tone + 6, 1)) <= note && note <= static_cast<int>(Le(vab, tone + 7, 1))) return {{slot[e.number], k}};
			}
			return {};
		}
		return {};
	};
}

// Dreamcast: an MPB program a song program; the split of layer 0 (48 bytes
// each, keys at +36 and +37) that holds the note.
Tones MpbTones(const std::string &mpb)
{
	return [mpb](int p, int note, int) -> std::vector<std::pair<int, int>> {
		if(p < 0 || static_cast<uint32_t>(p) >= Le(mpb, 20, 4)) return {};
		const uint32_t layer = Le(mpb, Le(mpb, Le(mpb, 16, 4) + 4 * p, 4), 4);
		if(!layer) return {};
		const uint32_t splits = Le(mpb, layer + 4, 4);
		for(uint32_t i = 0; i < Le(mpb, layer, 4); ++i)
			if(static_cast<int>(Le(mpb, splits + 48 * i + 36, 1)) <= note && note <= static_cast<int>(Le(mpb, splits + 48 * i + 37, 1))) return {{p, static_cast<int>(i)}};
		return {};
	};
}

// Nintendo 64: an instrument a song program; the sound whose key map holds
// the note and velocity.
Tones CtlTones(const std::string &ctl)
{
	return [ctl](int p, int note, int velocity) -> std::vector<std::pair<int, int>> {
		const uint32_t bank = Be(ctl, 4, 4);
		if(p < 0 || static_cast<uint32_t>(p) >= Be(ctl, bank, 2)) return {};
		const uint32_t ins = Be(ctl, bank + 12 + 4 * p, 4);
		if(!ins) return {};
		for(uint32_t s = 0; s < Be(ctl, ins + 14, 2); ++s)
		{
			const uint32_t map = Be(ctl, Be(ctl, ins + 16 + 4 * s, 4) + 4, 4);
			const int velLo = Be(ctl, map, 1), velHi = Be(ctl, map + 1, 1), keyLo = Be(ctl, map + 2, 1), keyHi = Be(ctl, map + 3, 1);
			if(keyLo <= note && note <= keyHi && velLo <= velocity && velocity <= velHi) return {{p, static_cast<int>(s)}};
		}
		return {};
	};
}

// Game Boy Advance: a voice a song program; a key split's key table gives the
// sub-voice, a rhythm voice's sub-voice is the note.
Tones M4bTones(const std::string &m4b)
{
	return [m4b](int p, int note, int) -> std::vector<std::pair<int, int>> {
		if(p < 0 || p >= 128) return {};
		const size_t at = 16 + 12 * size_t(p);
		const int type = Le(m4b, at, 1);
		if(type == 0x40) return {{p, static_cast<int>(Le(m4b, Le(m4b, at + 8, 4) + note, 1))}};
		if(type == 0x80) return {{p, note}};
		return {{p, 0}};
	};
}

// Nintendo DS: an SBNK instrument a song program; the region of a key split
// (by its top keys) or of a drum set (by the note).
Tones SbnkTones(const std::string &sbnk)
{
	return [sbnk](int p, int note, int) -> std::vector<std::pair<int, int>> {
		if(p < 0 || static_cast<uint32_t>(p) >= Le(sbnk, 56, 4)) return {};
		const int type = Le(sbnk, 60 + 4 * size_t(p), 1);
		const uint32_t at = Le(sbnk, 61 + 4 * size_t(p), 2);
		if(type == 0) return {};
		if(type == 16)
		{
			const int lo = Le(sbnk, at, 1), hi = Le(sbnk, at + 1, 1);
			if(note < lo || note > hi) return {};
			return {{p, note - lo}};
		}
		if(type == 17)
		{
			for(int i = 0; i < 8; ++i)
			{
				const int top = Le(sbnk, at + i, 1);
				if(i > 0 && top == 0) break;
				if(note <= top) return {{p, i}};
			}
			return {};
		}
		return {{p, 0}};
	};
}
}  // namespace

PsmSet BuildPsmSet(const std::string &midiData, const std::string &bankData, const std::filesystem::path &output, const SeqOptions &options)
{
	if(!IsNuggetConsole(options.console)) throw std::invalid_argument("Unknown console " + options.console + ".");
	std::vector<std::string> warnings;
	const auto midi = ReadMidi(midiData, warnings);
	const auto song = TrackSong(midi, 16, warnings);
	SeqOptions o = options;
	o.psmBank = true;
	PsmSet set;
	Tones tones;
	auto with = [&](std::filesystem::path path, const char *ext) { return path.replace_extension(ext); };
	const auto &c = options.console;
	if(c == "ps1" || c == "ps2")
	{
		auto files = WritePs1Seq(midiData, bankData, output, o);
		set.bank.assign(files.begin() + 1, files.end());
		tones = VabTones(files[0].bytes, files[1].bytes, song);
	} else if(c == "dc")
	{
		auto files = WriteManatee(midiData, bankData, output, o);
		set.bank = {files[2]};
		tones = MpbTones(files[2].bytes);
	} else if(c == "n64")
	{
		auto files = WriteN64(midiData, bankData, output, o);
		set.bank = {{with(output, ".ctl"), files[0].bytes}, files[1]};
		tones = CtlTones(files[0].bytes);
	} else if(c == "gba")
	{
		set.bank = WriteMp2k(midiData, bankData, output, o);
		tones = M4bTones(set.bank[0].bytes);
	} else
	{
		set.bank = WriteSdat(midiData, bankData, output, o);
		tones = SbnkTones(set.bank[0].bytes);
	}
	set.psm = BuildStream(midi, song, tones, warnings);
	set.loops = song.loopStart >= 0 && song.loopEnd > song.loopStart;
	for(const auto &w : warnings) std::cerr << "Warning: " << w << '\n';
	std::cerr << "PSM: " << Le(set.psm, 12, 4) << " events for " << c << ".\n";
	return set;
}

std::vector<Output> WritePsm(const std::string &midi, const std::string &bank, const std::filesystem::path &output, const SeqOptions &options)
{
	auto set = BuildPsmSet(midi, bank, output, options);
	std::vector<Output> files{{output, set.psm}};
	files.insert(files.end(), set.bank.begin(), set.bank.end());
	return files;
}
}  // namespace conv
