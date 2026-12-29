// Sega Dreamcast Manatee sound driver data from MIDI plus an SF2/DLS bank:
// an MSB (sequence bank) with one MSD sequence, an MPB (program bank) of
// AICA splits and tones, and an MLT (multi-unit file) that holds both for
// the driver's sound memory (SMSB bank 0 at 0x18000, SMPB bank 0 after it).
// Layouts follow dakrk/manatools (msd.cpp, mpb.cpp, mlt.cpp) and the units
// in Manatee DSF sets: MSD events carry the wait after them (step), notes
// their gate; the resolution field is 65536 / ticks a quarter (512 is
// exact), tempos are milliseconds a quarter. Tones: Yamaha 4-bit ADPCM (the
// AICA's, default), PCM8 or PCM16. The driver plays every tone at 44100 Hz
// at its split's base note and moves in whole semitones (it ignores OCT/FNS
// and the fine tune; measured with bin/curves.py), so each tone is resampled
// to land the zone's pitch on a whole base note.
#include "seq_model.h"
#include "seq_out.h"
#include "console_codecs.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <map>
#include <tuple>
#include <stdexcept>

namespace conv
{
namespace
{
constexpr int Resolution = 512;  // ticks a quarter note: the header's 65536 / 512 = 128 is exact
constexpr int MaxPrograms = 128, MaxSplits = 127;
constexpr size_t MaxPoints = 65534;  // loop points are 16-bit; 65535 means "unused"
constexpr uint32_t AicaBase = 0x18000, AicaMax = 0x200000;

void Put8(std::string &s, int v) { s.push_back(static_cast<char>(v & 0xFF)); }
void Le16(std::string &s, unsigned v)
{
	Put8(s, v);
	Put8(s, v >> 8);
}
void Le32(std::string &s, uint32_t v)
{
	Le16(s, v & 0xFFFF);
	Le16(s, v >> 16);
}
void SetLe32(std::string &s, size_t at, uint32_t v)
{
	for(int i = 0; i < 4; ++i) s[at + i] = static_cast<char>(v >> (8 * i));
}
void Be16(std::string &s, unsigned v)
{
	Put8(s, v >> 8);
	Put8(s, v);
}
void Align(std::string &s, size_t n)
{
	while(s.size() % n) s.push_back('\0');
}

// ------------------------------------------------ AICA envelope (manatools' aica.hpp tables)
constexpr double AttackMs[64] = {-1, -1, 8100.0, 6900.0, 6000.0, 4800.0, 4000.0, 3400.0, 3000.0, 2400.0, 2000.0, 1700.0, 1500.0, 1200.0, 1000.0, 860.0, 760.0,
	600.0, 500.0, 430.0, 380.0, 300.0, 250.0, 220.0, 190.0, 150.0, 130.0, 110.0, 95.0, 76.0, 63.0, 55.0, 47.0, 38.0, 31.0, 27.0, 24.0, 19.0, 15.0, 13.0, 12.0, 9.4,
	7.9, 6.8, 6.0, 4.7, 3.8, 3.4, 3.0, 2.4, 2.0, 1.8, 1.6, 1.3, 1.1, 0.93, 0.85, 0.65, 0.53, 0.44, 0.40, 0.35, 0.0, 0.0};
constexpr double FallMs[64] = {-1, -1, 118200.0, 101300.0, 88600.0, 70900.0, 59100.0, 50700.0, 44300.0, 35500.0, 29600.0, 25300.0, 22200.0, 17700.0, 14800.0,
	12700.0, 11100.0, 8900.0, 7400.0, 6300.0, 5500.0, 4400.0, 3700.0, 3200.0, 2800.0, 2200.0, 1800.0, 1600.0, 1400.0, 1100.0, 920.0, 790.0, 690.0, 550.0, 460.0,
	390.0, 340.0, 270.0, 230.0, 200.0, 170.0, 140.0, 110.0, 98.0, 85.0, 68.0, 57.0, 49.0, 43.0, 34.0, 28.0, 25.0, 22.0, 18.0, 14.0, 12.0, 11.0, 8.5, 7.1, 6.1, 5.4, 4.3,
	3.6, 3.1};

// The register (0-31) whose time (with key rate scaling off: the table at
// twice the rate) is closest on a log scale; 0 never moves.
int ClosestRate(const double (&table)[64], double ms)
{
	if(ms <= 0) return 31;
	int best = 1;
	double cost = 1e300;
	for(int r = 1; r < 32; ++r)
	{
		const double t = table[2 * r];
		if(t < 0) continue;
		const double c = std::abs(std::log((t + 0.1) / (ms + 0.1)));
		if(c < cost) cost = c, best = r;
	}
	return best;
}
double ZoneMs(double timecents) { return timecents <= -12000 ? 0.0 : TimecentsToMs(timecents); }
// Zone attenuation as the AICA's TL: 0.375 dB a step (measured: TL 127 is
// 47.9 dB down through bin/mltplay.py).
int CbToTl(double cb) { return cb <= 0 ? 0 : std::clamp(static_cast<int>(std::lround(cb * 0.1 / 0.375)), 0, 255); }

// ------------------------------------------------ levels (measured: bin/curves.py through bin/mltplay.py)
// The velocity curve's value attenuates 0.75 dB a step below 127, so the
// table gives General MIDI's 40 log10(v / 127).
int VelocityLevel(int v) { return v <= 0 ? 0 : std::clamp(static_cast<int>(std::lround(127.0 + 40.0 * std::log10(v / 127.0) / 0.75)), 0, 127); }
// CC7 and CC11 follow 60 log10(v / 127): General MIDI's square is the 2/3 power.
int ControllerLevel(int v) { return std::clamp(static_cast<int>(std::lround(127.0 * std::pow(std::clamp(v, 0, 127) / 127.0, 2.0 / 3.0))), 0, 127); }
// CC10 drops the far side 3 dB a step (15 steps): General MIDI's constant
// power pan as the same left/right balance.
int DriverPan(int p)
{
	p = std::clamp(p, 0, 127);
	if(p == 64) return 64;
	const double theta = p / 127.0 * 1.5707963267948966;
	const double db = std::abs(20.0 * std::log10(std::max(1e-6, std::cos(theta)) / std::max(1e-6, std::sin(theta))));
	const double steps = std::min(15.0, db / 3.0);
	return p < 64 ? std::clamp(static_cast<int>(std::lround(64 - steps * 64 / 15)), 0, 64) : std::clamp(static_cast<int>(std::lround(64 + steps * 63 / 15)), 64, 127);
}

// ------------------------------------------------ Yamaha ADPCM (manatools' yadpcm.cpp, from superctr's)
struct Adpcm
{
	int history = 0, stepSize = 127;
	void Step(int code)
	{
		static const int stepTable[8] = {230, 230, 230, 230, 307, 409, 512, 614};
		const int delta = code & 7;
		const int diff = std::clamp(((1 + (delta << 1)) * stepSize) >> 3, 0, 32767);
		const int value = code & 8 ? history - diff : history + diff;
		stepSize = std::clamp((stepTable[delta] * stepSize) >> 8, 127, 24576);
		history = std::clamp(value, -32768, 32767);
	}
	std::string Encode(const std::vector<int16_t> &pcm)
	{
		std::string out;
		int low = 0;
		for(size_t i = 0; i < pcm.size(); ++i)
		{
			const int step = (pcm[i] & -8) - history;
			int code = std::clamp(static_cast<int>((int64_t(std::abs(step)) << 16) / (int64_t(stepSize) << 14)), 0, 7);
			if(step < 0) code |= 8;
			if(i & 1)
				Put8(out, low | code << 4);
			else
				low = code;
			Step(code);
		}
		if(pcm.size() & 1) Put8(out, low);
		return out;
	}
};

// ------------------------------------------------ tones
struct Tone
{
	const BankSample *source = nullptr;
	double ratio = 1;  // output points per source point
	std::vector<int16_t> pcm;
	uint32_t loopStart = 0, loopEnd = 0;
	bool looped = false;
	uint32_t offset = 0;  // in the MPB
	std::string data;
};

bool IsLooped(const BankSample &s) { return s.looped && s.loopEnd > s.loopStart + 1 && s.loopEnd <= s.pcm.size(); }
size_t PlayedPoints(const BankSample &s) { return IsLooped(s) ? s.loopEnd : s.pcm.size(); }

// The sample resampled by the tone's ratio. A short loop is repeated (up
// to 2048 points) until its resampled length is close to whole points, as
// a rounded loop length detunes the loop.
void PlanTone(Tone &t)
{
	const auto &s = *t.source;
	t.looped = IsLooped(s);
	if(!t.looped)
	{
		const size_t end = s.pcm.size();
		const size_t n = std::clamp<size_t>(static_cast<size_t>(std::lround(end * t.ratio)), 2, MaxPoints);
		t.pcm = std::abs(t.ratio - 1.0) < 1e-9 && n == end ? std::vector<int16_t>(s.pcm.begin(), s.pcm.end()) : ResampleOneShot(s.pcm, end, n);
		t.loopStart = 0;
		t.loopEnd = static_cast<uint32_t>(t.pcm.size());
		return;
	}
	const size_t length = s.loopEnd - s.loopStart;
	size_t repeats = 1;
	double bestError = 1e300;
	for(size_t r = 1; r == 1 || (r * length * t.ratio <= 2048 && s.loopStart * t.ratio + r * length * t.ratio <= MaxPoints); ++r)
	{
		const double exact = r * length * t.ratio;
		const double error = std::abs(std::round(exact) - exact) / exact;
		if(error < bestError - 1e-12) bestError = error, repeats = r;
		if(error < 0.0001) break;  // within 0.2 cents
	}
	std::vector<int16_t> source(s.pcm.begin(), s.pcm.begin() + s.loopStart);
	for(size_t r = 0; r < repeats; ++r) source.insert(source.end(), s.pcm.begin() + s.loopStart, s.pcm.begin() + s.loopEnd);
	const size_t loopEnd = source.size();
	std::vector<int16_t> attack, body;
	const size_t loopOut = std::max<size_t>(8, static_cast<size_t>(std::lround(repeats * length * t.ratio)));
	if(std::abs(t.ratio - 1.0) < 1e-9)
	{
		attack.assign(source.begin(), source.begin() + s.loopStart);
		body.assign(source.begin() + s.loopStart, source.end());
	} else
		std::tie(attack, body) = ResampleLooped(source, s.loopStart, loopEnd, static_cast<size_t>(std::lround(s.loopStart * double(loopOut) / (repeats * length))), loopOut);
	t.pcm = attack;
	t.pcm.insert(t.pcm.end(), body.begin(), body.end());
	t.loopStart = static_cast<uint32_t>(attack.size());
	t.loopEnd = static_cast<uint32_t>(t.pcm.size());
}

struct Split
{
	int lo, hi;
	const BankZone *zone;
	Tone *tone;
	int base;  // the key the tone plays at 44100 Hz
};

// The base note and resampling ratio for a zone root (fractional key) at a
// sample rate: the source plays at its root at 44100 Hz once resampled by
// 2^((root + 12 log2(44100 / rate) - base) / 12). The driver plays a key 24
// or more semitones above the base an octave too high (measured with
// bin/curves.py; 75 below is still right), so the base is at least the
// split's top key plus its bend range less 23. Long samples move the base
// up whole semitones to fit the 16-bit loop points.
std::pair<int, double> PlanPitch(const BankSample &s, double root, int topKey, std::vector<std::string> &warnings)
{
	const double effective = root + 12.0 * std::log2(44100.0 / std::max(1.0, double(s.rate)));
	int base = std::clamp(std::max(static_cast<int>(std::lround(effective)), topKey - 23), 0, 127);
	auto ratio = [&] { return std::pow(2.0, (effective - base) / 12.0); };
	while(base < 127 && PlayedPoints(s) * ratio() > MaxPoints) ++base;
	if(PlayedPoints(s) * ratio() > MaxPoints)
	{
		Warn(warnings, "MPB: a sample is too long for its pitch; it plays out of tune.");
		return {base, double(MaxPoints) / PlayedPoints(s)};
	}
	return {base, ratio()};
}
}  // namespace

std::string YamahaAdpcm(const std::vector<int16_t> &pcm) { return Adpcm{}.Encode(pcm); }

std::vector<Output> WriteManatee(const std::string &midiData, const std::string &bankData, const std::filesystem::path &output, const SeqOptions &options)
{
	std::vector<std::string> warnings;
	const auto midi = ReadMidi(midiData, warnings);
	const auto bank = ReadSoundBank(bankData, warnings);
	const auto song = TrackSong(midi, 16, warnings);
	const std::string encoding = options.encoding.empty() ? "adpcm" : options.encoding;
	const double attenScale = bank.dls ? 1.0 : 0.4;

	// Programs: a song program each; melodic key runs with one zone, drum
	// keys a split each.
	std::map<std::pair<const BankSample *, long>, Tone> tones;  // by sample and ratio (millionths)
	std::vector<std::vector<Split>> programs(std::min<size_t>(song.programs.size(), MaxPrograms));
	if(song.programs.size() > MaxPrograms) Warn(warnings, "MPB: the song plays more than 128 instruments; the rest are silent.");
	for(size_t p = 0; p < programs.size(); ++p)
	{
		const auto &prog = song.programs[p];
		const BankInstrument *ins = FindInstrument(bank, prog.drum ? 128 : prog.bank, prog.program, prog.drum, warnings);
		if(!ins) continue;
		auto &splits = programs[p];
		for(int k : prog.notes)
		{
			const BankZone *z = ZoneFor(*ins, k);
			if(!z || z->sample < 0) continue;
			if(!prog.drum && !splits.empty() && splits.back().zone == z)
			{
				splits.back().hi = k;
				continue;
			}
			splits.push_back({k, k, z, nullptr, 0});
		}
		if(splits.size() > MaxSplits)
		{
			Warn(warnings, "MPB: an instrument needs more than 127 splits; the highest keys are dropped.");
			splits.resize(MaxSplits);
		}
		for(auto &s : splits)
		{
			const BankSample &sample = bank.samples[s.zone->sample];
			double ratio;
			std::tie(s.base, ratio) = PlanPitch(sample, RootAt(*s.zone, prog.drum ? s.lo : (s.lo + s.hi) / 2.0), s.hi + std::clamp(prog.bendRange, 0, 24), warnings);
			auto &t = tones[{&sample, std::lround(ratio * 1e6)}];
			t.source = &sample;
			t.ratio = ratio;
			s.tone = &t;
		}
	}
	if(tones.empty()) throw std::runtime_error("Nothing in the song can be played with its sound bank.");
	for(auto &[src, t] : tones)
	{
		PlanTone(t);
		if(encoding == "pcm16")
			for(auto v : t.pcm) Le16(t.data, static_cast<uint16_t>(v));
		else if(encoding == "pcm8")
			for(auto v : t.pcm) Put8(t.data, std::clamp((v + 128) >> 8, -128, 127));
		else
			t.data = Adpcm().Encode(t.pcm);
	}

	// MPB (manatools' Bank::save, version 2).
	constexpr int mpbVersion = 2;
	std::string mpb = "SMPB";
	Le32(mpb, mpbVersion);
	Le32(mpb, 0);  // file size, below
	Le32(mpb, 0);
	const size_t programsPtrAt = mpb.size();
	Le32(mpb, 0);
	Le32(mpb, static_cast<uint32_t>(programs.size()));
	const size_t velocitiesPtrAt = mpb.size();
	Le32(mpb, 0);
	Le32(mpb, 1);
	const size_t unk1PtrAt = mpb.size();
	Le32(mpb, 0);
	Le32(mpb, 1);
	const size_t unk2PtrAt = mpb.size();
	Le32(mpb, 0);
	Le32(mpb, 1);
	SetLe32(mpb, programsPtrAt, static_cast<uint32_t>(mpb.size()));
	const size_t programTable = mpb.size();
	mpb.append(4 * programs.size(), '\0');
	SetLe32(mpb, velocitiesPtrAt, static_cast<uint32_t>(mpb.size()));
	for(int v = 0; v < 128; ++v) Put8(mpb, VelocityLevel(v));  // velocity curve 0
	SetLe32(mpb, unk1PtrAt, static_cast<uint32_t>(mpb.size()));
	Le32(mpb, 0x00800000);
	Le32(mpb, 0x00800080);
	Le32(mpb, 0x00000080);
	SetLe32(mpb, unk2PtrAt, static_cast<uint32_t>(mpb.size()));
	Le32(mpb, 0);
	std::vector<std::pair<size_t, Tone *>> tonePointers;  // (split offset, tone)
	for(size_t p = 0; p < programs.size(); ++p)
	{
		SetLe32(mpb, programTable + 4 * p, static_cast<uint32_t>(mpb.size()));
		const size_t layerTable = mpb.size();
		mpb.append(4 * 4 + 8, '\0');
		const auto &splits = programs[p];
		if(splits.empty()) continue;
		SetLe32(mpb, layerTable, static_cast<uint32_t>(mpb.size()));
		Le32(mpb, static_cast<uint32_t>(splits.size()));
		const size_t splitsPtrAt = mpb.size();
		Le32(mpb, 0);
		Le16(mpb, 0);  // delay
		Le16(mpb, 0);
		const int bend = std::clamp(song.programs[p].bendRange, 0, 24);
		Put8(mpb, bend);
		Put8(mpb, bend);
		Le16(mpb, 0);
		SetLe32(mpb, splitsPtrAt, static_cast<uint32_t>(mpb.size()));
		for(const auto &s : splits)
		{
			const auto &z = *s.zone;
			const auto &t = *s.tone;
			tonePointers.emplace_back(mpb.size(), s.tone);
			Put8(mpb, 0);  // tone pointer bits 16-22 (and 0x80 for PCM8), below
			Put8(mpb, (encoding == "adpcm" ? 1 : 0) | (t.looped ? 2 : 0));
			Le16(mpb, 0);
			Le16(mpb, t.loopStart);
			Le16(mpb, t.loopEnd);
			const int ar = ClosestRate(AttackMs, ZoneMs(z.attack)), d1r = ClosestRate(FallMs, ZoneMs(z.decay)), rr = ClosestRate(FallMs, ZoneMs(z.release));
			const int dl = z.sustain <= 0 ? 0 : z.sustain >= 1000 ? 31 : std::min(31, static_cast<int>(z.sustain / 32.0));
			Le32(mpb, static_cast<uint32_t>(ar | d1r << 6 | 0 << 11 | rr << 16 | dl << 21 | 0xF << 26));  // D2R 0, KRS 15 (off)
			Le16(mpb, 0);  // OCT/FNS: the driver sets the pitch from the base note
			Le16(mpb, 0);  // LFO off
			Put8(mpb, 0);  // FX send off
			Put8(mpb, 0);
			const int pan = std::clamp(static_cast<int>(std::lround(z.pan * 15 / 500.0)), -15, 15);
			Put8(mpb, mpbVersion >= 2 ? (pan >= 0 ? pan + 32 : 16 - pan) : (pan >= 0 ? pan : 16 - pan));
			Put8(mpb, 15);  // direct level
			Put8(mpb, 4 | 1 << 5);  // resonance 4, filter off
			Put8(mpb, CbToTl(std::max(0.0, z.attenuation * attenScale)));  // stored as the AICA's TL (manatools keeps its complement)
			for(int i = 0; i < 5; ++i) Le16(mpb, 8184);
			for(int i = 0; i < 4; ++i) Put8(mpb, 25);
			Put8(mpb, s.lo);
			Put8(mpb, s.hi);
			Put8(mpb, s.base);
			Put8(mpb, 0);  // fine tune
			Le16(mpb, 0xFFFF);
			Put8(mpb, 0);  // velocity curve 0
			Put8(mpb, 1);
			Put8(mpb, 127);
			Put8(mpb, 0);  // not drum mode (no exclusive groups)
			Put8(mpb, 0);
			Put8(mpb, 0);
		}
	}
	for(auto &[src, t] : tones)
	{
		t.offset = static_cast<uint32_t>(mpb.size());
		if(t.offset > 0x7FFFFF) throw std::runtime_error("MPB: the tones reach past 8 MiB.");
		mpb += t.data;
		Align(mpb, 2);
	}
	for(const auto &[at, t] : tonePointers)
	{
		mpb[at] = static_cast<char>(((t->offset >> 16) & 0x7F) | (encoding == "pcm8" ? 0x80 : 0));
		mpb[at + 2] = static_cast<char>(t->offset);
		mpb[at + 3] = static_cast<char>(t->offset >> 8);
	}
	SetLe32(mpb, 8, static_cast<uint32_t>(mpb.size() + (mpbVersion >= 2 ? 8 : 4)));
	uint32_t checksum = 0;
	for(size_t i = 4; i < mpb.size(); ++i) checksum += static_cast<uint8_t>(mpb[i]);
	if(mpbVersion >= 2) Le32(mpb, checksum);
	mpb += "ENDB";
	Align(mpb, 32);

	// MSD: real time at whole-millisecond tempos, 512 ticks a quarter.
	std::vector<std::pair<uint64_t, uint32_t>> tempos{{0, song.tempo}};
	for(const auto &e : song.tracks.front())
		if(e.kind == TrackEvent::Tempo && e.tick > 0) tempos.emplace_back(e.tick, e.value);
	auto ms = [](uint32_t us) { return std::clamp(static_cast<int>(std::lround(us / 1000.0)), 1, 0xFFFF); };
	std::vector<double> segmentStart{0};
	auto ticksIn = [&](uint64_t from, uint64_t to, uint32_t us) { return double(to - from) / song.division * us / 1000.0 / ms(us) * Resolution; };
	for(size_t i = 1; i < tempos.size(); ++i) segmentStart.push_back(segmentStart.back() + ticksIn(tempos[i - 1].first, tempos[i].first, tempos[i - 1].second));
	auto at = [&](uint64_t tick) {
		size_t i = std::upper_bound(tempos.begin(), tempos.end(), tick, [](uint64_t v, const auto &p) { return v < p.first; }) - tempos.begin() - 1;
		return static_cast<uint32_t>(std::llround(segmentStart[i] + ticksIn(tempos[i].first, tick, tempos[i].second)));
	};
	struct Item
	{
		uint32_t tick;
		size_t track, index;
		const TrackEvent *e;
	};
	std::vector<Item> items;
	for(size_t t = 0; t < song.tracks.size(); ++t)
		for(size_t i = 0; i < song.tracks[t].size(); ++i) items.push_back({at(song.tracks[t][i].tick), t, i, &song.tracks[t][i]});
	std::stable_sort(items.begin(), items.end(), [](const Item &a, const Item &b) { return std::tie(a.tick, a.track, a.index) < std::tie(b.tick, b.track, b.index); });
	const bool loop = song.loopStart >= 0 && song.loopEnd > song.loopStart && at(song.loopEnd) > at(song.loopStart);
	const uint32_t loopStart = loop ? at(song.loopStart) : 0, loopEnd = loop ? at(song.loopEnd) : 0;
	// Messages are written with the wait after them, so each waits for the next.
	struct Message
	{
		uint32_t tick;
		std::string bytes;  // without the step
		int kind;           // 0 note (gate in front as extends), 1 with a step flag bit in byte 1, 2 tempo
		uint32_t gate = 0;
	};
	std::vector<Message> messages;
	auto channelMessage = [&](uint32_t tick, int status, int a, int b, bool two) {
		std::string m;
		Put8(m, status);
		Put8(m, a);
		if(two) Put8(m, b);
		messages.push_back({tick, m, 1});
	};
	for(int ch = 0; ch < static_cast<int>(song.tracks.size()); ++ch)
	{
		channelMessage(0, 0xB0 | ch, 32, 0, true);  // program bank 0
		channelMessage(0, 0xB0 | ch, 7, ControllerLevel(100), true);  // General MIDI's starting volume
	}
	struct State
	{
		int program = -1, volume = 100, expression = 127, pan = 64, bend = 64;
	};
	std::vector<State> state(song.tracks.size());
	bool labelled = false;
	uint32_t endTick = 0;
	for(const auto &item : items)
	{
		if(loop && item.tick >= loopEnd) break;
		if(loop && !labelled && item.tick >= loopStart)
		{
			messages.push_back({loopStart, std::string(1, '\x82') + std::string(1, '\0'), 1});
			labelled = true;
			for(size_t c = 0; c < state.size(); ++c)
			{
				const int ch = static_cast<int>(c);
				if(state[c].program >= 0) channelMessage(loopStart, 0xC0 | ch, state[c].program, 0, false);
				channelMessage(loopStart, 0xB0 | ch, 7, ControllerLevel(state[c].volume), true);
				channelMessage(loopStart, 0xB0 | ch, 11, ControllerLevel(state[c].expression), true);
				channelMessage(loopStart, 0xB0 | ch, 10, DriverPan(state[c].pan), true);
				channelMessage(loopStart, 0xE0 | ch, state[c].bend, 0, false);
			}
		}
		const auto &e = *item.e;
		const int ch = static_cast<int>(item.track);
		auto &s = state[item.track];
		switch(e.kind)
		{
		case TrackEvent::Note:
		{
			if(e.a < 0 || e.a > 127) break;
			uint32_t stop = at(uint64_t(e.tick) + e.length);
			if(loop) stop = std::min(stop, loopEnd);
			std::string m;
			Put8(m, ch);
			Put8(m, e.a);
			Put8(m, std::clamp(e.b, 1, 127));
			messages.push_back({item.tick, m, 0, std::max<uint32_t>(1, stop > item.tick ? stop - item.tick : 1)});
			endTick = std::max(endTick, stop);
			break;
		}
		case TrackEvent::Program:
			if(e.a < MaxPrograms) channelMessage(item.tick, 0xC0 | ch, s.program = e.a, 0, false);
			break;
		case TrackEvent::Volume:
			channelMessage(item.tick, 0xB0 | ch, 7, ControllerLevel(s.volume = std::clamp(e.a, 0, 127)), true);
			break;
		case TrackEvent::Expression:
			channelMessage(item.tick, 0xB0 | ch, 11, ControllerLevel(s.expression = std::clamp(e.a, 0, 127)), true);
			break;
		case TrackEvent::Pan:
			channelMessage(item.tick, 0xB0 | ch, 10, DriverPan(s.pan = std::clamp(e.a, 0, 127)), true);
			break;
		case TrackEvent::Bend:
			channelMessage(item.tick, 0xE0 | ch, s.bend = std::clamp((e.a + 8192) >> 7, 0, 127), 0, false);
			break;
		case TrackEvent::BendRange:
			break;  // the layer's bend range
		case TrackEvent::Tempo:
		{
			std::string m;
			Put8(m, 0x84);
			Be16(m, ms(e.value));
			messages.push_back({item.tick, m, 2});
			break;
		}
		}
		endTick = std::max(endTick, item.tick);
	}
	if(loop)
	{
		if(!labelled) messages.push_back({loopStart, std::string("\x82\0", 2), 1});
		messages.push_back({loopEnd, std::string("\x82\0", 2), 1});
		endTick = loopEnd;
	}
	std::stable_sort(messages.begin(), messages.end(), [](const Message &a, const Message &b) { return a.tick < b.tick; });
	std::string msd = "SMSD";
	Le32(msd, 65536 / Resolution);
	Le32(msd, static_cast<uint32_t>(ms(song.tempo)));
	for(size_t i = 0; i < messages.size(); ++i)
	{
		const auto &m = messages[i];
		uint32_t step = (i + 1 < messages.size() ? messages[i + 1].tick : endTick) - m.tick;
		// Extends for long gates and steps go in front of the message.
		uint32_t gate = m.gate;
		if(m.kind == 0)
			for(auto [code, size] : {std::pair{0x8B, 0x2000u}, {0x8A, 0x1000u}, {0x89, 0x800u}, {0x88, 0x200u}})
				while(gate > 0xFFFF && gate >= size)
				{
					Put8(msd, code);
					gate -= size;
				}
		// Bends take no wide step in the driver (one desyncs the channel:
		// measured with crash-09's bass), and Sega's sequences never give any
		// message one, so one-data-byte messages, like tempos, get extends.
		const int kindBits = static_cast<uint8_t>(m.bytes[0]) & 0xF0;
		const bool narrow = m.kind == 2 || (m.kind == 1 && (kindBits == 0xC0 || kindBits == 0xD0 || kindBits == 0xE0));
		const uint32_t stepLimit = narrow ? 0xFF : 0xFFFF;
		for(auto [code, size] : {std::pair{0x8F, 0x1000u}, {0x8E, 0x800u}, {0x8D, 0x200u}, {0x8C, 0x100u}})
			while(step > stepLimit && step >= size)
			{
				Put8(msd, code);
				step -= size;
			}
		const bool wide = step > 0xFF;
		std::string b = m.bytes;
		if(m.kind == 0)
		{
			const int gateBytes = gate > 0xFFFFFF ? 4 : gate > 0xFFFF ? 3 : gate > 0xFF ? 2 : 1;
			b[0] = static_cast<char>((b[0] & 0x0F) | (gateBytes - 1) << 5 | (wide ? 0x10 : 0));
			msd += b;
			for(int k = gateBytes - 1; k >= 0; --k) Put8(msd, gate >> (8 * k));
		} else if(m.kind == 1)
		{
			if(wide) b[1] = static_cast<char>(b[1] | 0x80);
			msd += b;
		} else
			msd += b;
		if(m.kind == 2)
			Put8(msd, step);
		else if(wide)
			Be16(msd, step);
		else
			Put8(msd, step);
	}
	Put8(msd, 0x83);
	Align(msd, 2);
	msd += "ENDD";
	Align(msd, 4);

	// MSB (version 1 as in the DSF sets: sequences, then "ENDB").
	std::string msb = "SMSB";
	Le32(msb, 1);
	Le32(msb, 0);
	Le32(msb, 1);
	Le32(msb, 0x14);
	Align(msb, 4);
	SetLe32(msb, 16, static_cast<uint32_t>(msb.size()));
	msb += msd;
	msb += "ENDB";
	SetLe32(msb, 8, static_cast<uint32_t>(msb.size()));
	Align(msb, 32);

	// MLT: the two units, SMSB bank 0 then SMPB bank 0 (32-byte aligned).
	const uint32_t msbAt = AicaBase, mpbAt = (msbAt + static_cast<uint32_t>(msb.size()) + 31) & ~31u;
	if(mpbAt + mpb.size() > AicaMax) Warn(warnings, "MLT: the units do not fit the AICA's 2 MiB above 0x18000.");
	std::string mlt = "SMLT";
	Le32(mlt, 1);
	Le32(mlt, 2);
	for(int i = 0; i < 5; ++i) Le32(mlt, 0xFFFFFFFF);
	const size_t unitsAt = mlt.size();
	mlt.append(2 * 32, '\0');
	auto unit = [&](int i, const char *type, uint32_t aica, const std::string &data) {
		const size_t u = unitsAt + 32 * i;
		std::copy(type, type + 4, mlt.begin() + u);
		SetLe32(mlt, u + 8, aica);
		SetLe32(mlt, u + 12, static_cast<uint32_t>((data.size() + 31) & ~31u));
		SetLe32(mlt, u + 16, static_cast<uint32_t>(mlt.size()));
		SetLe32(mlt, u + 20, static_cast<uint32_t>(data.size()));
		mlt += data;
	};
	unit(0, "SMSB", msbAt, msb);
	unit(1, "SMPB", mpbAt, mpb);
	Align(mlt, 32);

	for(const auto &w : warnings) std::cerr << "Warning: " << w << '\n';
	size_t splitCount = 0;
	for(const auto &p : programs) splitCount += p.size();
	std::cerr << "Manatee: " << song.tracks.size() << " channels, " << programs.size() << " programs, " << splitCount << " splits, " << tones.size() << " " << encoding
			  << " tones; MSB " << msb.size() << " bytes, MPB " << mpb.size() << " bytes.\n";
	auto base = output;
	return {{output, mlt}, {base.replace_extension(".msb"), msb}, {base.replace_extension(".mpb"), mpb}};
}
}  // namespace conv
