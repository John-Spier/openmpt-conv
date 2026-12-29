// MIDI and SF2/DLS reading for the console sequence outputs (seq_model.h).
// The SF2 and DLS readers follow John-Spier/sf2vab: zones in SF2 units,
// preset and instrument generators combined, DLS articulations converted.
#include "seq_model.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>

namespace conv
{
namespace
{
constexpr double pi = 3.14159265358979323846;

uint32_t Le32(const std::string &d, size_t at) { return at + 4 <= d.size() ? uint32_t(uint8_t(d[at])) | uint32_t(uint8_t(d[at + 1])) << 8 | uint32_t(uint8_t(d[at + 2])) << 16 | uint32_t(uint8_t(d[at + 3])) << 24 : 0; }
uint16_t Le16(const std::string &d, size_t at) { return at + 2 <= d.size() ? uint16_t(uint8_t(d[at]) | uint8_t(d[at + 1]) << 8) : 0; }
int16_t Les16(const std::string &d, size_t at) { return static_cast<int16_t>(Le16(d, at)); }
int32_t Les32(const std::string &d, size_t at) { return static_cast<int32_t>(Le32(d, at)); }
uint32_t Be32(const std::string &d, size_t at) { return at + 4 <= d.size() ? uint32_t(uint8_t(d[at])) << 24 | uint32_t(uint8_t(d[at + 1])) << 16 | uint32_t(uint8_t(d[at + 2])) << 8 | uint8_t(d[at + 3]) : 0; }
uint16_t Be16(const std::string &d, size_t at) { return at + 2 <= d.size() ? uint16_t(uint8_t(d[at]) << 8 | uint8_t(d[at + 1])) : 0; }

std::string CString(const std::string &d, size_t at, size_t n)
{
	std::string s = d.substr(std::min(at, d.size()), n);
	s = s.substr(0, s.find('\0'));
	while(!s.empty() && static_cast<unsigned char>(s.back()) <= ' ') s.pop_back();
	for(auto &c : s)
		if(c < 32 || c > 126) c = '_';
	return s;
}
}  // namespace

void Warn(std::vector<std::string> &warnings, const std::string &message)
{
	if(std::find(warnings.begin(), warnings.end(), message) == warnings.end()) warnings.push_back(message);
}

double TimecentsToMs(double timecents)
{
	return timecents <= -12000 ? 0.0 : 1000.0 * std::pow(2.0, timecents / 1200.0);
}

// ---------------------------------------------------------------- MIDI

MidiSong ReadMidi(const std::string &data, std::vector<std::string> &warnings)
{
	const size_t start = data.find("MThd");
	if(start == std::string::npos || start + 14 > data.size()) throw std::runtime_error("Not a MIDI file (no MThd).");
	const uint32_t headerLength = Be32(data, start + 4);
	const int format = Be16(data, start + 8), declared = Be16(data, start + 10), division = Be16(data, start + 12);
	if(division & 0x8000) throw std::runtime_error("SMPTE time division in MIDI files is not supported.");
	MidiSong song;
	song.division = division ? division : 480;
	size_t pos = start + 8 + headerLength;
	int track = 0, maxPort = 0;
	uint32_t offset = 0;  // format 2: tracks play one after another
	while(pos + 8 <= data.size())
	{
		if(data.compare(pos, 4, "MTrk"))
		{
			const size_t next = data.find("MTrk", pos + 1);
			if(next == std::string::npos) break;
			pos = next;
			continue;
		}
		const size_t length = Be32(data, pos + 4);
		size_t p = pos + 8;
		const size_t end = std::min(data.size(), p + length);
		uint32_t tick = offset;
		uint8_t status = 0;
		int index = 0, port = 0;
		bool truncated = false;
		auto varLen = [&](uint32_t &value) {
			value = 0;
			for(int i = 0; i < 4; ++i)
			{
				if(p >= end) return false;
				const uint8_t b = static_cast<uint8_t>(data[p++]);
				value = (value << 7) | (b & 0x7F);
				if(!(b & 0x80)) return true;
			}
			return true;
		};
		auto add = [&](MidiEvent e) {
			e.tick = tick;
			e.track = track;
			e.index = index++;
			song.events.push_back(std::move(e));
		};
		while(p < end)
		{
			uint32_t delta;
			if(!varLen(delta))
			{
				truncated = true;
				break;
			}
			tick += delta;
			if(p >= end) break;
			uint8_t b = static_cast<uint8_t>(data[p]);
			if(b & 0x80)
			{
				++p;
				if(b < 0xF0) status = b;
			} else if(!status)
			{
				++p;  // a data byte with no status
				continue;
			} else
				b = status;
			if(b == 0xFF)
			{
				if(p >= end)
				{
					truncated = true;
					break;
				}
				const uint8_t type = static_cast<uint8_t>(data[p++]);
				uint32_t n;
				if(!varLen(n) || p + n > end)
				{
					truncated = true;
					break;
				}
				const std::string meta = data.substr(p, n);
				p += n;
				MidiEvent e;
				if(type == 0x51 && n == 3)
				{
					e.kind = MidiEvent::Tempo;
					e.value = uint32_t(uint8_t(meta[0])) << 16 | uint32_t(uint8_t(meta[1])) << 8 | uint8_t(meta[2]);
					song.hasTempo = true;
					add(e);
				} else if(type == 0x58 && n >= 2)
				{
					e.kind = MidiEvent::TimeSignature;
					e.value = uint32_t(uint8_t(meta[0])) << 8 | uint8_t(meta[1]);
					add(e);
				} else if((type == 0x06 || type == 0x01) && n)
				{
					e.kind = MidiEvent::Marker;
					e.text = meta;
					add(e);
				} else if(type == 0x21 && n)
				{
					port = std::min<int>(uint8_t(meta[0]), 7);
					maxPort = std::max(maxPort, port);
				} else if(type == 0x2F)
					break;
			} else if(b == 0xF0 || b == 0xF7)
			{
				uint32_t n;
				if(!varLen(n) || p + n > end)
				{
					truncated = true;
					break;
				}
				MidiEvent e;
				e.kind = MidiEvent::SysEx;
				e.channel = static_cast<uint8_t>(16 * port);
				e.text = data.substr(p, n);
				p += n;
				add(e);
			} else
			{
				const int high = b & 0xF0;
				const size_t n = (high == 0xC0 || high == 0xD0) ? 1 : 2;
				if(p + n > end)
				{
					truncated = true;
					break;
				}
				const uint8_t a1 = static_cast<uint8_t>(data[p]), a2 = n > 1 ? static_cast<uint8_t>(data[p + 1]) : 0;
				p += n;
				if((a1 | a2) & 0x80) continue;
				MidiEvent e;
				e.channel = static_cast<uint8_t>((b & 0x0F) + 16 * port);
				e.a = a1;
				e.b = a2;
				if(high == 0x90 && a2)
					e.kind = MidiEvent::NoteOn;
				else if(high == 0x80 || high == 0x90)
					e.kind = MidiEvent::NoteOff;
				else if(high == 0xB0)
					e.kind = MidiEvent::Control;
				else if(high == 0xC0)
					e.kind = MidiEvent::Program;
				else if(high == 0xE0)
					e.kind = MidiEvent::Bend;
				else
					continue;  // aftertouch
				add(e);
			}
		}
		if(truncated) Warn(warnings, "MIDI track " + std::to_string(track) + " is truncated.");
		song.endTick = std::max(song.endTick, tick);
		if(format == 2) offset = tick;
		++track;
		pos = end;
	}
	if(track != declared) Warn(warnings, "The MIDI header counts " + std::to_string(declared) + " tracks; the file has " + std::to_string(track) + ".");
	song.ports = maxPort + 1;
	std::stable_sort(song.events.begin(), song.events.end(), [](const MidiEvent &x, const MidiEvent &y) {
		return std::make_tuple(x.tick, x.kind == MidiEvent::NoteOff ? 0 : 1, x.track, x.index) < std::make_tuple(y.tick, y.kind == MidiEvent::NoteOff ? 0 : 1, y.track, y.index);
	});
	for(const auto &e : song.events) song.endTick = std::max(song.endTick, e.tick);
	return song;
}

std::pair<int64_t, int64_t> FindMidiLoop(const MidiSong &song)
{
	int64_t start = -1, end = -1;
	for(const auto &e : song.events)
	{
		if(e.kind == MidiEvent::Marker)
		{
			std::string t;
			for(char c : e.text)
				if(c != ' ' && c != '_') t += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			if((t == "loopstart" || t == "loop" || t == "[") && start < 0)
				start = e.tick;
			else if(t == "loopend" || t == "]")
				end = e.tick;
		} else if(e.kind == MidiEvent::Control && e.a == 111 && start < 0)
			start = e.tick;
	}
	if(start < 0)
	{
		// The N64 Soundbank Tool's loop controllers: 102 starts, 103 ends.
		for(const auto &e : song.events)
			if(e.kind == MidiEvent::Control && e.a == 102 && start < 0)
				start = e.tick;
			else if(e.kind == MidiEvent::Control && e.a == 103 && start >= 0)
				end = e.tick;
	}
	if(start >= 0 && (end <= start)) end = std::max<int64_t>(song.endTick, start + 1);
	return {start, end};
}

int GsRhythmPart(const MidiEvent &e, bool &drum)
{
	const auto &x = e.text;
	if(e.kind != MidiEvent::SysEx || x.size() < 8 || uint8_t(x[0]) != 0x41 || uint8_t(x[2]) != 0x42 || uint8_t(x[3]) != 0x12 || uint8_t(x[4]) != 0x40
		|| (uint8_t(x[5]) & 0xF0) != 0x10 || uint8_t(x[6]) != 0x15)
		return -1;
	int part = uint8_t(x[5]) & 0x0F;
	part = part == 0 ? 9 : part < 10 ? part - 1 : part;
	drum = x[7] != 0;
	return e.channel + part;
}

TrackedSong TrackSong(const MidiSong &song, int maxTracks, std::vector<std::string> &warnings)
{
	TrackedSong out;
	out.division = song.division;
	out.endTick = song.endTick;
	std::tie(out.loopStart, out.loopEnd) = FindMidiLoop(song);
	for(const auto &e : song.events)
	{
		if(e.tick > 0) break;
		if(e.kind == MidiEvent::Tempo) out.tempo = e.value;
		if(e.kind == MidiEvent::TimeSignature)
		{
			out.numerator = e.value >> 8;
			out.denominator = e.value & 0xFF;
		}
	}
	// A track for each channel that plays notes; further ones share.
	std::set<int> used;
	for(const auto &e : song.events)
		if(e.kind == MidiEvent::NoteOn) used.insert(e.channel);
	std::map<int, int> trackOf;
	int n = 0;
	for(int c : used) trackOf[c] = n++ % std::max(1, maxTracks);
	if(n > maxTracks) Warn(warnings, "The song plays on " + std::to_string(n) + " MIDI channels; " + std::to_string(n - maxTracks) + " share a track with another (" + std::to_string(maxTracks) + " at most).");
	out.tracks.resize(std::max(1, std::min(n, maxTracks)));

	constexpr int channels = 256;
	std::vector<int> msb(channels, 0), lsb(channels, 0), prog(channels, 0), bendRange(channels, 2), rpnMsb(channels, 127), rpnLsb(channels, 127), param(channels, 0);
	std::vector<bool> drumPart(channels), pedal(channels, false);
	for(int c = 0; c < channels; ++c) drumPart[c] = c % 16 == 9;
	std::vector<int> trackProgram(out.tracks.size(), -1);
	std::map<std::tuple<int, int, bool>, int> programOf;
	std::vector<std::set<int>> programNotes;
	struct Held
	{
		int track;
		size_t event;
		uint32_t start;
	};
	std::map<std::pair<int, int>, std::deque<Held>> active;  // (channel, key)
	std::vector<std::vector<Held>> sustained(channels);
	auto finish = [&](const Held &h, uint32_t tick) {
		out.tracks[h.track][h.event].length = tick > h.start ? tick - h.start : 0;
	};
	auto release = [&](int c, int key, uint32_t tick) {
		auto it = active.find({c, key});
		if(it == active.end() || it->second.empty()) return;
		const Held h = it->second.front();
		it->second.pop_front();
		if(pedal[c])
			sustained[c].push_back(h);
		else
			finish(h, tick);
	};
	for(const auto &e : song.events)
	{
		const int c = e.channel;
		const auto t = trackOf.find(c);
		if(e.kind == MidiEvent::Tempo)
		{
			if(e.tick > 0) out.tracks[0].push_back({e.tick, TrackEvent::Tempo, 0, 0, 0, e.value});
			continue;
		}
		if(e.kind == MidiEvent::SysEx)
		{
			bool drum = false;
			const int part = GsRhythmPart(e, drum);
			if(part >= 0 && part < channels) drumPart[part] = drum;
			continue;
		}
		if(t == trackOf.end()) continue;  // a channel without notes
		auto &track = out.tracks[t->second];
		switch(e.kind)
		{
		case MidiEvent::NoteOn:
		{
			const bool drum = drumPart[c] || msb[c] == 120 || msb[c] == 127;
			const auto key = std::make_tuple(drum ? 128 : (msb[c] ? msb[c] : lsb[c]), prog[c], drum);
			auto [it, added] = programOf.try_emplace(key, static_cast<int>(out.programs.size()));
			if(added)
			{
				out.programs.push_back({std::get<0>(key), std::get<1>(key), drum, {}, bendRange[c]});
				programNotes.emplace_back();
			}
			const int p = it->second;
			programNotes[p].insert(e.a);
			out.programs[p].bendRange = std::max(out.programs[p].bendRange, bendRange[c]);
			if(trackProgram[t->second] != p)
			{
				track.push_back({e.tick, TrackEvent::Program, p});
				trackProgram[t->second] = p;
			}
			// A key struck again while the pedal holds it ends the held note.
			for(auto h = sustained[c].begin(); h != sustained[c].end();)
				if(track[h->event].a == e.a && h->track == t->second)
				{
					finish(*h, e.tick);
					h = sustained[c].erase(h);
				} else
					++h;
			track.push_back({e.tick, TrackEvent::Note, e.a, e.b});
			active[{c, e.a}].push_back({t->second, track.size() - 1, e.tick});
			break;
		}
		case MidiEvent::NoteOff:
			release(c, e.a, e.tick);
			break;
		case MidiEvent::Program:
			prog[c] = e.a;
			break;
		case MidiEvent::Bend:
			track.push_back({e.tick, TrackEvent::Bend, (e.a | e.b << 7) - 8192});
			break;
		case MidiEvent::Control:
			switch(e.a)
			{
			case 0: msb[c] = e.b; break;
			case 32: lsb[c] = e.b; break;
			case 7: track.push_back({e.tick, TrackEvent::Volume, e.b}); break;
			case 11: track.push_back({e.tick, TrackEvent::Expression, e.b}); break;
			case 10: track.push_back({e.tick, TrackEvent::Pan, e.b}); break;
			case 64:
				pedal[c] = e.b >= 64;
				if(!pedal[c])
				{
					for(const auto &h : sustained[c]) finish(h, e.tick);
					sustained[c].clear();
				}
				break;
			case 101: rpnMsb[c] = e.b; param[c] = 1; break;
			case 100: rpnLsb[c] = e.b; param[c] = 1; break;
			case 99:
			case 98: param[c] = 2; break;
			case 6:
				if(param[c] == 1 && rpnMsb[c] == 0 && rpnLsb[c] == 0)
				{
					bendRange[c] = std::clamp<int>(e.b, 1, 48);
					track.push_back({e.tick, TrackEvent::BendRange, bendRange[c]});
				}
				break;
			case 120:
			case 123:
				for(auto &[key, stack] : active)
					if(key.first == c)
						while(!stack.empty()) release(c, key.second, e.tick);
				break;
			case 121:
				param[c] = 0;
				break;
			default: break;
			}
			break;
		default:
			break;
		}
	}
	const uint32_t end = std::max(out.endTick, song.events.empty() ? 0 : song.events.back().tick);
	for(auto &[key, stack] : active)
		for(const auto &h : stack) finish(h, end);
	for(auto &list : sustained)
		for(const auto &h : list) finish(h, end);
	for(size_t p = 0; p < out.programs.size(); ++p) out.programs[p].notes.assign(programNotes[p].begin(), programNotes[p].end());
	return out;
}

// ---------------------------------------------------------------- banks

namespace
{
// A sample as the bank holds it: positions in one 16-bit PCM blob.
struct RawSample
{
	std::string name;
	uint32_t start = 0, end = 0, loopStart = 0, loopEnd = 0;
	uint32_t rate = 44100;
	int originalKey = 60, correction = 0;
	unsigned type = 1;
	int link = -1;
};

// A zone before its sample is cut: SF2 units.
struct RawZone
{
	int keyLo = 0, keyHi = 127, velLo = 0, velHi = 127;
	int sample = -1;
	double attenuation = 0, pan = 0;
	int modes = 0, rootKey = -1, fine = 0, coarse = 0, scaleTuning = 100;
	double attack = -12000, hold = -12000, decay = -12000, sustain = 0, release = -12000;
	int startOff = 0, endOff = 0, loopStartOff = 0, loopEndOff = 0;
};

struct Chunk
{
	size_t start = 0, end = 0;
	bool valid() const { return end > start; }
};

// Children of a RIFF/LIST payload: (id, list type or empty, payload).
struct Child
{
	std::string id, type;
	Chunk payload;
	size_t chunkStart;
};
std::vector<Child> Children(const std::string &d, size_t a, size_t b)
{
	std::vector<Child> out;
	while(a + 8 <= b)
	{
		const std::string id = d.substr(a, 4);
		const uint32_t size = Le32(d, a + 4);
		const size_t end = std::min<size_t>(b, a + 8 + size);
		if(id == "LIST" || id == "RIFF")
			out.push_back({id, d.substr(a + 8, 4), {a + 12, end}, a});
		else
			out.push_back({id, "", {a + 8, end}, a});
		a += 8 + size + (size & 1);
		if(size > b) break;
	}
	return out;
}

// SF2: every chunk of the sfbk body, lists flattened.
void FlatChunks(const std::string &d, size_t a, size_t b, std::map<std::string, Chunk> &out)
{
	for(const auto &c : Children(d, a, b))
	{
		if(c.id == "LIST")
			FlatChunks(d, c.payload.start, c.payload.end, out);
		else
			out.emplace(c.id, c.payload);
	}
}

using Gens = std::map<int, int>;
enum
{
	GenStartOff = 0,
	GenEndOff = 1,
	GenLoopStartOff = 2,
	GenLoopEndOff = 3,
	GenStartCoarse = 4,
	GenEndCoarse = 12,
	GenPan = 17,
	GenAttack = 34,
	GenHold = 35,
	GenDecay = 36,
	GenSustain = 37,
	GenRelease = 38,
	GenInstrument = 41,
	GenKeyRange = 43,
	GenVelRange = 44,
	GenLoopStartCoarse = 45,
	GenAttenuation = 48,
	GenLoopEndCoarse = 50,
	GenCoarseTune = 51,
	GenFineTune = 52,
	GenSampleId = 53,
	GenSampleModes = 54,
	GenScaleTuning = 56,
	GenRootKey = 58,
};
int GenDefault(int gen)
{
	switch(gen)
	{
	case GenAttack:
	case GenHold:
	case GenDecay:
	case GenRelease: return -12000;
	case GenRootKey: return -1;
	case GenScaleTuning: return 100;
	default: return 0;
	}
}
bool NonAdditive(int gen)
{
	switch(gen)
	{
	case 0: case 1: case 2: case 3: case 4: case 12: case 45: case 46: case 47: case 50: case 54: case 57: case 58:
	case GenInstrument: case GenSampleId: case GenKeyRange: case GenVelRange: return true;
	default: return false;
	}
}

struct ZoneList
{
	std::string name;
	size_t record;
	std::vector<Gens> zones;
};
std::vector<ZoneList> ParseZoneLists(const std::string &d, Chunk hdr, size_t recordSize, size_t bagField, Chunk bag, Chunk gen, int linkGen)
{
	std::vector<uint16_t> bags;
	for(size_t i = bag.start; i + 4 <= bag.end; i += 4) bags.push_back(Le16(d, i));
	std::vector<std::pair<uint16_t, int16_t>> gens;
	for(size_t i = gen.start; i + 4 <= gen.end; i += 4) gens.emplace_back(Le16(d, i), Les16(d, i + 2));
	std::vector<ZoneList> out;
	const size_t count = (hdr.end - hdr.start) / recordSize;
	for(size_t i = 0; i + 1 < count; ++i)
	{
		const size_t rec = hdr.start + i * recordSize;
		ZoneList list{CString(d, rec, 20), rec, {}};
		const size_t b0 = Le16(d, rec + bagField), b1 = Le16(d, rec + recordSize + bagField);
		Gens global;
		for(size_t bi = b0; bi < std::min<size_t>(b1, bags.size()); ++bi)
		{
			const size_t g0 = bags[bi], g1 = bi + 1 < bags.size() ? bags[bi + 1] : gens.size();
			Gens z;
			for(size_t g = g0; g < std::min(g1, gens.size()); ++g) z[gens[g].first] = gens[g].second;
			if(!z.count(linkGen))
			{
				if(bi == b0) global = z;
				continue;
			}
			Gens merged = global;
			for(const auto &[k, v] : z) merged[k] = v;
			list.zones.push_back(merged);
		}
		out.push_back(std::move(list));
	}
	return out;
}

std::pair<int, int> GenRange(const Gens &g, int gen)
{
	const auto it = g.find(gen);
	// Velocity 0-0 never plays: some editors write it for "unset". Key 0-0
	// is key 0 (as FluidSynth reads it).
	if(it == g.end() || (it->second == 0 && gen == GenVelRange)) return {0, 127};
	const unsigned v = static_cast<uint16_t>(it->second);
	return {static_cast<int>(v & 0xFF), static_cast<int>(v >> 8)};
}

RawZone ZoneFromGens(const Gens &g, std::pair<int, int> key, std::pair<int, int> vel)
{
	auto get = [&](int gen) {
		const auto it = g.find(gen);
		return it == g.end() ? GenDefault(gen) : it->second;
	};
	RawZone z;
	z.keyLo = key.first;
	z.keyHi = key.second;
	z.velLo = vel.first;
	z.velHi = vel.second;
	z.sample = static_cast<uint16_t>(g.at(GenSampleId));
	z.attenuation = get(GenAttenuation);
	z.pan = get(GenPan);
	z.modes = get(GenSampleModes) & 3;
	const int root = get(GenRootKey);
	z.rootKey = root >= 0 && root <= 127 ? root : -1;
	z.fine = get(GenFineTune);
	z.coarse = get(GenCoarseTune);
	z.scaleTuning = get(GenScaleTuning);
	z.attack = get(GenAttack);
	z.hold = get(GenHold);
	z.decay = get(GenDecay);
	z.sustain = get(GenSustain);
	z.release = get(GenRelease);
	z.startOff = get(GenStartOff) + 32768 * get(GenStartCoarse);
	z.endOff = get(GenEndOff) + 32768 * get(GenEndCoarse);
	z.loopStartOff = get(GenLoopStartOff) + 32768 * get(GenLoopStartCoarse);
	z.loopEndOff = get(GenLoopEndOff) + 32768 * get(GenLoopEndCoarse);
	return z;
}

struct Instrumentish
{
	std::string name;
	int bank, program;
	std::vector<RawZone> zones;
};

void ReadSf2(const std::string &d, std::vector<int16_t> &blob, std::vector<RawSample> &samples, std::vector<Instrumentish> &presets, std::vector<std::string> &warnings)
{
	std::map<std::string, Chunk> chunks;
	FlatChunks(d, 12, std::min<size_t>(d.size(), 8 + size_t(Le32(d, 4))), chunks);
	for(const char *c : {"inst", "ibag", "igen", "phdr", "pbag", "pgen", "shdr", "smpl"})
		if(!chunks.count(c)) throw std::runtime_error(std::string("The SoundFont has no '") + c + "' chunk.");
	const auto smpl = chunks["smpl"];
	blob.resize((smpl.end - smpl.start) / 2);
	if(!blob.empty()) std::memcpy(blob.data(), d.data() + smpl.start, blob.size() * 2);
	const auto shdr = chunks["shdr"];
	const size_t n = (shdr.end - shdr.start) / 46;
	for(size_t i = 0; i + 1 < n; ++i)
	{
		const size_t at = shdr.start + i * 46;
		RawSample s;
		s.name = CString(d, at, 20);
		s.start = Le32(d, at + 20);
		s.end = Le32(d, at + 24);
		s.loopStart = Le32(d, at + 28);
		s.loopEnd = Le32(d, at + 32);
		s.rate = Le32(d, at + 36);
		s.originalKey = uint8_t(d[at + 40]);
		s.correction = static_cast<int8_t>(d[at + 41]);
		s.link = Le16(d, at + 42);
		s.type = Le16(d, at + 44);
		samples.push_back(s);
	}
	// Keep only consistent stereo links: a left (4) and a right (2) sample
	// pointing at each other.
	for(size_t i = 0; i < samples.size(); ++i)
	{
		auto &s = samples[i];
		const bool ok = s.link >= 0 && size_t(s.link) < samples.size() && size_t(s.link) != i && samples[s.link].link == int(i)
			&& ((s.type & 0x7FFF) | (samples[s.link].type & 0x7FFF)) == 6;
		if(!ok) s.link = -2;
	}
	for(auto &s : samples) s.link = std::max(-1, s.link);
	const auto insts = ParseZoneLists(d, chunks["inst"], 22, 20, chunks["ibag"], chunks["igen"], GenSampleId);
	const auto pres = ParseZoneLists(d, chunks["phdr"], 38, 24, chunks["pbag"], chunks["pgen"], GenInstrument);
	for(const auto &p : pres)
	{
		Instrumentish out{p.name, Le16(d, p.record + 22), Le16(d, p.record + 20), {}};
		for(const auto &pz : p.zones)
		{
			const size_t inst = static_cast<uint16_t>(pz.at(GenInstrument));
			if(inst >= insts.size()) continue;
			const auto pk = GenRange(pz, GenKeyRange), pv = GenRange(pz, GenVelRange);
			for(const auto &iz : insts[inst].zones)
			{
				const auto ik = GenRange(iz, GenKeyRange), iv = GenRange(iz, GenVelRange);
				const std::pair<int, int> key{std::max(pk.first, ik.first), std::min(pk.second, ik.second)};
				const std::pair<int, int> vel{std::max(pv.first, iv.first), std::min(pv.second, iv.second)};
				if(key.first > key.second || vel.first > vel.second) continue;
				Gens g = iz;
				for(const auto &[gen, value] : pz)
					if(!NonAdditive(gen)) g[gen] = (g.count(gen) ? g[gen] : GenDefault(gen)) + value;
				out.zones.push_back(ZoneFromGens(g, key, vel));
			}
		}
		presets.push_back(std::move(out));
	}
	for(const auto &s : samples)
		if(s.type & 0x10)
		{
			Warn(warnings, "The SoundFont's samples are compressed (SF3/SF4), which the console outputs cannot read yet; those samples are skipped.");
			break;
		}
}

// DLS level 1/2, into the same structures (sf2vab's parse_dls).
struct Wsmp
{
	int unity = 60, fine = 0;
	double attenuation = 0;
	bool loop = false;
	uint32_t loopStart = 0, loopLength = 0, loopType = 0;
};
Wsmp ReadWsmp(const std::string &d, size_t p)
{
	Wsmp w;
	const uint32_t cb = Le32(d, p);
	w.unity = Le16(d, p + 4);
	w.fine = Les16(d, p + 6);
	w.attenuation = -Les32(d, p + 8) / 65536.0;
	if(Le32(d, p + 16))
	{
		w.loop = true;
		w.loopType = Le32(d, p + cb + 4);
		w.loopStart = Le32(d, p + cb + 8);
		w.loopLength = Le32(d, p + cb + 12);
	}
	return w;
}

using Connections = std::map<std::tuple<int, int, int>, double>;
void ReadArticulation(const std::string &d, const std::map<std::string, Chunk> &idx, Connections &conns)
{
	for(const char *lt : {"lart", "lar2"})
	{
		const auto it = idx.find(lt);
		if(it == idx.end()) continue;
		for(const auto &c : Children(d, it->second.start, it->second.end))
		{
			if(c.id != "art1" && c.id != "art2") continue;
			const size_t p = c.payload.start;
			const uint32_t cb = Le32(d, p), n = Le32(d, p + 4);
			for(uint32_t i = 0; i < n && p + cb + 12 * (i + 1) <= c.payload.end; ++i)
			{
				const size_t q = p + cb + 12 * i;
				conns[{Le16(d, q), Le16(d, q + 2), Le16(d, q + 4)}] = Les32(d, q + 8) / 65536.0;
			}
		}
	}
}

std::map<std::string, Chunk> Index(const std::string &d, Chunk c)
{
	std::map<std::string, Chunk> out;
	for(const auto &ch : Children(d, c.start, c.end)) out.emplace(ch.type.empty() ? ch.id : ch.type, ch.payload);
	return out;
}

std::string DlsName(const std::string &d, const std::map<std::string, Chunk> &idx, const std::string &fallback)
{
	const auto it = idx.find("INFO");
	if(it != idx.end())
	{
		const auto info = Index(d, it->second);
		const auto nam = info.find("INAM");
		if(nam != info.end())
		{
			const auto name = CString(d, nam->second.start, nam->second.end - nam->second.start);
			if(!name.empty()) return name;
		}
	}
	return fallback;
}

void ReadDls(const std::string &d, std::vector<int16_t> &blob, std::vector<RawSample> &samples, std::vector<Instrumentish> &presets, std::vector<std::string> &warnings)
{
	const auto top = Index(d, {12, d.size()});
	if(!top.count("wvpl") || !top.count("lins")) throw std::runtime_error("The DLS bank has no wave pool or instrument list.");
	std::vector<std::vector<int>> waveChannels;
	std::vector<std::pair<bool, Wsmp>> waveWsmp;
	std::map<size_t, int> waveAt;
	const size_t pool = top.at("wvpl").start;
	for(const auto &c : Children(d, top.at("wvpl").start, top.at("wvpl").end))
	{
		if(c.type != "wave") continue;
		const int wi = static_cast<int>(waveChannels.size());
		waveAt[c.chunkStart - pool] = wi;
		const auto idx = Index(d, c.payload);
		const auto name = DlsName(d, idx, "wave " + std::to_string(wi));
		waveWsmp.emplace_back(idx.count("wsmp") != 0, idx.count("wsmp") ? ReadWsmp(d, idx.at("wsmp").start) : Wsmp{});
		waveChannels.emplace_back();
		if(!idx.count("fmt ") || !idx.count("data"))
		{
			Warn(warnings, "DLS wave '" + name + "' has no fmt or data chunk; skipped.");
			continue;
		}
		const size_t fp = idx.at("fmt ").start;
		unsigned tag = Le16(d, fp);
		const unsigned channels = Le16(d, fp + 2), bits = Le16(d, fp + 14);
		const uint32_t rate = Le32(d, fp + 4);
		if(tag == 0xFFFE) tag = Le16(d, fp + 24);
		if(tag != 1 || (bits != 8 && bits != 16 && bits != 24 && bits != 32) || !channels)
		{
			Warn(warnings, "DLS wave '" + name + "' is not 8-32 bit PCM; skipped.");
			continue;
		}
		const auto data = idx.at("data");
		const size_t width = bits / 8, frames = (data.end - data.start) / (width * channels);
		for(unsigned ch = 0; ch < channels; ++ch)
		{
			RawSample s;
			s.name = channels == 1 ? name : name + " ch" + std::to_string(ch);
			s.start = static_cast<uint32_t>(blob.size());
			for(size_t f = 0; f < frames; ++f)
			{
				const size_t at = data.start + (f * channels + ch) * width;
				int v;
				if(bits == 8)
					v = (uint8_t(d[at]) - 128) << 8;
				else
					v = static_cast<int16_t>(uint8_t(d[at + width - 2]) | uint8_t(d[at + width - 1]) << 8);
				blob.push_back(static_cast<int16_t>(v));
			}
			s.end = static_cast<uint32_t>(blob.size());
			s.loopStart = s.loopEnd = s.start;
			s.rate = rate;
			waveChannels[wi].push_back(static_cast<int>(samples.size()));
			samples.push_back(s);
		}
		if(waveChannels[wi].size() == 2)
		{
			samples[waveChannels[wi][0]].link = waveChannels[wi][1];
			samples[waveChannels[wi][1]].link = waveChannels[wi][0];
		}
	}
	std::vector<uint32_t> cues;
	bool hasCues = false;
	if(top.count("ptbl"))
	{
		const size_t p = top.at("ptbl").start;
		const uint32_t cb = Le32(d, p), n = Le32(d, p + 4);
		for(uint32_t i = 0; i < n; ++i) cues.push_back(Le32(d, p + cb + 4 * i));
		hasCues = true;
	}
	for(const auto &c : Children(d, top.at("lins").start, top.at("lins").end))
	{
		if(c.type != "ins ") continue;
		const auto idx = Index(d, c.payload);
		if(!idx.count("insh")) continue;
		const uint32_t bankWord = Le32(d, idx.at("insh").start + 4), program = Le32(d, idx.at("insh").start + 8);
		const int msb = (bankWord >> 8) & 0x7F, lsb = bankWord & 0x7F;
		const int bank = (bankWord & 0x80000000u) ? 128 : (msb ? msb : lsb);
		Instrumentish ins{DlsName(d, idx, "bank " + std::to_string(bank) + " program " + std::to_string(program & 0x7F)), bank, static_cast<int>(program & 0x7F), {}};
		Connections instArt;
		ReadArticulation(d, idx, instArt);
		if(idx.count("lrgn"))
			for(const auto &r : Children(d, idx.at("lrgn").start, idx.at("lrgn").end))
			{
				if(r.type != "rgn " && r.type != "rgn2") continue;
				const auto ri = Index(d, r.payload);
				if(!ri.count("rgnh") || !ri.count("wlnk")) continue;
				const size_t rh = ri.at("rgnh").start;
				int klo = Le16(d, rh), khi = Le16(d, rh + 2), vlo = Le16(d, rh + 4), vhi = Le16(d, rh + 6);
				if(vlo == 0 && vhi == 0) vhi = 127;
				const size_t wl = ri.at("wlnk").start;
				const uint32_t mask = Le32(d, wl + 4), table = Le32(d, wl + 8);
				int wi = -1;
				if(hasCues)
				{
					if(table < cues.size() && waveAt.count(cues[table])) wi = waveAt[cues[table]];
				} else
					wi = static_cast<int>(table);
				if(wi < 0 || size_t(wi) >= waveChannels.size() || waveChannels[wi].empty())
				{
					Warn(warnings, "DLS instrument '" + ins.name + "' has a region with a missing wave; skipped.");
					continue;
				}
				int ch = 0;
				if(mask)
					while(!(mask & (1u << ch))) ++ch;
				const int sample = waveChannels[wi][std::min<size_t>(ch, waveChannels[wi].size() - 1)];
				const Wsmp ws = ri.count("wsmp") ? ReadWsmp(d, ri.at("wsmp").start) : waveWsmp[wi].second;
				Connections conns = instArt;
				{
					Connections own;
					ReadArticulation(d, ri, own);
					for(const auto &[k, v] : own) conns[k] = v;
				}
				const double key = (klo + std::min(khi, 127)) / 2.0, vel = 100;
				auto val = [&](int dst, double fallback = 0, int src = 0) {
					const auto it = conns.find({src, 0, dst});
					return it == conns.end() ? fallback : it->second;
				};
				auto tc = [&](int dst) {
					double v = val(dst, -12000);
					if(v <= -32768) return -12000.0;
					v += val(dst, 0, 3) * key / 128 + val(dst, 0, 2) * vel / 128;
					return std::max(-12000.0, v);
				};
				RawZone z;
				z.keyLo = std::min(klo, 127);
				z.keyHi = std::min(khi, 127);
				z.velLo = std::min(vlo, 127);
				z.velHi = std::min(vhi, 127);
				z.sample = sample;
				z.attenuation = std::max(0.0, ws.attenuation - val(0x0001));
				z.pan = std::clamp(val(0x0004), -500.0, 500.0);
				z.rootKey = std::min(ws.unity, 127);
				z.fine = static_cast<int>(std::lround(ws.fine + val(0x0003)));
				z.scaleTuning = static_cast<int>(std::lround(val(0x0003, 12800, 3) / 128));
				if(ws.loop)
				{
					z.modes = ws.loopType == 1 ? 3 : 1;
					z.loopStartOff = static_cast<int>(ws.loopStart);
					z.loopEndOff = static_cast<int>(ws.loopStart + ws.loopLength);
				}
				z.attack = tc(0x0206);
				z.decay = tc(0x0207);
				z.release = tc(0x0209);
				z.hold = tc(0x020C);
				z.sustain = 1000.0 - std::clamp(val(0x020A, 1000), 0.0, 1000.0);
				ins.zones.push_back(z);
			}
		presets.push_back(std::move(ins));
	}
}
}  // namespace

SoundBank ReadSoundBank(const std::string &d, std::vector<std::string> &warnings)
{
	if(d.size() < 12 || d.compare(0, 4, "RIFF")) throw std::runtime_error("The sound bank is not a SoundFont or DLS file.");
	std::vector<int16_t> blob;
	std::vector<RawSample> samples;
	std::vector<Instrumentish> presets;
	SoundBank bank;
	if(!d.compare(8, 4, "DLS "))
	{
		bank.dls = true;
		ReadDls(d, blob, samples, presets, warnings);
	} else if(!d.compare(8, 4, "sfbk"))
		ReadSf2(d, blob, samples, presets, warnings);
	else
		throw std::runtime_error("The sound bank is not a SoundFont or DLS file.");

	// Cut each zone's sample (sf2vab's convert_sample), shared between zones
	// that play the same part of it.
	std::map<std::tuple<int, int, int, int, int, bool>, int> cut;
	const uint32_t total = static_cast<uint32_t>(blob.size());
	for(const auto &p : presets)
	{
		BankInstrument ins;
		ins.name = p.name;
		ins.bank = p.bank;
		ins.program = p.program;
		for(const auto &z : p.zones)
		{
			if(z.sample < 0 || size_t(z.sample) >= samples.size()) continue;
			const auto &s = samples[z.sample];
			if(s.type & 0x8000)
			{
				Warn(warnings, "Sample '" + s.name + "' is a ROM sample; skipped.");
				continue;
			}
			if(s.type & 0x10) continue;  // compressed (SF3)
			const bool loopMode = z.modes == 1 || z.modes == 3;
			const auto key = std::make_tuple(z.sample, z.startOff, z.endOff, z.loopStartOff, z.loopEndOff, loopMode);
			auto found = cut.find(key);
			if(found == cut.end())
			{
				int index = -1;
				const int64_t start = std::clamp<int64_t>(int64_t(s.start) + z.startOff, 0, total);
				const int64_t end = std::clamp<int64_t>(int64_t(s.end) + z.endOff, start, total);
				const int64_t ls = int64_t(s.loopStart) + z.loopStartOff, le = int64_t(s.loopEnd) + z.loopEndOff;
				if(end - start >= 2)
				{
					BankSample out;
					out.name = s.name;
					out.rate = s.rate ? s.rate : 44100;
					out.source = z.sample;
					out.partner = s.link;
					bool looped = loopMode;
					if(looped && !(start <= ls && ls < le && le <= end && le - ls >= 2))
					{
						Warn(warnings, "Sample '" + s.name + "' has a bad loop; it plays as a one-shot.");
						looped = false;
					}
					if(looped)
					{
						out.pcm.assign(blob.begin() + start, blob.begin() + le);
						out.looped = true;
						out.loopStart = static_cast<uint32_t>(ls - start);
						out.loopEnd = static_cast<uint32_t>(le - start);
					} else
					{
						out.pcm.assign(blob.begin() + start, blob.begin() + end);
						// About 4 ms linear fade at the end of a one-shot.
						const size_t fade = std::min(out.pcm.size() / 4, std::max<size_t>(8, static_cast<size_t>(out.rate) * 4 / 1000));
						for(size_t i = 0; i < fade; ++i)
						{
							auto &v = out.pcm[out.pcm.size() - fade + i];
							v = static_cast<int16_t>(v * double(fade - 1 - i) / fade);
						}
						out.loopEnd = static_cast<uint32_t>(out.pcm.size());
					}
					index = static_cast<int>(bank.samples.size());
					bank.samples.push_back(std::move(out));
				} else
					Warn(warnings, "Sample '" + s.name + "' is empty or outside the sample data; skipped.");
				found = cut.emplace(key, index).first;
			}
			if(found->second < 0) continue;
			BankZone bz;
			bz.keyLo = z.keyLo;
			bz.keyHi = z.keyHi;
			bz.velLo = z.velLo;
			bz.velHi = z.velHi;
			bz.sample = found->second;
			int root = z.rootKey >= 0 ? z.rootKey : s.originalKey;
			if(root > 127) root = 60;
			bz.root = root - (z.coarse * 100 + z.fine + s.correction) / 100.0;
			bz.scaleTuning = z.scaleTuning;
			bz.attenuation = z.attenuation;
			bz.pan = z.pan;
			bz.attack = z.attack;
			bz.hold = z.hold;
			bz.decay = z.decay;
			bz.sustain = z.sustain;
			bz.release = z.release;
			ins.zones.push_back(bz);
		}
		bank.instruments.push_back(std::move(ins));
	}
	return bank;
}

const BankZone *ZoneFor(const BankInstrument &ins, int key)
{
	const BankZone *best = nullptr;
	for(int pass = 0; pass < 2 && !best; ++pass)
		for(const auto &z : ins.zones)
			if(z.keyLo <= key && key <= z.keyHi && (pass || (z.velLo <= 100 && 100 <= z.velHi)))
				if(!best || z.attenuation < best->attenuation) best = &z;
	return best;
}

const BankInstrument *FindInstrument(const SoundBank &bank, int msb, int program, bool drum, std::vector<std::string> &warnings)
{
	std::map<std::pair<int, int>, const BankInstrument *> by;
	for(const auto &ins : bank.instruments)
		if((ins.bank >= 128) == drum && ins.program <= 127) by.emplace(std::make_pair(ins.bank, ins.program), &ins);
	if(by.empty())
	{
		Warn(warnings, std::string("The sound bank has no ") + (drum ? "drum kit" : "melodic instrument") + "; those notes play nothing.");
		return nullptr;
	}
	const std::pair<int, int> want{drum ? 128 : msb, program};
	if(by.count(want)) return by[want];
	if(!drum && by.count({0, program})) return by[{0, program}];
	const BankInstrument *first = nullptr;
	for(const auto &[k, v] : by)
		if(k.second == program)
		{
			first = v;
			break;
		}
	if(!first && drum && by.count({128, 0})) first = by[{128, 0}];
	if(!first)
	{
		// As FluidSynth and the MIDI import: a program the bank lacks plays nothing.
		Warn(warnings, std::string(drum ? "Drum kit " + std::to_string(program) : "Bank " + std::to_string(msb) + " program " + std::to_string(program))
			+ " is not in the sound bank; its notes play nothing.");
		return nullptr;
	}
	Warn(warnings, std::string(drum ? "Drum kit " + std::to_string(program) : "Bank " + std::to_string(msb) + " program " + std::to_string(program))
		+ " is not in the sound bank; '" + first->name + "' (bank " + std::to_string(first->bank) + " program " + std::to_string(first->program) + ") plays it.");
	return first;
}

// ---------------------------------------------------------------- resampling

namespace
{
constexpr int Phases = 512, Zeros = 8;
struct Kernel
{
	int m = 1;
	std::vector<std::vector<double>> rows;
};
const Kernel &KernelFor(double ratio)
{
	static std::map<int, Kernel> cache;
	const int key = static_cast<int>(std::lround(std::min(ratio, 1.0) * 4096));
	auto it = cache.find(key);
	if(it != cache.end()) return it->second;
	Kernel k;
	const double fc = 0.5 * (key / 4096.0) * 0.92, half = Zeros / (2.0 * fc);
	k.m = static_cast<int>(std::ceil(half));
	for(int p = 0; p <= Phases; ++p)
	{
		const double frac = double(p) / Phases;
		std::vector<double> row;
		double sum = 0;
		for(int dd = -k.m + 1; dd <= k.m; ++dd)
		{
			const double t = frac - dd;
			double w = 0;
			if(std::abs(t) < half)
			{
				const double s = t == 0 ? 2.0 * fc : std::sin(2.0 * pi * fc * t) / (pi * t);
				const double u = t / half;
				w = s * (0.42 + 0.5 * std::cos(pi * u) + 0.08 * std::cos(2.0 * pi * u));
			}
			row.push_back(w);
			sum += w;
		}
		for(auto &w : row) w /= sum;
		k.rows.push_back(std::move(row));
	}
	return cache.emplace(key, std::move(k)).first->second;
}

// Samples at positions x0 + k * step; input i is src[offset + i].
std::vector<int16_t> Run(const std::vector<int> &src, int offset, double x0, double step, size_t count, const Kernel &k)
{
	std::vector<int16_t> out(count);
	for(size_t n = 0; n < count; ++n)
	{
		const double x = x0 + n * step;
		const double j = std::floor(x);
		const int b = static_cast<int>(j) + offset - k.m + 1;
		const auto &row = k.rows[static_cast<int>((x - j) * Phases + 0.5)];
		double v = 0;
		for(int i = 0; i < 2 * k.m; ++i)
		{
			const int at = b + i;
			if(at >= 0 && size_t(at) < src.size()) v += src[at] * row[i];
		}
		out[n] = static_cast<int16_t>(std::clamp<long>(std::lround(v), -32768, 32767));
	}
	return out;
}
}  // namespace

std::vector<int16_t> ResampleOneShot(const std::vector<int16_t> &pcm, size_t length, size_t outLength)
{
	if(!outLength || !length) return {};
	const double step = double(length) / outLength;
	const auto &k = KernelFor(1.0 / step);
	const int pad = k.m + static_cast<int>(std::ceil(step)) + 2;
	std::vector<int> src(pad, 0);
	src.insert(src.end(), pcm.begin(), pcm.begin() + std::min(length, pcm.size()));
	src.resize(src.size() + pad, 0);
	return Run(src, pad, 0.0, step, outLength, k);
}

std::pair<std::vector<int16_t>, std::vector<int16_t>> ResampleLooped(const std::vector<int16_t> &pcm, size_t loopStart, size_t loopEnd, size_t attackOut, size_t loopOut)
{
	const size_t length = loopEnd - loopStart;
	if(!loopOut || !length) return {};
	const double step = double(length) / loopOut;
	const auto &k = KernelFor(1.0 / step);
	const int pad = k.m + static_cast<int>(std::ceil(step)) + 2;
	std::vector<int> src(pad, 0);
	src.insert(src.end(), pcm.begin(), pcm.begin() + loopEnd);
	for(int i = 0; i < pad; ++i) src.push_back(pcm[loopStart + i % length]);
	auto attack = Run(src, pad, double(loopStart) - attackOut * step, step, attackOut, k);
	std::vector<int> ext;
	for(size_t i = 0; i < length + 2 * pad; ++i) ext.push_back(pcm[loopStart + ((i + length * (pad / length + 1) - pad) % length)]);
	auto body = Run(ext, pad, 0.0, step, loopOut, k);
	return {std::move(attack), std::move(body)};
}
}  // namespace conv
