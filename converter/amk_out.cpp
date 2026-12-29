// SNES AddMusicK (Super Mario World's N-SPC) song from MIDI plus an SF2/DLS
// bank: one MML text file and its BRR samples in a folder of the same name,
// as schematuna/fur2amk writes them (the text goes in AddMusicK's music
// folder, the folder in its samples folder). The N-SPC plays eight
// monophonic channels, so the song's notes are given voices here (a voice
// that last played the instrument first, the oldest note cut when all eight
// sound). Levels, pitch and timing follow AddmusicK 1.0.3's engine
// (asm/main.asm, measured through its SPCs with bin/amkplay.py): ticks at
// 500 * (t + 1) / 256 Hz, 48 a quarter, t at most 60; the voice volume is
// (velocity * v * w)^2, so v carries General MIDI's product of velocity,
// volume and expression; a note's pitch is the engine's pitch table times
// the instrument's 8.8 tuning. ARAM is what runs out: repeated passages
// become label loops, times may round to a coarser grid, and --fit lowers
// the sample rates.
#include "seq_model.h"
#include "seq_out.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <unordered_map>

namespace conv
{
namespace
{
constexpr int Voices = 8;
constexpr int Quarter = 48;                 // engine ticks a quarter note
constexpr double TimerHz = 500.0;           // timer 0 at 2 ms; the tempo is added each time, a tick each 256
constexpr double Bpm(int t) { return TimerHz * t / 256.0 * 60.0 / Quarter; }
constexpr uint32_t AramForSong = 0xD508 - 0x320F;  // AddmusicK 1.0.3: ARAM for local songs less the #optimized group
constexpr double MaxRate = 32000;           // the DSP's output rate: more only costs ARAM
constexpr double MaxPitchRate = 127000;     // the pitch register's 0x3FFF is 4x 32 kHz
constexpr int Notes = 70;                   // o1c ... o6a

// ------------------------------------------------ BRR (the DSP's decoder, as in blargg's SPC_DSP)
struct BrrDecoder
{
	int p1 = 0, p2 = 0;  // the last two outputs (doubled 15-bit values)
	int Next(int nibble, int shift, int filter) const
	{
		int s = nibble;  // -8..7
		s = shift <= 12 ? (s << shift) >> 1 : (s < 0 ? -2048 : 0);
		const int a = p1, b = p2 >> 1;
		if(filter == 1)
			s += (a >> 1) + ((-a) >> 5);
		else if(filter == 2)
			s += a - b + (b >> 4) + ((a * -3) >> 6);
		else if(filter == 3)
			s += a - b + ((a * -13) >> 7) + ((b * 3) >> 4);
		s = std::clamp(s, -32768, 32767);
		return static_cast<int16_t>(s * 2);
	}
	void Push(int v)
	{
		p2 = p1;
		p1 = v;
	}
};

// Encodes 16-point blocks (pcm.size() a multiple of 16); the loop start
// block (or -1) and the first use filter 0, as the decoder enters them
// with another history.
std::string EncodeBrr(const std::vector<int16_t> &pcm, int loopBlock)
{
	std::string out;
	BrrDecoder dec;
	const size_t blocks = pcm.size() / 16;
	for(size_t blk = 0; blk < blocks; ++blk)
	{
		const int16_t *x = pcm.data() + blk * 16;
		double best = 1e300;
		uint8_t bestBytes[9] = {};
		BrrDecoder bestDec;
		const int filters = (blk == 0 || static_cast<int>(blk) == loopBlock) ? 1 : 4;
		for(int filter = 0; filter < filters; ++filter)
			for(int shift = 0; shift <= 12; ++shift)
			{
				BrrDecoder d = dec;
				uint8_t bytes[9] = {};
				double err = 0;
				for(int i = 0; i < 16; ++i)
				{
					int choice = 0, value = 0;
					double e = 1e300;
					// The nibble nearest the target, and its neighbours (clamping and wrap).
					const int predicted = d.Next(0, shift, filter);
					const double scale = shift == 0 ? 1.0 : double(1 << shift);  // output step a nibble step
					const int guess = static_cast<int>(std::lround((x[i] - predicted) / scale));
					for(int n = std::clamp(guess - 1, -8, 7); n <= std::clamp(guess + 1, -8, 7); ++n)
					{
						const int v = d.Next(n, shift, filter);
						const double dv = double(v) - x[i];
						if(dv * dv < e) e = dv * dv, choice = n, value = v;
					}
					err += e;
					if(err >= best) break;
					d.Push(value);
					bytes[1 + i / 2] |= static_cast<uint8_t>((choice & 15) << (i & 1 ? 0 : 4));
				}
				if(err < best)
				{
					best = err;
					std::copy(bytes, bytes + 9, bestBytes);
					bestBytes[0] = static_cast<uint8_t>(shift << 4 | filter << 2);
					bestDec = d;
				}
			}
		dec = bestDec;
		if(blk + 1 == blocks) bestBytes[0] |= static_cast<uint8_t>(1 | (loopBlock >= 0 ? 2 : 0));
		out.append(reinterpret_cast<const char *>(bestBytes), 9);
	}
	return out;
}

// ------------------------------------------------ envelopes (the DSP's rates)
constexpr int Period[32] = {0, 2048, 1536, 1280, 1024, 768, 640, 512, 384, 320, 256, 192, 160, 128, 96, 80, 64, 48, 40, 32, 24, 20, 16, 12, 10, 8, 6, 5, 4, 3, 2, 1};
// dB a second of an exponential rate (the envelope loses 1/256 a step).
double ExpDbPerSecond(int rate) { return rate <= 0 ? 0.0 : 20.0 * std::log10(256.0 / 255.0) * 32000.0 / Period[rate]; }
int ClosestExpRate(double dbPerSecond, int lo, int hi, int step)
{
	int best = lo;
	double cost = 1e300;
	for(int r = lo; r <= hi; r += step)
	{
		const double c = std::abs(std::log(ExpDbPerSecond(r) / std::max(1e-3, dbPerSecond)));
		if(c < cost) cost = c, best = r;
	}
	return best;
}
// Attack (linear): ADSR1's 4 bits, from AddmusicK's table (ms).
int AttackRegister(double ms)
{
	static const double times[16] = {4100, 2600, 1500, 1000, 640, 380, 260, 160, 96, 64, 40, 24, 16, 10, 6, 0};
	int best = 15;
	double cost = 1e300;
	for(int a = 0; a < 16; ++a)
	{
		const double c = std::abs(std::log((times[a] + 1) / (ms + 1)));
		if(c < cost) cost = c, best = a;
	}
	return best;
}
double Ms(double timecents) { return timecents <= -12000 ? 0.0 : TimecentsToMs(timecents); }

struct Envelope
{
	int adsr1 = 0x8F, adsr2 = 0xE0;  // attack 15, decay 0, sustain 7 (full), sustain rate 0
};
Envelope ZoneEnvelope(const BankZone &z)
{
	Envelope e;
	const int attack = AttackRegister(Ms(z.attack));
	const double sustainDb = std::max(0.0, z.sustain / 10.0);
	// SF2 decay: 100 dB in the decay time, held at the sustain level.
	const double decayRate = 100.0 / std::max(0.001, Ms(z.decay) / 1000.0);
	int decay = 0, level = 7, sustainRate = 0;
	if(sustainDb > 0.5)
	{
		decay = (ClosestExpRate(decayRate, 16, 30, 2) - 16) / 2;
		double bestCost = 1e300;
		for(int sl = 0; sl < 8; ++sl)
		{
			const double c = std::abs(-20.0 * std::log10((sl + 1) / 8.0) - sustainDb);
			if(c < bestCost) bestCost = c, level = sl;
		}
		// A decay to silence (40 dB or more) goes on past the lowest level
		// (-18 dB) at the sustain rate; a level between holds at -18 dB.
		if(sustainDb >= 40) sustainRate = ClosestExpRate(decayRate, 1, 31, 1);
	}
	e.adsr1 = 0x80 | decay << 4 | attack;
	e.adsr2 = level << 5 | sustainRate;
	return e;
}

// ------------------------------------------------ samples and instruments
struct BrrSample
{
	const BankSample *source = nullptr;
	double rate = 0;     // planned, then the rate the points are at
	double maxKeyUp = 0; // the most semitones above the root any instrument plays it
	std::vector<int16_t> pcm;
	int loopBlock = -1;
	std::string brr, file;
};

struct Instrument
{
	const BankZone *zone = nullptr;
	BrrSample *sample = nullptr;
	int lo = 127, hi = 0;  // keys played (bends' whole semitones included)
	int shift = 0;         // AMK note = key - 24 - shift
	int tuning = 0x100;    // 8.8
	Envelope env;
	int index = 0;         // @30 + index
};

// The sample at a rate, its loop on whole blocks (a short loop is repeated
// until its resampled length is near whole blocks).
void PlanSample(BrrSample &s, double rate)
{
	const auto &src = *s.source;
	const double r = rate / src.rate;
	std::vector<int16_t> pcm;
	if(src.looped && src.loopEnd > src.loopStart + 1)
	{
		const size_t length = src.loopEnd - src.loopStart;
		size_t repeats = 1, bestRepeats = 1;
		double bestError = 1e300;
		for(; repeats * length <= 4096 || repeats == 1; ++repeats)
		{
			const double exact = repeats * length * r;
			const double blocks = std::max(1.0, std::round(exact / 16));
			const double error = std::abs(blocks * 16 / exact - 1);
			if(error < bestError - 1e-9) bestError = error, bestRepeats = repeats;
			if(error < 0.01) break;
		}
		std::vector<int16_t> unrolled(src.pcm.begin(), src.pcm.begin() + src.loopStart);
		for(size_t i = 0; i < bestRepeats; ++i) unrolled.insert(unrolled.end(), src.pcm.begin() + src.loopStart, src.pcm.begin() + src.loopEnd);
		const size_t loopIn = bestRepeats * length;
		const size_t loopOut = static_cast<size_t>(std::max(1.0, std::round(loopIn * r / 16))) * 16;
		const double actual = double(loopOut) / loopIn;
		const size_t attackOut = static_cast<size_t>(std::lround(src.loopStart * actual));
		auto [attack, body] = ResampleLooped(unrolled, src.loopStart, unrolled.size(), attackOut, loopOut);
		const size_t pad = (16 - attack.size() % 16) % 16;
		pcm.assign(pad, 0);
		pcm.insert(pcm.end(), attack.begin(), attack.end());
		s.loopBlock = static_cast<int>(pcm.size() / 16);
		pcm.insert(pcm.end(), body.begin(), body.end());
		s.rate = src.rate * actual;
	} else
	{
		const size_t n = std::max<size_t>(16, static_cast<size_t>(std::lround(src.pcm.size() * r)));
		pcm = ResampleOneShot(src.pcm, src.pcm.size(), n);
		pcm.resize((pcm.size() + 15) / 16 * 16, 0);
		s.loopBlock = -1;
		s.rate = src.rate * double(n) / std::max<size_t>(1, src.pcm.size());
	}
	s.pcm = std::move(pcm);
	s.brr = EncodeBrr(s.pcm, s.loopBlock);
}

// The engine's pitch register for an AMK note (0 = o1c), a fraction of a
// semitone in 1/256 ($EE) and an 8.8 tuning, as SetPitch computes it: the
// table entry interpolated, doubled and shifted down an octave at a time
// (truncating), times the tuning in 8-bit pieces.
int EnginePitch(int note, int fraction, int tuning)
{
	static const int table[13] = {0x085f, 0x08de, 0x0965, 0x09f4, 0x0a8c, 0x0b2c, 0x0bd6, 0x0c8b, 0x0d4a, 0x0e14, 0x0eea, 0x0fcd, 0x10be};
	const int octave = note / 12, semitone = note % 12;
	int v = table[semitone] + ((((table[semitone + 1] - table[semitone]) & 0xFF) * fraction) >> 8);
	v = (v * 2) & 0xFFFF;
	if(octave < 6) v >>= 6 - octave;
	const int lo = v & 0xFF, hi = v >> 8, sub = tuning & 0xFF, mult = (tuning >> 8) & 0xFF;
	return (mult * lo + sub * hi + (((mult * hi) & 0xFF) << 8) + ((sub * lo) >> 8)) & 0xFFFF;
}
constexpr double PitchUnitHz = 32000.0 / 4096;

std::string Hex(int v)
{
	char b[8];
	std::snprintf(b, sizeof(b), "$%02X", v & 0xFF);
	return b;
}
std::string SafeName(const std::string &name)
{
	std::string out;
	for(char c : name)
		if(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') out += c;
		else if(c == ' ' && !out.empty() && out.back() != '_') out += '_';
	if(out.size() > 24) out.resize(24);
	return out;
}

struct Note
{
	uint64_t rawStart, rawEnd;  // MIDI ticks
	int track, key, vel;
	Instrument *ins;
	int amkNote, fine;  // AMK note number and $EE fraction
	int64_t start = 0, end = 0;  // engine ticks (place())
};
struct Token
{
	std::string text;
	size_t bytes;
	bool barrier;  // never inside a loop: a channel's start, the loop point, a loop call
};
struct TrackChange
{
	uint64_t raw;
	int track;
	TrackEvent::Kind kind;
	int value;
	int64_t tick = 0;
};
}  // namespace

std::vector<Output> WriteAddMusicK(const std::string &midiData, const std::string &bankData, const std::filesystem::path &output, const SeqOptions &options)
{
	std::vector<std::string> warnings;
	const auto midi = ReadMidi(midiData, warnings);
	const auto bank = ReadSoundBank(bankData, warnings);
	const auto song = TrackSong(midi, 16, warnings);
	const double attenScale = bank.dls ? 1.0 : 0.4;

	// Time: engine ticks from real time at whole tempos. The tempo command
	// adds its value with the carry (adc without clrc in cmdE2, still so in
	// AddMusicKFF), set there: t plays at t + 1 (measured: 64 notes at t49 ran
	// 2.02% fast).
	std::vector<std::pair<uint64_t, uint32_t>> tempos{{0, song.tempo}};
	for(const auto &e : song.tracks.front())
		if(e.kind == TrackEvent::Tempo && e.tick > 0) tempos.emplace_back(e.tick, e.value);
	// Above t60 the engine falls behind with many channels busy (AddmusicK's
	// readme; measured: Frozen Capital at t67 drifted against the sum of its
	// channels alone), so a faster song gets fewer ticks a quarter: times
	// come from real time either way.
	auto rateOf = [](uint32_t us) {
		const double exact = 60e6 / us / Bpm(1);
		const int divide = std::max(1, static_cast<int>(std::ceil(exact / 60.0)));
		return std::clamp(static_cast<int>(std::lround(exact / divide)), 2, 60);
	};  // the tempo played
	auto tOf = [&](uint32_t us) { return rateOf(us) - 1; };  // the t written
	auto ticksIn = [&](uint64_t from, uint64_t to, uint32_t us) { return double(to - from) / song.division * us / 1e6 * TimerHz * rateOf(us) / 256.0; };
	std::vector<double> segmentStart{0};
	for(size_t i = 1; i < tempos.size(); ++i) segmentStart.push_back(segmentStart.back() + ticksIn(tempos[i - 1].first, tempos[i].first, tempos[i - 1].second));
	// Positions may snap to a grid of engine ticks (chosen below: a coarser
	// grid lets more passages repeat exactly and fit ARAM).
	int64_t grid = 1;
	auto at = [&](uint64_t tick) -> int64_t {
		size_t i = std::upper_bound(tempos.begin(), tempos.end(), tick, [](uint64_t v, const auto &p) { return v < p.first; }) - tempos.begin() - 1;
		const double exact = segmentStart[i] + ticksIn(tempos[i].first, tick, tempos[i].second);
		return std::llround(exact / grid) * grid;
	};

	// Instruments: one for each zone and sample the song plays.
	std::vector<const BankInstrument *> programs;
	for(const auto &p : song.programs) programs.push_back(FindInstrument(bank, p.drum ? 128 : p.bank, p.program, p.drum, warnings));
	std::map<const BankSample *, BrrSample> samples;
	std::map<std::pair<const BankZone *, int>, Instrument> instruments;  // a zone's notes in bands of 36 keys, each placed in the upper octaves (o1 is 25 cents flat)
	std::vector<Note> notes;
	std::vector<TrackChange> changes;
	struct State
	{
		int program = -1, volume = 100, expression = 127, pan = 64, bend = 0, range = 2;
	};
	std::vector<State> states(song.tracks.size());
	bool midNoteBends = false;
	for(size_t t = 0; t < song.tracks.size(); ++t)
	{
		auto &st = states[t];
		for(const auto &e : song.tracks[t])
		{
			switch(e.kind)
			{
			case TrackEvent::Program: st.program = e.a; break;
			case TrackEvent::Volume: st.volume = e.a; changes.push_back({e.tick, int(t), e.kind, e.a}); break;
			case TrackEvent::Expression: st.expression = e.a; changes.push_back({e.tick, int(t), e.kind, e.a}); break;
			case TrackEvent::Pan: st.pan = e.a; changes.push_back({e.tick, int(t), e.kind, e.a}); break;
			case TrackEvent::Bend:
				st.bend = e.a;
				changes.push_back({e.tick, int(t), e.kind, e.a});
				break;
			case TrackEvent::BendRange: st.range = std::clamp(e.a, 0, 24); break;
			case TrackEvent::Note:
			{
				if(st.program < 0 || st.program >= static_cast<int>(programs.size()) || !programs[st.program]) break;
				const BankZone *z = ZoneFor(*programs[st.program], e.a);
				if(!z || z->sample < 0) break;
				// The pitch as a fractional key at 100 cents a key from the zone's
				// root (scale tuning and the bend applied): whole keys pick the
				// AMK note, the fraction goes to $EE.
				const double pitch = z->root + (e.a - z->root) * z->scaleTuning / 100.0 + st.bend / 8192.0 * st.range;
				int key = static_cast<int>(std::floor(pitch));
				int fine = static_cast<int>(std::lround((pitch - key) * 256));
				if(fine >= 256) fine -= 256, ++key;
				auto &ins = instruments[{z, static_cast<int>(std::floor(key / 36.0))}];
				if(!ins.zone)
				{
					ins.zone = z;
					auto &s = samples[&bank.samples[z->sample]];
					s.source = &bank.samples[z->sample];
					ins.sample = &s;
					ins.env = ZoneEnvelope(*z);
				}
				ins.lo = std::min(ins.lo, key);
				ins.hi = std::max(ins.hi, key);
				notes.push_back({e.tick, uint64_t(e.tick) + e.length, int(t), key, std::clamp(e.b, 1, 127), &ins, 0, fine});
				break;
			}
			case TrackEvent::Tempo: break;
			}
		}
	}
	if(notes.empty()) throw std::runtime_error("Nothing in the song can be played with its sound bank.");
	{
		int number = 0;
		for(auto &[z, ins] : instruments) ins.index = number++;
	}
	for(const auto &c : changes)
		if(c.kind == TrackEvent::Bend)
			for(const auto &n : notes)
				if(n.track == c.track && n.rawStart < c.raw && c.raw < n.rawEnd) midNoteBends = true;
	if(midNoteBends) Warn(warnings, "AMK: pitch bends during a note take effect at the channel's next note.");

	// Engine positions on the current grid.
	bool loop = false;
	int64_t loopStart = 0, endTick = 0;
	std::map<int, std::vector<TrackChange>> trackChanges;
	auto place = [&] {
		for(auto &n : notes)
		{
			n.start = at(n.rawStart);
			n.end = std::max(n.start + 1, at(n.rawEnd));
		}
		std::stable_sort(notes.begin(), notes.end(), [](const Note &a, const Note &b) { return std::tie(a.start, a.track, a.key) < std::tie(b.start, b.track, b.key); });
		trackChanges.clear();
		for(auto &c : changes)
		{
			c.tick = at(c.raw);
			trackChanges[c.track].push_back(c);
		}
		loop = song.loopStart >= 0 && song.loopEnd > song.loopStart && at(song.loopEnd) > at(song.loopStart);
		int64_t songEnd = at(song.endTick);
		for(const auto &n : notes) songEnd = std::max<int64_t>(songEnd, n.end + 2);
		loopStart = loop ? at(song.loopStart) : 0;
		endTick = loop ? at(song.loopEnd) : songEnd;
	};

	// Voices: by start; a voice that last played the instrument (free, else
	// in its release: an instrument change costs bytes, and ARAM is what
	// runs out), else a free one (the track's first), else one whose release
	// is ending, else the oldest note is cut (a note starting with it is
	// dropped instead). Releases count up to half a second.
	struct Voice
	{
		std::vector<size_t> notes;
		int64_t end = 0, busy = 0;
		int track = -1;
		const Instrument *ins = nullptr;
	};
	std::vector<Voice> voices;
	size_t dropped = 0, cut = 0;
	auto allocate = [&] {
	voices.assign(Voices, Voice{});
	dropped = cut = 0;
	for(size_t i = 0; i < notes.size(); ++i)
	{
		auto &n = notes[i];
		int pick = -1;
		for(int pass = 0; pass < 5 && pick < 0; ++pass)
		{
			int64_t bestKey = INT64_MAX;
			for(int v = 0; v < Voices; ++v)
			{
				const auto &vo = voices[v];
				if(vo.end > n.start) continue;
				const bool free = vo.busy <= n.start;
				if((pass == 0 && (!free || vo.ins != n.ins)) || (pass == 1 && vo.ins != n.ins) || (pass == 2 && (!free || vo.track != n.track)) || (pass == 3 && !free))
					continue;
				const int64_t key = pass == 4 || pass == 1 ? vo.busy : vo.end;
				if(key < bestKey) bestKey = key, pick = v;
			}
		}
		if(pick < 0)
		{
			int64_t oldest = INT64_MAX;
			for(int v = 0; v < Voices; ++v)
			{
				const auto &last = notes[voices[v].notes.back()];
				if(last.start < n.start && last.start < oldest) oldest = last.start, pick = v;
			}
			if(pick < 0)
			{
				++dropped;
				continue;
			}
			notes[voices[pick].notes.back()].end = n.start;
			++cut;
		}
		auto &vo = voices[pick];
		vo.notes.push_back(i);
		vo.end = n.end;
		vo.busy = n.end + 2;  // the DSP's release
		vo.track = n.track;
		vo.ins = n.ins;
	}
	};

	// Levels: General MIDI's amplitude (velocity, volume and expression
	// squared, times the zone's gain) as the v whose voice volume comes
	// closest through the engine's arithmetic (velocity $FC, w255, the square,
	// the centre of the pan table: 8-bit truncations make quiet notes coarse).
	std::vector<double> engineLevel(256);
	for(int v = 0; v < 256; ++v)
	{
		const int a = ((0xFC * v) >> 8) * 255 >> 8;
		engineLevel[v] = double((81 * ((a * a) >> 8)) >> 8);
	}
	auto level = [&](const Note &n, const State &st) {
		const double gain = std::pow(10.0, -std::max(0.0, n.ins->zone->attenuation * attenScale) / 200.0);
		const double linear = n.vel / 127.0 * st.volume / 127.0 * st.expression / 127.0;
		const double want = linear * linear * gain * engineLevel[255];
		if(want <= 0) return 0;
		int best = 255;
		double cost = 1e300;
		for(int v = 1; v < 256; ++v)
		{
			const double c = std::abs(std::log((engineLevel[v] + 0.25) / (want + 0.25)));
			if(c < cost - 1e-12) cost = c, best = v;
		}
		return best;
	};
	// y: 20 full left, 0 full right; the pan table's balance closest to General MIDI's.
	auto panCommand = [&](int midiPan, double zonePan) {
		static const int table[21] = {0, 1, 3, 7, 13, 21, 30, 41, 52, 66, 81, 94, 103, 110, 115, 119, 122, 124, 125, 126, 127};
		const double p = std::clamp(midiPan / 127.0 + zonePan / 1000.0, 0.0, 1.0);
		const double want = std::log10(std::max(1e-4, std::sin(p * 1.5707963)) / std::max(1e-4, std::cos(p * 1.5707963)));  // log R/L
		int best = 10;
		double cost = 1e300;
		for(int y = 0; y <= 20; ++y)
		{
			const double have = std::log10(std::max(1e-4, double(table[20 - y])) / std::max(1e-4, double(table[y])));
			if(std::abs(have - want) < cost) cost = std::abs(have - want), best = y;
		}
		return best;
	};

	// Releases are the DSP's own (8 ms after key-off): remote codes that
	// held notes on with a GAIN decrease slowed the engine down (measured:
	// Frozen Capital's string chords fell 0.25 s behind by 45 s).
	const size_t headerBytes = 6 * instruments.size() + 4 * samples.size() + 64;

	// Channel text: notes, ties and rests between the voice's breakpoints,
	// with the bytes AddmusicK compiles them to (a duration byte when it
	// changes; 2 for v, y, @, t and $EE).
	static const char *names[12] = {"c", "c+", "d", "d+", "e", "f", "f+", "g", "g+", "a", "a+", "b"};
	auto channelTokens = [&]() {
		std::vector<std::vector<Token>> out;
		for(int v = 0; v < Voices; ++v)
		{
			const auto &vo = voices[v];
			if(vo.notes.empty() && v > 0) continue;
			std::vector<Token> tokens;
			std::map<int64_t, std::vector<std::string>> commands;  // at a tick, before the note or tie there
			std::set<int64_t> points{0, endTick};
			if(loop) points.insert(loopStart);
			if(v == 0)
				for(size_t i = 1; i < tempos.size(); ++i)
				{
					const int64_t tick = at(tempos[i].first);
					if(tick < endTick)
					{
						commands[tick].push_back("t" + std::to_string(tOf(tempos[i].second)));
						points.insert(tick);
					}
				}
			struct Emitted
			{
				int ins = -1, vol = -1, pan = -1, fine = 0;
			} em;
			std::map<int64_t, size_t> starts;
			for(size_t k = 0; k < vo.notes.size(); ++k)
			{
				const auto &n = notes[vo.notes[k]];
				if(n.start >= endTick) continue;
				starts[n.start] = vo.notes[k];
				points.insert(n.start);
				points.insert(std::min(n.end, endTick));
				// Volume and pan changes while it sounds (between notes they wait for the next).
				for(const auto &c : trackChanges[n.track])
					if(c.tick > n.start && c.tick < std::min(n.end, endTick) && c.kind != TrackEvent::Bend) points.insert(c.tick);
			}
			tokens.push_back({"#" + std::to_string(v) + "\n" + (v == 0 ? "w255 t" + std::to_string(tOf(song.tempo)) + (loop ? "" : " ?") + "\n" : std::string()) + "q7F\n", 18, true});
			const Note *current = nullptr;
			State st;
			int64_t restRun = 0, lastLength = -1;
			std::vector<int64_t> list(points.begin(), points.end());
			auto lengthBytes = [&](int64_t length) {
				size_t b = 1;
				if(length >= 0x80)
				{
					b += 1 + static_cast<size_t>((length - 1) / 0x60) + 1;
					lastLength = -1;
				} else if(length != lastLength)
				{
					++b;
					lastLength = length;
				}
				return b;
			};
			auto flushRest = [&] {
				if(restRun > 0) tokens.push_back({"r=" + std::to_string(restRun), lengthBytes(restRun), false});
				restRun = 0;
			};
			for(size_t p = 0; p + 1 < list.size() && list[p] < endTick; ++p)
			{
				const int64_t tick = list[p], length = list[p + 1] - tick;
				if(loop && tick == loopStart && loopStart > 0)
				{
					flushRest();
					tokens.push_back({"/", 0, true});
					em = Emitted{};
					lastLength = -1;
				}
				if(current && tick >= std::min(current->end, endTick)) current = nullptr;
				auto it = starts.find(tick);
				const bool begins = it != starts.end();
				if(begins) current = &notes[it->second];
				// The track's state at this tick.
				if(current)
				{
					st = State{};
					for(const auto &c : trackChanges[current->track])
					{
						if(c.tick > tick) break;
						if(c.kind == TrackEvent::Volume) st.volume = c.value;
						else if(c.kind == TrackEvent::Expression) st.expression = c.value;
						else if(c.kind == TrackEvent::Pan) st.pan = c.value;
					}
				}
				std::vector<Token> pre;
				for(const auto &c : commands[tick]) pre.push_back({c, 2, false});
				if(current)
				{
					const auto &n = *current;
					if(begins && em.ins != n.ins->index)
					{
						pre.push_back({"@" + std::to_string(30 + n.ins->index), 2, false});
						em.ins = n.ins->index;
					}
					if(begins && em.fine != n.fine)
					{
						pre.push_back({"$EE " + Hex(n.fine), 2, false});
						em.fine = n.fine;
					}
					const int y = panCommand(st.pan, n.ins->zone->pan);
					if(y != em.pan)
					{
						pre.push_back({"y" + std::to_string(y), 2, false});
						em.pan = y;
					}
					// v changes under 0.5 dB are left out (each costs two bytes).
					const int vol = level(n, st);
					if(vol != em.vol && (em.vol < 0 || std::abs(20 * std::log10((engineLevel[vol] + 0.25) / (engineLevel[em.vol] + 0.25))) >= 0.5))
					{
						pre.push_back({"v" + std::to_string(vol), 2, false});
						em.vol = vol;
					}
				}
				if(current || !pre.empty()) flushRest();
				tokens.insert(tokens.end(), pre.begin(), pre.end());
				if(current)
				{
					const size_t b = lengthBytes(length);
					if(begins)
						tokens.push_back({"o" + std::to_string(1 + current->amkNote / 12) + names[current->amkNote % 12] + "=" + std::to_string(length), b, false});
					else
						tokens.push_back({"^=" + std::to_string(length), b, false});
				} else
					restRun += length;
			}
			flushRest();
			out.push_back(std::move(tokens));
		}
		return out;
	};

	// Repeats become label loops (AddmusicK's (N)[...] and (N) calls,
	// shared by all channels): a call is $E9 and a pointer and count (4
	// bytes, and the next note's duration and q again), a body ends with
	// $00. The repeat that saves most bytes goes first, again until none
	// saves; adjacent repeats are one call with a count.
	auto compress = [&](std::vector<std::vector<Token>> &channels, size_t &bytes) {
		std::map<std::string, int> ids;
		struct Item
		{
			int id;  // -1: barrier (a channel's start, the loop point, a call)
			size_t bytes;
			std::string text;
		};
		std::vector<Item> stream;
		for(const auto &ch : channels)
		{
			for(const auto &t : ch)
			{
				const int id = t.barrier ? -1 : ids.emplace(t.text, static_cast<int>(ids.size())).first->second;
				stream.push_back({id, t.bytes, t.text});
			}
		}
		int label = 0;
		static const int lengths[] = {3, 4, 5, 6, 8, 10, 12, 16, 20, 24, 32, 40, 48, 64, 80, 96, 128, 160, 192, 256};
		for(int round = 0; round < 2000; ++round)
		{
			const size_t n = stream.size();
			std::vector<size_t> prefix(n + 1, 0), barriers(n + 1, 0);
			for(size_t i = 0; i < n; ++i) prefix[i + 1] = prefix[i] + stream[i].bytes, barriers[i + 1] = barriers[i] + (stream[i].id < 0 ? 1 : 0);
			long bestSaving = 0;
			size_t bestLength = 0;
			std::vector<size_t> bestStarts;
			for(int length : lengths)
			{
				if(static_cast<size_t>(length) > n) break;
				std::unordered_map<uint64_t, std::vector<size_t>> groups;
				uint64_t h = 0, power = 1;
				constexpr uint64_t base = 1000003;
				for(int i = 0; i < length; ++i) power *= base;
				for(size_t i = 0; i < n; ++i)
				{
					h = h * base + static_cast<uint64_t>(stream[i].id + 2);
					if(i + 1 >= static_cast<size_t>(length))
					{
						const size_t s0 = i + 1 - length;
						if(i + 1 > static_cast<size_t>(length)) h -= power * static_cast<uint64_t>(stream[s0 - 1].id + 2);
						if(barriers[i + 1] == barriers[s0]) groups[h].push_back(s0);
					}
				}
				for(auto &[key, starts] : groups)
				{
					if(starts.size() < 2) continue;
					const size_t body = prefix[starts[0] + length] - prefix[starts[0]];
					if(body < 8) continue;
					std::vector<size_t> chosen;
					size_t runs = 0;
					for(size_t s0 : starts)
					{
						if(!chosen.empty() && s0 < chosen.back() + length) continue;
						if(!std::equal(stream.begin() + s0, stream.begin() + s0 + length, stream.begin() + starts[0], [](const Item &a, const Item &b) { return a.id == b.id; })) continue;
						if(chosen.empty() || s0 != chosen.back() + length) ++runs;
						chosen.push_back(s0);
					}
					if(chosen.size() < 2) continue;
					const long saving = static_cast<long>(chosen.size() * body) - static_cast<long>(body + 1 + 6 * runs);
					if(saving > bestSaving) bestSaving = saving, bestLength = length, bestStarts = chosen;
				}
			}
			if(bestSaving <= 0) break;
			// Replace: the first run defines the loop, later runs call it.
			std::vector<Item> next;
			const std::string name = std::to_string(label++);
			std::string body;
			for(size_t i = bestStarts[0]; i < bestStarts[0] + bestLength; ++i) body += (body.empty() ? "" : " ") + stream[i].text;
			size_t i = 0, k = 0;
			bool defined = false;
			while(i < n)
			{
				if(k < bestStarts.size() && i == bestStarts[k])
				{
					size_t count = 0;
					while(k < bestStarts.size() && bestStarts[k] == i)
					{
						++count;
						i += bestLength;
						++k;
					}
					while(count > 0)  // a call plays 255 times at most
					{
						const size_t now = std::min<size_t>(count, 255);
						count -= now;
						const std::string times = now > 1 ? std::to_string(now) : std::string();
						next.push_back({-1, defined ? 6 : 6 + (prefix[bestStarts[0] + bestLength] - prefix[bestStarts[0]]) + 1,
							defined ? "(" + name + ")" + times : "(" + name + ")[" + body + "]" + times});
						defined = true;
					}
				} else
					next.push_back(stream[i++]);
			}
			stream = std::move(next);
		}
		// Back into channels (each starts at its header barrier).
		channels.clear();
		bytes = 0;
		for(const auto &item : stream)
		{
			if(item.text.size() > 1 && item.text[0] == '#') channels.emplace_back();
			channels.back().push_back({item.text, item.bytes, item.id < 0});
			bytes += item.bytes;
		}
	};
	auto channelText = [&](size_t &bytes) {
		auto channels = channelTokens();
		compress(channels, bytes);
		std::string text;
		for(const auto &ch : channels)
		{
			std::string line;
			for(const auto &t : ch)
			{
				if(t.text.empty()) continue;
				if(t.text[0] == '#')
				{
					text += t.text;
					continue;
				}
				line += t.text + " ";
				if(line.size() > 100)
				{
					text += line + "\n";
					line.clear();
				}
			}
			text += line + "\n\n";
		}
		return text;
	};
	for(auto &[z, ins] : instruments)
	{
		auto &s = *ins.sample;
		s.maxKeyUp = std::max(s.maxKeyUp, ins.hi + 1 - ins.zone->root);
	}
	std::map<const BankSample *, double> wanted;
	for(auto &[src, s] : samples) wanted[src] = std::min({src->rate, MaxRate, MaxPitchRate / std::pow(2.0, s.maxKeyUp / 12.0)});
	for(auto &[src, smp] : samples) smp.rate = wanted[src];  // for a first pitch plan
	// Pitch: an AMK note offset and tuning per instrument, chosen by the
	// engine's own arithmetic: low octaves truncate the pitch table (o1 is up
	// to 25 cents flat) and a small tuning is coarse, so every feasible
	// offset is tried with the tunings near the ideal one, keeping the
	// smallest worst error over the keys the instrument plays.
	double worstCents = 0;
	auto planPitch = [&] {
	worstCents = 0;
	for(auto &[z, ins] : instruments)
	{
		const double root = ins.zone->root;
		const auto &s = *ins.sample;
		const int lowest = ins.hi - 24 - (Notes - 1), highest = ins.lo - 24;  // AMK note = key - 24 - shift, 0..69
		if(lowest > highest) Warn(warnings, "AMK: an instrument plays more than the 70 notes o1c-o6a; the farthest are clamped.");
		double best = 1e300;
		ins.shift = lowest;
		for(int shift = lowest; shift <= std::max(lowest, highest); ++shift)
		{
			const int mid = std::clamp((ins.lo + ins.hi) / 2 - 24 - shift, 0, Notes - 1);
			const double wantMid = s.rate * std::pow(2.0, (mid + 24 + shift - root) / 12.0);
			const int ideal = static_cast<int>(std::lround(256.0 * wantMid / (EnginePitch(mid, 0, 0x100) * PitchUnitHz)));
			for(int tuning = std::max(1, ideal - 3); tuning <= std::min(0xFFFF, ideal + 3); ++tuning)
			{
				double worst = 0;
				for(int key = ins.lo; key <= ins.hi; ++key)
				{
					const int n = std::clamp(key - 24 - shift, 0, Notes - 1);
					const int pitch = EnginePitch(n, 0, tuning);
					if(pitch > 0x3FFF || pitch <= 0)
					{
						worst = 1e300;
						break;
					}
					worst = std::max(worst, std::abs(1200.0 * std::log2(pitch * PitchUnitHz / (s.rate * std::pow(2.0, (key - root) / 12.0)))));
				}
				if(worst < best) best = worst, ins.shift = shift, ins.tuning = tuning;
			}
		}
		worstCents = std::max(worstCents, best);
	}
	for(auto &n : notes) n.amkNote = std::clamp(n.key - 24 - n.ins->shift, 0, Notes - 1);
	};
	auto warnPitch = [&] {
	if(worstCents > 10 && worstCents < 1e299) Warn(warnings, "AMK: some notes are up to " + std::to_string(static_cast<int>(worstCents)) + " cents out of tune (the engine's pitch range).");
	};
	planPitch();

	// The grid: whole engine ticks unless the sequence would take more than
	// 40% of ARAM; then the coarsest of 2, 3, 4 and 6 ticks needed (a 32nd
	// note is 6) or the smallest result, never over 12 ms. Each is tried in
	// full.
	size_t sequenceBytes = 0;
	int64_t chosen = 1;
	size_t chosenBytes = SIZE_MAX;
	for(int64_t g : {1, 2, 3, 4, 6})
	{
		if(g > 1 && g * 256.0 / (TimerHz * rateOf(song.tempo)) > 0.012) break;
		grid = g;
		place();
		allocate();
		size_t bytes = 0;
		channelText(bytes);
		if(bytes < chosenBytes) chosenBytes = bytes, chosen = g;
		if(bytes + headerBytes <= AramForSong * 2 / 5) break;
	}
	grid = chosen;
	place();
	allocate();
	channelText(sequenceBytes);
	const size_t songBytes = sequenceBytes + headerBytes;
	if(dropped || cut)
		Warn(warnings, "AMK: more than 8 notes at once; " + std::to_string(cut) + " notes cut short and " + std::to_string(dropped) + " dropped.");
	if(grid > 1) Warn(warnings, "AMK: note times rounded to " + std::to_string(grid) + " engine ticks to fit ARAM.");
	if(songBytes + 1024 > AramForSong)
		throw std::runtime_error("AMK: the song's sequence needs about " + std::to_string(songBytes) + " bytes; a song has " + std::to_string(AramForSong) +
			" bytes of ARAM for it and its samples.");

	// Sample rates: the bank's, at most 32 kHz, low enough for the highest
	// pitch; --fit lowers them all until the samples fit beside the song.
	const size_t sampleBudget = AramForSong - songBytes;
	double factor = 1.0;
	for(int pass = 0;; ++pass)
	{
		size_t total = 0;
		for(auto &[src, s] : samples)
		{
			PlanSample(s, std::max(500.0, wanted[src] * factor));
			total += s.brr.size();
		}
		if(total <= sampleBudget) break;
		if(!options.fit)
			throw std::runtime_error("AMK: the samples (" + std::to_string(total) + " bytes) and song (about " + std::to_string(songBytes) + ") do not fit the " +
				std::to_string(AramForSong) + " bytes of ARAM a song has; --fit lowers the sample rates.");
		if(pass > 40) throw std::runtime_error("AMK: the song does not fit ARAM even with its samples at 500 Hz.");
		factor *= std::clamp(double(sampleBudget) / total * 0.98, 0.5, 0.99);
	}
	if(factor < 1.0) Warn(warnings, "AMK: sample rates lowered to " + std::to_string(static_cast<int>(std::lround(factor * 100))) + "% to fit ARAM.");

	planPitch();
	warnPitch();
	const std::string channels = channelText(sequenceBytes);

	// The text: header, samples, instruments, channels.
	const std::string stem = output.stem().string();
	std::string mml = "#amk 2\n\n#spc\n{\n\t#title \"" + stem + "\"\n}\n\n#path \"" + stem + "\"\n\n#samples\n{\n\t#optimized\n";
	int fileNumber = 0;
	for(auto &[src, s] : samples)
	{
		char prefix[8];
		std::snprintf(prefix, sizeof(prefix), "%02d", fileNumber++);
		const std::string name = SafeName(src->name);
		s.file = std::string(prefix) + (name.empty() ? "" : "_" + name) + ".brr";
		mml += "\t\"" + s.file + "\"\n";
	}
	mml += "}\n\n#instruments\n{\n";
	std::vector<const Instrument *> ordered(instruments.size());
	for(const auto &[z, ins] : instruments) ordered[ins.index] = &ins;
	for(const auto *ins : ordered)
		mml += "\t\"" + ins->sample->file + "\" " + Hex(ins->env.adsr1) + " " + Hex(ins->env.adsr2) + " $7F " + Hex(ins->tuning >> 8) + " " + Hex(ins->tuning) + " ; @" +
			std::to_string(30 + ins->index) + "\n";
	mml += "}\n\n";
	mml += channels;

	std::vector<Output> files{{output, mml}};
	const auto folder = output.parent_path() / stem;
	size_t brrBytes = 0;
	for(const auto &[src, s] : samples)
	{
		const uint16_t loopOffset = static_cast<uint16_t>(s.loopBlock >= 0 ? s.loopBlock * 9 : 0);
		std::string data;
		data += static_cast<char>(loopOffset & 0xFF);
		data += static_cast<char>(loopOffset >> 8);
		data += s.brr;
		brrBytes += s.brr.size();
		files.push_back({folder / s.file, data});
	}
	for(const auto &w : warnings) std::cerr << "Warning: " << w << '\n';
	size_t used = 0;
	for(const auto &vo : voices) used += vo.notes.empty() ? 0 : 1;
	std::cerr << "AddMusicK: " << song.tracks.size() << " MIDI channels on " << used << " voices, " << instruments.size() << " instruments, sequence about " << songBytes
			  << " bytes, " << samples.size() << " BRR samples (" << brrBytes << " bytes).\n";
	return files;
}
}  // namespace conv
