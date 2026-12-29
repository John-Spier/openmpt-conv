// GBA MP2k (Nintendo's m4a / "Sappy") song, voicegroup and samples from MIDI
// plus an SF2/DLS bank, as one GNU assembler file: the song header (symbol
// named after the file), a track a MIDI channel (16 at most), the voicegroup
// (<name>_grp: a voice a song program, key splits, drum kits as rhythm
// voices) and 8-bit DirectSound waves. Plain .byte/.word data, so it builds
// with any arm-none-eabi as and drops into the decompilation projects (link
// the header symbol into the song table). Behaviour measured with FF6A's
// engine through the GSF core (bin/m4aexp.py): velocity and VOL are linear
// amplitudes, PAN a linear crossfade (centre -6 dB a side), BENDR in
// semitones, the envelope steps once a frame (attack adds, decay and release
// multiply by n / 256), a wave's frequency field is its rate * 1024 at key 60,
// and the sequencer ticks TEMPO * 2 / 150 times a frame.
#include "seq_model.h"
#include "seq_out.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>

namespace conv
{
namespace
{
constexpr double FrameRate = 16777216.0 / 280896.0;  // GBA frames a second (59.7275 Hz)
constexpr int MaxTracks = 16, MaxVoices = 128;
// Lengths of the waits (W00-W96, 0x80-0xB0) and notes (N01-N96, 0xD0-0xFF).
constexpr int Lengths[49] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 28, 30, 32, 36, 40, 42, 44, 48, 52, 54,
	56, 60, 64, 66, 68, 72, 76, 78, 80, 84, 88, 90, 92, 96};
enum Command
{
	OpFine = 0xB1,
	OpGoto = 0xB2,
	OpTempo = 0xBB,
	OpKeysh = 0xBC,
	OpVoice = 0xBD,
	OpVol = 0xBE,
	OpPan = 0xBF,
	OpBend = 0xC0,
	OpBendr = 0xC1,
	OpEot = 0xCE,
	OpTie = 0xCF,
};

// MIDI's squared levels (General MIDI synths, OpenMPT's import) as the
// engine's linear ones.
int LinearLevel(double gain) { return std::clamp(static_cast<int>(std::lround(127.0 * gain)), 0, 127); }
double MidiGain(int v) { return std::pow(std::clamp(v, 0, 127) / 127.0, 2.0); }
// General MIDI's constant-power pan as the engine's linear crossfade with
// the same left/right balance.
int EnginePan(int p)
{
	const double theta = std::clamp(p, 0, 127) / 127.0 * 1.5707963267948966;
	const double l = std::cos(theta), r = std::sin(theta);
	return std::clamp(static_cast<int>(std::lround(127.0 * r / (l + r))), 0, 127);
}

// The assembler text: bytes and words with comments, labels. The same data
// is kept as binary (Bin), words naming labels as references, for the .m4b
// voicegroup of a PSM sequence.
class Asm
{
public:
	std::ostringstream out;
	std::string bin;
	std::map<std::string, size_t> labels;
	std::vector<std::pair<size_t, std::string>> refs;
	void Label(const std::string &name) { Flush(), out << name << ":\n", labels[name] = bin.size(); }
	void Comment(const std::string &text) { Flush(), out << "@ " << text << "\n"; }
	void Raw(const std::string &line)
	{
		Flush(), out << line << "\n";
		if(line == "\t.align\t2")
			while(bin.size() % 4) bin.push_back('\0');
		else if(line.rfind("\t.byte\t", 0) == 0)
		{
			std::istringstream values(line.substr(7, line.find('@') == std::string::npos ? std::string::npos : line.find('@') - 7));
			for(std::string v; std::getline(values, v, ',');) bin.push_back(static_cast<char>(std::stoi(v)));
		}
	}
	void Byte(int v, const std::string &what = "")
	{
		if(!what.empty() || pending.size() >= 16) Flush();
		pending.push_back(v & 0xFF);
		bin.push_back(static_cast<char>(v));
		if(!what.empty())
		{
			pendingComment = what;
			Flush();
		}
	}
	void Bytes(std::initializer_list<int> v, const std::string &what)
	{
		Flush();
		for(int b : v) pending.push_back(b & 0xFF), bin.push_back(static_cast<char>(b));
		pendingComment = what;
		Flush();
	}
	void Word(const std::string &value, const std::string &what = "")
	{
		Flush();
		out << "\t.word\t" << value;
		if(!what.empty()) out << "\t@ " << what;
		out << "\n";
		uint32_t number = 0;
		if(std::isdigit(static_cast<unsigned char>(value[0])))
			number = static_cast<uint32_t>(std::stoul(value, nullptr, 0));
		else
			refs.emplace_back(bin.size(), value);
		for(int i = 0; i < 4; ++i) bin.push_back(static_cast<char>(number >> (8 * i)));
	}
	void Flush()
	{
		if(pending.empty()) return;
		out << "\t.byte\t";
		for(size_t i = 0; i < pending.size(); ++i) out << (i ? ", " : "") << int(pending[i]);
		if(!pendingComment.empty()) out << "\t@ " << pendingComment;
		out << "\n";
		pending.clear();
		pendingComment.clear();
	}

private:
	std::vector<uint8_t> pending;
	std::string pendingComment;
};

std::string NoteName(int key)
{
	static const char *names[] = {"Cn", "Cs", "Dn", "Ds", "En", "Fn", "Fs", "Gn", "Gs", "An", "As", "Bn"};
	const int octave = key / 12 - 2;
	return std::string(names[key % 12]) + (octave < 0 ? "M" + std::to_string(-octave) : std::to_string(octave));
}

// A track's bytes.
struct TrackWriter
{
	Asm &a;
	uint32_t now = 0;
	void Wait(uint32_t tick)
	{
		uint32_t n = tick > now ? tick - now : 0;
		now = std::max(now, tick);
		while(n)
		{
			int k = 48;
			while(Lengths[k] > static_cast<int>(n)) --k;
			a.Byte(0x80 + k, "W" + std::string(Lengths[k] < 10 ? "0" : "") + std::to_string(Lengths[k]));
			n -= Lengths[k];
		}
	}
	// A note of up to 99 ticks: N01-N96 and 0-3 extra gate ticks.
	void Note(int key, int velocity, uint32_t length)
	{
		int k = 48;
		while(Lengths[k] > static_cast<int>(length)) --k;
		const int extra = static_cast<int>(length) - Lengths[k];
		std::string what = "N" + std::string(Lengths[k] < 10 ? "0" : "") + std::to_string(Lengths[k]) + ", " + NoteName(key) + ", v" + std::to_string(velocity);
		if(extra)
			a.Bytes({0xCF + k, key, velocity, extra}, what + ", gtp" + std::to_string(extra));
		else
			a.Bytes({0xCF + k, key, velocity}, what);
	}
};

struct Wave
{
	const BankSample *sample;
	double root;  // key at which it plays at its own pitch (the frequency field holds it)
	double gain;  // the zone's attenuation (a voice has no volume)
	std::string label;
};
}  // namespace

std::vector<Output> WriteMp2k(const std::string &midiData, const std::string &bankData, const std::filesystem::path &output, const SeqOptions &options)
{
	(void)options;
	std::vector<std::string> warnings;
	const auto midi = ReadMidi(midiData, warnings);
	const auto bank = ReadSoundBank(bankData, warnings);
	const auto song = TrackSong(midi, MaxTracks, warnings);
	const double attenScale = bank.dls ? 1.0 : 0.4;
	std::string sym = output.stem().string();
	for(auto &c : sym)
		if(!std::isalnum(static_cast<unsigned char>(c))) c = '_';
	if(sym.empty() || std::isdigit(static_cast<unsigned char>(sym[0]))) sym = "song_" + sym;

	// Tempo: TEMPO n ticks n * 2 / 150 times a frame. A whole multiple of 24
	// ticks a quarter note keeps the tick rate at the frame rate or above, so
	// notes land on frames; positions come from real time at the written tempo.
	uint32_t slowest = song.tempo, fastest = song.tempo;
	for(const auto &e : song.tracks.front())
		if(e.kind == TrackEvent::Tempo) slowest = std::max(slowest, e.value), fastest = std::min(fastest, e.value);
	// BPM / 60 * 24 * k ticks a second = TEMPO * 2 / 150 * frames a second.
	auto tempoValue = [&](uint32_t us, int k) { return 60e6 / us * k * 30.0 / FrameRate; };
	int factor = 1;
	while(factor < 8 && tempoValue(slowest, factor) * 2 / 150 < 1.0 && tempoValue(fastest, factor + 1) <= 255) ++factor;
	auto written = [&](uint32_t us) { return std::clamp(static_cast<int>(std::lround(tempoValue(us, factor))), 1, 255); };
	std::vector<std::pair<uint64_t, uint32_t>> tempos{{0, song.tempo}};
	for(const auto &e : song.tracks.front())
		if(e.kind == TrackEvent::Tempo && e.tick > 0) tempos.emplace_back(e.tick, e.value);
	std::vector<double> segmentStart{0};
	auto ticksIn = [&](uint64_t from, uint64_t to, uint32_t us) { return double(to - from) / song.division * us / 1e6 * written(us) * 2.0 / 150.0 * FrameRate; };
	for(size_t i = 1; i < tempos.size(); ++i) segmentStart.push_back(segmentStart.back() + ticksIn(tempos[i - 1].first, tempos[i].first, tempos[i - 1].second));
	auto at = [&](uint64_t tick) {
		size_t i = std::upper_bound(tempos.begin(), tempos.end(), tick, [](uint64_t v, const auto &p) { return v < p.first; }) - tempos.begin() - 1;
		return static_cast<uint32_t>(std::llround(segmentStart[i] + ticksIn(tempos[i].first, tick, tempos[i].second)));
	};
	const bool loop = song.loopStart >= 0 && song.loopEnd > song.loopStart && at(song.loopEnd) > at(song.loopStart);
	const uint32_t loopTick = loop ? at(song.loopStart) : 0, loopEnd = loop ? at(song.loopEnd) : 0;

	// Voices and their waves.
	std::vector<Wave> waves;
	std::map<std::tuple<const BankSample *, long, long>, size_t> waveOf;
	auto waveFor = [&](const BankZone &z, double root) {
		const double gain = std::pow(10.0, -std::max(0.0, z.attenuation * attenScale) / 200.0);
		const auto key = std::make_tuple(&bank.samples[z.sample], std::lround(root * 1000), std::lround(gain * 1e4));
		auto [it, added] = waveOf.try_emplace(key, waves.size());
		if(added) waves.push_back({&bank.samples[z.sample], root, gain, sym + "_w" + std::to_string(waves.size())});
		return waves[it->second].label;
	};
	auto envelope = [](const BankZone &z) {
		auto fall = [](double timecents) {
			const double s = timecents <= -12000 ? 0.0 : TimecentsToMs(timecents) / 1000.0;
			if(s <= 0) return 0;
			return std::clamp(static_cast<int>(std::lround(256.0 * std::pow(10.0, -100.0 / (20.0 * FrameRate * s)))), 0, 255);
		};
		const double attack = z.attack <= -12000 ? 0.0 : TimecentsToMs(z.attack) / 1000.0;
		const int a = attack <= 0 ? 255 : std::clamp(static_cast<int>(std::lround(255.0 / (attack * FrameRate))), 1, 255);
		const int s = std::clamp(static_cast<int>(std::lround(255.0 * std::pow(10.0, -std::clamp(z.sustain, 0.0, 1440.0) / 200.0))), 0, 255);
		return std::array<int, 4>{a, fall(z.decay), s, fall(z.release)};
	};
	Asm voices;  // the voicegroup and its key split tables and sub-voicegroups
	Asm extra;
	auto directSound = [&](Asm &a, int key, const BankZone &z, double root, int pan, const std::string &what) {
		const auto env = envelope(z);
		a.Bytes({0x00, key, 0, pan >= 0 ? 0x80 | pan : 0}, "DirectSound: " + what);
		a.Word(waveFor(z, root));
		a.Bytes({env[0], env[1], env[2], env[3]}, "attack, decay, sustain, release");
	};
	// A voice or key that plays nothing: a one-point silent wave.
	auto silent = [&](Asm &a, const std::string &what) {
		a.Bytes({0x00, 60, 0, 0}, what + ": nothing to play");
		a.Word(sym + "_silence");
		a.Bytes({255, 0, 0, 0}, "attack, decay, sustain, release");
	};
	const size_t voiceCount = std::min<size_t>(song.programs.size(), MaxVoices);
	if(song.programs.size() > MaxVoices) Warn(warnings, "MP2k: the song plays more than 128 instruments; the rest are silent.");
	int splitTables = 0;
	for(size_t p = 0; p < voiceCount; ++p)
	{
		const auto &prog = song.programs[p];
		const BankInstrument *ins = FindInstrument(bank, prog.drum ? 128 : prog.bank, prog.program, prog.drum, warnings);
		std::vector<std::pair<int, const BankZone *>> keys;
		if(ins)
			for(int k : prog.notes)
				if(const BankZone *z = ZoneFor(*ins, k); z && z->sample >= 0) keys.emplace_back(k, z);
		const std::string name = ins ? ins->name : "silent";
		if(keys.empty())
		{
			silent(voices, "voice " + std::to_string(p) + " (" + name + ")");
			continue;
		}
		if(prog.drum)
		{
			// Rhythm voice: a sub-voice a key; the sub-voice's key is the pitch played.
			const std::string sub = sym + "_kit" + std::to_string(p);
			voices.Bytes({0x80, 0, 0, 0}, "voice " + std::to_string(p) + ": drum kit (" + name + ")");
			voices.Word(sub);
			voices.Word("0");
			extra.Raw("\t.align\t2");
			extra.Label(sub);
			for(int k = 0; k < 128; ++k)
			{
				const auto it = std::find_if(keys.begin(), keys.end(), [k](const auto &e) { return e.first == k; });
				if(it == keys.end())
				{
					silent(extra, "key " + std::to_string(k));
					continue;
				}
				const BankZone &z = *it->second;
				// The wave keeps the zone's own root; the key makes up the rest.
				const double want = RootAt(z, k);
				const int key = std::clamp(static_cast<int>(std::lround(k - want + z.root)), 0, 127);
				directSound(extra, key, z, z.root, std::clamp(static_cast<int>(std::lround(64 + z.pan * 64 / 500.0)), 0, 127), "key " + NoteName(k));
			}
			continue;
		}
		// Melodic: runs of keys with the same zone; one run is a plain voice.
		std::vector<std::pair<int, const BankZone *>> runs;
		for(const auto &[k, z] : keys)
			if(runs.empty() || runs.back().second != z) runs.emplace_back(k, z);
		if(runs.size() == 1)
		{
			directSound(voices, 60, *runs[0].second, RootAt(*runs[0].second, (keys.front().first + keys.back().first) / 2.0), -1, "voice " + std::to_string(p) + " (" + name + ")");
			continue;
		}
		const std::string sub = sym + "_split" + std::to_string(splitTables), table = sym + "_keys" + std::to_string(splitTables);
		++splitTables;
		voices.Bytes({0x40, 0, 0, 0}, "voice " + std::to_string(p) + ": key split (" + name + ")");
		voices.Word(sub);
		voices.Word(table);
		extra.Raw("\t.align\t2");
		extra.Label(sub);
		for(size_t r = 0; r < runs.size(); ++r)
		{
			const int lo = runs[r].first, hi = r + 1 < runs.size() ? runs[r + 1].first - 1 : keys.back().first;
			directSound(extra, 60, *runs[r].second, RootAt(*runs[r].second, (lo + hi) / 2.0), -1, NoteName(lo) + "-" + NoteName(hi));
		}
		extra.Label(table);
		for(int k = 0; k < 128; k += 16)
		{
			std::vector<int> row;
			for(int j = k; j < k + 16; ++j)
			{
				size_t r = 0;
				while(r + 1 < runs.size() && runs[r + 1].first <= j) ++r;
				row.push_back(static_cast<int>(r));
			}
			extra.Flush();
			extra.Raw([&] {
				std::string s = "\t.byte\t";
				for(size_t i = 0; i < row.size(); ++i) s += (i ? ", " : "") + std::to_string(row[i]);
				return s + "\t@ keys " + std::to_string(k) + "-" + std::to_string(k + 15);
			}());
		}
	}
	if(waves.empty()) throw std::runtime_error("Nothing in the song can be played with its sound bank.");
	// 128 voices, as games have them: readers (VGMTrans) take a voicegroup
	// without a neighbour to be that long.
	for(size_t p = voiceCount; p < MaxVoices; ++p) silent(voices, "voice " + std::to_string(p));

	// Tracks.
	Asm tracks;
	const size_t trackCount = song.tracks.size();
	int ties = 0;
	for(size_t t = 0; t < trackCount; ++t)
	{
		tracks.Raw("");
		tracks.Comment("Track " + std::to_string(t + 1));
		tracks.Raw("\t.align\t2");
		tracks.Label(sym + "_" + std::to_string(t + 1));
		TrackWriter w{tracks};
		int program = -1, volume = 100, expression = 127, pan = 64, bend = 64, bendRange = 2;
		uint32_t tempo = song.tempo;
		auto vol = [&] { return LinearLevel(MidiGain(volume) * MidiGain(expression)); };
		tracks.Bytes({OpKeysh, 0}, "KEYSH");
		if(t == 0) tracks.Bytes({OpTempo, written(tempo)}, "TEMPO");
		tracks.Bytes({OpVol, vol()}, "VOL");
		bool labelled = false;
		std::vector<std::pair<uint32_t, int>> openTies;  // (end, key) of notes longer than 99 ticks
		auto closeTies = [&](uint32_t upto) {
			std::sort(openTies.begin(), openTies.end());
			while(!openTies.empty() && openTies.front().first <= upto)
			{
				w.Wait(openTies.front().first);
				tracks.Bytes({OpEot, openTies.front().second}, "EOT, " + NoteName(openTies.front().second));
				openTies.erase(openTies.begin());
			}
		};
		auto restTo = [&](uint32_t tick) {
			closeTies(tick);
			if(loop && !labelled && tick >= loopTick)
			{
				closeTies(loopTick);
				w.Wait(loopTick);
				tracks.Label(sym + "_" + std::to_string(t + 1) + "_loop");
				labelled = true;
				// Each pass starts as the first: the state again.
				if(program >= 0) tracks.Bytes({OpVoice, program}, "VOICE");
				tracks.Bytes({OpVol, vol()}, "VOL");
				tracks.Bytes({OpPan, EnginePan(pan)}, "PAN");
				tracks.Bytes({OpBendr, bendRange}, "BENDR");
				tracks.Bytes({OpBend, bend}, "BEND");
				if(t == 0) tracks.Bytes({OpTempo, written(tempo)}, "TEMPO");
			}
			w.Wait(tick);
		};
		for(const auto &e : song.tracks[t])
		{
			const uint32_t tick = at(e.tick);
			if(loop && tick >= loopEnd) break;
			restTo(tick);
			switch(e.kind)
			{
			case TrackEvent::Note:
			{
				if(e.a < 0 || e.a > 127) break;
				uint32_t stop = at(uint64_t(e.tick) + e.length);
				if(loop) stop = std::min(stop, loopEnd);
				const uint32_t length = std::max<uint32_t>(1, stop > tick ? stop - tick : 1);
				const int velocity = std::max(1, LinearLevel(MidiGain(e.b)));
				if(length <= 99)
					w.Note(e.a, velocity, length);
				else
				{
					tracks.Bytes({OpTie, e.a, velocity}, "TIE, " + NoteName(e.a) + ", v" + std::to_string(velocity));
					openTies.emplace_back(tick + length, e.a);
					++ties;
				}
				break;
			}
			case TrackEvent::Program:
				if(e.a < MaxVoices) tracks.Bytes({OpVoice, program = e.a}, "VOICE");
				break;
			case TrackEvent::Volume:
			case TrackEvent::Expression:
				(e.kind == TrackEvent::Volume ? volume : expression) = std::clamp(e.a, 0, 127);
				tracks.Bytes({OpVol, vol()}, "VOL");
				break;
			case TrackEvent::Pan:
				pan = std::clamp(e.a, 0, 127);
				tracks.Bytes({OpPan, EnginePan(pan)}, "PAN");
				break;
			case TrackEvent::Bend:
				bend = std::clamp(64 + static_cast<int>(std::lround(e.a / 128.0)), 0, 127);
				tracks.Bytes({OpBend, bend}, "BEND");
				break;
			case TrackEvent::BendRange:
				bendRange = std::clamp(e.a, 0, 127);
				tracks.Bytes({OpBendr, bendRange}, "BENDR");
				break;
			case TrackEvent::Tempo:
				tempo = e.value;
				tracks.Bytes({OpTempo, written(tempo)}, "TEMPO");
				break;
			}
		}
		if(loop)
		{
			restTo(loopEnd);
			closeTies(loopEnd);
			tracks.Byte(OpGoto, "GOTO");
			tracks.Word(sym + "_" + std::to_string(t + 1) + "_loop");
		} else
		{
			uint32_t end = at(song.endTick);
			for(const auto &[stop, key] : openTies) end = std::max(end, stop);
			restTo(end);
			closeTies(end);
		}
		tracks.Byte(OpFine, "FINE");
	}

	// Waves: header (type 0, loop flag 0x4000, frequency at key 60 * 1024, loop
	// start, length), 8-bit signed points and one more (the loop start, or 0).
	Asm data;
	size_t waveBytes = 0;
	for(const auto &w : waves)
	{
		const auto &s = *w.sample;
		const double gain = w.gain;
		const bool looped = s.looped && s.loopEnd > s.loopStart + 1;
		const size_t length = looped ? s.loopEnd : s.pcm.size();
		const double freq = s.rate * 1024.0 * std::pow(2.0, (60.0 - w.root) / 12.0);
		data.Raw("\t.align\t2");
		data.Label(w.label);
		data.Comment("'" + s.name + "', " + std::to_string(static_cast<int>(s.rate)) + " Hz" + (looped ? ", looped" : ""));
		data.Word(looped ? "0x40000000" : "0", "type 0, loop flag");
		data.Word(std::to_string(static_cast<uint32_t>(std::min(4294967295.0, std::max(1.0, std::round(freq))))), "frequency at key 60 * 1024");
		data.Word(std::to_string(looped ? s.loopStart : 0), "loop start");
		data.Word(std::to_string(length), "length");
		std::vector<int> points;
		for(size_t i = 0; i < length; ++i) points.push_back(std::clamp(static_cast<int>(std::lround(s.pcm[i] * gain / 256.0)), -128, 127));
		points.push_back(looped ? points[s.loopStart] : 0);
		for(size_t i = 0; i < points.size(); i += 32)
		{
			std::string line = "\t.byte\t";
			for(size_t j = i; j < std::min(points.size(), i + 32); ++j) line += (j > i ? "," : "") + std::to_string(points[j] & 0xFF);
			data.Raw(line);
		}
		waveBytes += 16 + points.size();
	}

	Asm file;
	file.Comment("MP2k song from openmpt-conv: " + output.filename().string());
	file.Comment("TEMPO is written at " + std::to_string(factor) + " x 24 ticks a quarter note; GBA frames at 59.73 Hz.");
	file.Raw("\t.section .rodata");
	file.Raw("\t.global\t" + sym);
	file.Raw("\t.global\t" + sym + "_grp");
	std::string text = file.out.str() + tracks.out.str();
	Asm tail;
	tail.Raw("");
	tail.Comment("Song header: tracks, blocks, priority, reverb, voicegroup, tracks");
	tail.Raw("\t.align\t2");
	tail.Label(sym);
	tail.Bytes({static_cast<int>(trackCount), 0, 0, 0}, "");
	tail.Word(sym + "_grp");
	for(size_t t = 0; t < trackCount; ++t) tail.Word(sym + "_" + std::to_string(t + 1));
	tail.Raw("");
	tail.Comment("Voicegroup: 12 bytes a voice");
	tail.Raw("\t.align\t2");
	tail.Label(sym + "_grp");
	voices.Flush();
	extra.Flush();
	data.Flush();
	tail.Flush();
	text += tail.out.str() + voices.out.str() + extra.out.str();
	Asm empty;
	empty.Raw("\t.align\t2");
	empty.Label(sym + "_silence");
	empty.Word("0", "type 0, no loop");
	empty.Word("11289600", "frequency at key 60 * 1024 (11025 Hz)");
	empty.Word("0", "loop start");
	empty.Word("1", "length");
	empty.Bytes({0, 0}, "");
	text += empty.out.str() + data.out.str() + "\t.end\n";

	if(options.psmBank)
	{
		// The voicegroup alone as one binary file (specs/psm.md): a header,
		// the 128 voices, their tables and the waves, every pointer an offset
		// from the file's start.
		std::string m4b = "M4AB";
		const std::vector<const Asm *> parts{&voices, &extra, &empty, &data};
		std::map<std::string, size_t> at;
		std::vector<size_t> base;
		size_t size = 16;
		for(const auto *part : parts)
		{
			base.push_back(size);
			for(const auto &[name, offset] : part->labels) at[name] = size + offset;
			size = (size + part->bin.size() + 3) & ~size_t(3);
		}
		auto put32 = [](std::string &s, uint32_t v) {
			for(int i = 0; i < 4; ++i) s.push_back(static_cast<char>(v >> (8 * i)));
		};
		m4b += std::string("\x01\x00\x80\x00", 4);
		put32(m4b, 16);
		put32(m4b, static_cast<uint32_t>(base[2]));
		for(size_t i = 0; i < parts.size(); ++i)
		{
			std::string bin = parts[i]->bin;
			for(const auto &[offset, name] : parts[i]->refs)
			{
				const auto it = at.find(name);
				if(it == at.end()) throw std::logic_error("MP2k: no label " + name);
				for(int b = 0; b < 4; ++b) bin[offset + b] = static_cast<char>(it->second >> (8 * b));
			}
			m4b.resize(base[i]);
			m4b += bin;
		}
		while(m4b.size() % 4) m4b.push_back('\0');
		for(const auto &w : warnings) std::cerr << "Warning: " << w << '\n';
		std::cerr << "M4B: " << voiceCount << " voices, " << waves.size() << " waves (" << waveBytes << " bytes), " << m4b.size() << " bytes.\n";
		auto path = output;
		return {{path.replace_extension(".m4b"), m4b}};
	}

	for(const auto &w : warnings) std::cerr << "Warning: " << w << '\n';
	if(ties) std::cerr << "MP2k: " << ties << " notes longer than 99 ticks use TIE and EOT.\n";
	std::cerr << "MP2k: " << trackCount << " tracks, " << voiceCount << " voices, " << waves.size() << " waves (" << waveBytes << " bytes); TEMPO at " << factor
			  << " x 24 ticks a quarter. Game music players often have 10-12 tracks.\n";
	return {{output, text}};
}
}  // namespace conv
