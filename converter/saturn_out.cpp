// Sega Saturn SEQ, TON and MAP for the SGL sound driver (SDDRVS) from MIDI
// plus an SF2/DLS bank: John-Spier/mid2seq (the SEQ commands, tempo track,
// tone bank 1 on every channel, timebase 24-960) and sf2ton (TON layout,
// SCSP envelope tables, sample rate folded into base note and fine tune,
// the MAP after SGL's bank 0 defaults) in one step, with the song's own
// program numbering. The driver's behaviour was measured by playing test
// files with the SGL driver of an SSF set through Highly Theoretical
// (bin/satexp.py): velocity (through the VL table) and channel volume
// multiply into one level that is linear in TL steps (0.375 dB), CC7 and
// CC11 are the same control, CC10 attenuates the far side in 3 dB steps, the
// layer's own pan is not used, 0x82 marks a loop start and jumps back to it.
#include "seq_model.h"
#include "seq_out.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>

namespace conv
{
namespace
{
constexpr double ScspRate = 44100;  // a layer plays its sample at this rate at its base note
constexpr int MaxVoices = 128, MaxLayers = 128;
constexpr size_t MaxPoints = 0xFFFF;  // LSA/LEA are 16-bit sample counts
constexpr size_t SmallSample = 2048;
constexpr double MaxAttenuation = 95.625;  // dB: TL 255
// SGL's sound RAM: bank 0 defaults from BOOTSND.MAP, user data (bank 1)
// after them, the PCM stream buffer at the top kept free (sf2ton's defaults).
constexpr uint32_t SglDspRam = 0x00C000, SglDspRamSize = 0x010040, SglDspProg = 0x01C040, SglDspProgSize = 0x000540;
constexpr uint32_t SglSeq0 = 0x024580, SglSeq0Size = 0x00016E, SglTone0 = 0x0246EE, SglTone0Size = 0x0088EC;
constexpr uint32_t Bank1Base = 0x02CFDC, PcmStreamBuffer = 0x078000;

void Put8(std::string &s, int v) { s.push_back(static_cast<char>(v & 0xFF)); }
void Put16(std::string &s, unsigned v)
{
	Put8(s, v >> 8);
	Put8(s, v);
}
void Put24(std::string &s, uint32_t v)
{
	Put8(s, v >> 16);
	Put16(s, v & 0xFFFF);
}
void Put32(std::string &s, uint32_t v)
{
	Put16(s, v >> 16);
	Put16(s, v & 0xFFFF);
}

// ------------------------------------------------ levels
// The driver's level is (velocity level + 1) * (volume + 1) * (256 - TL)
// scaled to 0-255 and used as an attenuation of 0.375 dB a step: a volume
// or velocity level of v alone attenuates by (127 - v) * 0.75 dB.
int SaturnLevel(double db) { return std::clamp(static_cast<int>(std::lround(128.0 * (1.0 - db / MaxAttenuation))) - 1, 0, 127); }
double MidiDb(int v) { return v <= 0 ? 1000.0 : -40.0 * std::log10(v / 127.0); }  // squared, as General MIDI synths
// CC10: General MIDI's constant-power pan as the driver's balance (the far
// side down 3 dB a step, 15 steps between centre and either end).
int SaturnPan(int p)
{
	p = std::clamp(p, 0, 127);
	if(p == 64) return 64;
	const double theta = p / 127.0 * 1.5707963267948966;
	const double db = std::abs(20.0 * std::log10(std::max(1e-6, std::cos(theta)) / std::max(1e-6, std::sin(theta))));
	const double steps = std::min(15.0, db / 3.0);
	return p < 64 ? std::clamp(static_cast<int>(std::lround(64 - steps * 64 / 15)), 0, 64) : std::clamp(static_cast<int>(std::lround(64 + steps * 63 / 15)), 64, 127);
}
// The velocity level table: piecewise linear in four segments (rate, point,
// level ...), fitted to General MIDI's velocity curve under the driver's
// product (bin/satvl.py: within 2.2 dB from velocity 6 up; measured 64: -12.1
// dB, 32: -23.7, 16: -35.8 against 127).
constexpr uint8_t VelocityTable[10] = {1, 2, 50, 17, 21, 89, 19, 45, 106, 35};

// ------------------------------------------------ envelopes (sf2ton, MAME's SCSP tables)
constexpr double ArTimes[64] = {100000, 100000, 8100.0, 6900.0, 6000.0, 4800.0, 4000.0, 3400.0, 3000.0, 2400.0, 2000.0, 1700.0, 1500.0, 1200.0, 1000.0, 860.0,
	760.0, 600.0, 500.0, 430.0, 380.0, 300.0, 250.0, 220.0, 190.0, 150.0, 130.0, 110.0, 95.0, 76.0, 63.0, 55.0, 47.0, 38.0, 31.0, 27.0, 24.0, 19.0, 15.0, 13.0, 12.0,
	9.4, 7.9, 6.8, 6.0, 4.7, 3.8, 3.4, 3.0, 2.4, 2.0, 1.8, 1.6, 1.3, 1.1, 0.93, 0.85, 0.65, 0.53, 0.44, 0.40, 0.35, 0.0, 0.0};
constexpr double DrTimes[64] = {100000, 100000, 118200.0, 101300.0, 88600.0, 70900.0, 59100.0, 50700.0, 44300.0, 35500.0, 29600.0, 25300.0, 22200.0, 17700.0,
	14800.0, 12700.0, 11100.0, 8900.0, 7400.0, 6300.0, 5500.0, 4400.0, 3700.0, 3200.0, 2800.0, 2200.0, 1800.0, 1600.0, 1400.0, 1100.0, 920.0, 790.0, 690.0, 550.0,
	460.0, 390.0, 340.0, 270.0, 230.0, 200.0, 170.0, 140.0, 110.0, 98.0, 85.0, 68.0, 57.0, 49.0, 43.0, 34.0, 28.0, 25.0, 22.0, 18.0, 14.0, 12.0, 11.0, 8.5, 7.1, 6.1,
	5.4, 4.3, 3.6, 3.1};

double ZoneMs(double timecents) { return timecents <= -12000 ? 0.0 : TimecentsToMs(timecents); }
int MsToAr(double ms)
{
	if(ms <= 0) return 31;
	const double adjusted = ms / 0.625;  // as VGMTrans reads attack times
	int best = 2;
	for(int i = 2; i < 62; ++i)
		if(std::abs(ArTimes[i] - adjusted) < std::abs(ArTimes[best] - adjusted)) best = i;
	return std::clamp(best / 2, 2, 31);
}
int MsToDr(double ms)
{
	if(ms <= 0) return 31;
	if(ms > 100000) return 0;
	int best = 2;
	for(int i = 2; i < 64; ++i)
		if(std::abs(DrTimes[i] - ms) < std::abs(DrTimes[best] - ms)) best = i;
	return std::clamp(best / 2, 0, 31);
}
int SustainToDl(double cb) { return cb <= 0 ? 0 : cb >= 1000 ? 31 : std::min(31, static_cast<int>(cb / 32.0)); }
int CbToTl(double cb) { return cb <= 0 ? 0 : std::clamp(static_cast<int>(std::lround(cb * 0.1 / 0.375)), 0, 255); }

// ------------------------------------------------ samples
struct TonSample
{
	const BankSample *source = nullptr;
	double cap = 1e300;    // highest rate the layers allow (none: no limit)
	// The planned PCM: 16-bit values with the guard sample after LEA.
	std::vector<int16_t> pcm;
	uint32_t lsa = 0, lea = 0;
	bool looped = false;
	double rate = 0;
	uint32_t offset = 0;  // in the TON's PCM block
};

void FadeOut(std::vector<int16_t> &d, double rate)
{
	const size_t fade = std::min(d.size() / 4, std::max<size_t>(8, static_cast<size_t>(rate) * 4 / 1000));
	for(size_t i = 0; i < fade; ++i)
	{
		const size_t k = d.size() - fade + i;
		d[k] = static_cast<int16_t>(d[k] * double(fade - 1 - i) / fade);
	}
}

// The sample at no more than `cap` Hz and within the 16-bit loop end:
// loops resampled to a whole number of points (the rate follows them), a
// guard sample after LEA (the loop start, or 0 after a faded one-shot).
void PlanSample(TonSample &s, double cap)
{
	const auto &src = *s.source;
	const double limit = std::min(cap, s.cap);
	double r = std::min(1.0, limit / src.rate);
	s.looped = src.looped && src.loopEnd > src.loopStart + 1;
	const size_t end = s.looped ? src.loopEnd : src.pcm.size();
	if(end * r > MaxPoints) r = double(MaxPoints) / end;
	if(s.looped)
	{
		const size_t length = src.loopEnd - src.loopStart;
		size_t lr = length, ls = src.loopStart;
		std::vector<int16_t> attack, body;
		if(r < 0.9999)
		{
			lr = std::max<size_t>(8, static_cast<size_t>(std::floor(length * r)));
			r = double(lr) / length;
			ls = static_cast<size_t>(std::lround(src.loopStart * r));
			std::tie(attack, body) = ResampleLooped(src.pcm, src.loopStart, src.loopEnd, ls, lr);
		} else
		{
			r = 1.0;
			attack.assign(src.pcm.begin(), src.pcm.begin() + src.loopStart);
			body.assign(src.pcm.begin() + src.loopStart, src.pcm.begin() + src.loopEnd);
		}
		s.pcm = attack;
		s.pcm.insert(s.pcm.end(), body.begin(), body.end());
		s.pcm.push_back(body.front());
		s.lsa = static_cast<uint32_t>(attack.size());
		s.lea = static_cast<uint32_t>(attack.size() + body.size());
	} else
	{
		const size_t n = r < 0.9999 ? std::max<size_t>(2, static_cast<size_t>(end * r)) : end;
		r = double(n) / std::max<size_t>(1, end);
		s.pcm = n == end ? src.pcm : ResampleOneShot(src.pcm, end, n);
		s.pcm.resize(n);
		FadeOut(s.pcm, src.rate * r);
		s.pcm.push_back(0);
		s.lsa = 0;
		s.lea = static_cast<uint32_t>(n);
	}
	s.rate = src.rate * r;
}

size_t SampleBytes(const TonSample &s, bool pcm8) { return pcm8 ? (s.pcm.size() + 1) / 2 * 2 : 2 * s.pcm.size(); }

// ------------------------------------------------ TON
struct TonLayer
{
	int lo, hi;
	const BankZone *zone;
	TonSample *sample;
	double root;  // key at which the zone plays its sample at its own pitch
};
struct TonVoice
{
	int bend = 2;
	std::vector<TonLayer> layers;
};

std::string LayerBytes(const TonLayer &l, double attenScale, bool pcm8, uint32_t pcmBase, std::vector<std::string> &warnings)
{
	const auto &s = *l.sample;
	const auto &z = *l.zone;
	const double eff = l.root + 12.0 * std::log2(ScspRate / s.rate);
	int base = static_cast<int>(std::lround(eff));
	if(base < 0 || base > 127) Warn(warnings, "TON: a base note is out of range (the pitch is wrong) for sample '" + s.source->name + "'.");
	base = std::clamp(base, 0, 127);
	const int ft = std::clamp(static_cast<int>(std::lround((base - eff) * 100.0 * 128.0 / 50.0)), -128, 127);
	const uint32_t sa = pcmBase + s.offset;
	const int ar = MsToAr(ZoneMs(z.attack)), d1r = MsToDr(ZoneMs(z.decay)), dl = SustainToDl(z.sustain), rr = MsToDr(ZoneMs(z.release));
	std::string b(32, '\0');
	b[0] = static_cast<char>(l.lo);
	b[1] = static_cast<char>(l.hi);
	b[3] = static_cast<char>((s.looped ? 1 << 5 : 0) | (pcm8 ? 1 << 4 : 0) | ((sa >> 16) & 0xF));
	b[4] = static_cast<char>(sa >> 8);
	b[5] = static_cast<char>(sa);
	b[6] = static_cast<char>(s.lsa >> 8);
	b[7] = static_cast<char>(s.lsa);
	b[8] = static_cast<char>(s.lea >> 8);
	b[9] = static_cast<char>(s.lea);
	b[0x0A] = static_cast<char>((d1r >> 2) & 7);  // D2R 0
	b[0x0B] = static_cast<char>(((d1r & 3) << 6) | (ar & 0x1F));
	b[0x0C] = static_cast<char>(0xF << 2 | ((dl >> 3) & 3));  // KRS 15: no key rate scaling (SF2 envelopes do not follow the key)
	b[0x0D] = static_cast<char>(((dl & 7) << 5) | (rr & 0x1F));
	b[0x0F] = static_cast<char>(CbToTl(std::max(0.0, z.attenuation * attenScale)));
	b[0x18] = static_cast<char>(7 << 5);  // direct send at full level, centre
	b[0x19] = static_cast<char>(base);
	b[0x1A] = static_cast<char>(ft);
	return b;
}

// ------------------------------------------------ SEQ
class SeqData
{
public:
	std::string out;
	uint32_t last = 0;
	// Rests longer than a byte: 0x8D-0x8F (512, 2048, 4096 ticks) for any
	// event, then for a note the 256 bit of its control byte, else 0x8C.
	uint32_t Lead(uint32_t tick)
	{
		uint32_t delta = tick > last ? tick - last : 0;
		last = std::max(last, tick);
		for(auto [code, size] : {std::pair{0x8F, 0x1000u}, {0x8E, 0x800u}, {0x8D, 0x200u}})
			while(delta >= size)
			{
				Put8(out, code);
				delta -= size;
			}
		return delta;
	}
	void Event(uint32_t tick, std::initializer_list<int> bytes)
	{
		uint32_t delta = Lead(tick);
		while(delta >= 256)
		{
			Put8(out, 0x8C);
			delta -= 256;
		}
		for(int b : bytes) Put8(out, b);
		Put8(out, static_cast<int>(delta));
	}
	void Note(uint32_t tick, int ch, int key, int velocity, uint32_t gate)
	{
		uint32_t delta = Lead(tick);
		gate = std::max<uint32_t>(1, gate);
		for(auto [code, size] : {std::pair{0x8B, 0x2000u}, {0x8A, 0x1000u}, {0x89, 0x800u}, {0x88, 0x200u}})
			while(gate >= size)
			{
				Put8(out, code);
				gate -= size;
			}
		int control = ch;
		if(delta >= 256)
		{
			control |= 0x20;
			delta -= 256;
		}
		if(gate >= 256)
		{
			control |= 0x40;
			gate -= 256;
		}
		for(int b : {control, key, velocity, static_cast<int>(gate), static_cast<int>(delta)}) Put8(out, b);
	}
};

struct Scaled
{
	int shift = 0;  // > 0: ticks divided by 2^shift, < 0: multiplied
	uint32_t operator()(uint64_t t) const { return static_cast<uint32_t>(shift > 0 ? (t + (uint64_t(1) << (shift - 1))) >> shift : t << -shift); }
};
}  // namespace

std::vector<Output> WriteSaturnSeq(const std::string &midiData, const std::string &bankData, const std::filesystem::path &output, const SeqOptions &options)
{
	std::vector<std::string> warnings;
	const auto midi = ReadMidi(midiData, warnings);
	const auto bank = ReadSoundBank(bankData, warnings);
	if(midi.division == 0 || midi.division >= 0x8000) throw std::runtime_error("SEQ: the MIDI file's division is not in ticks a quarter note.");
	const auto song = TrackSong(midi, 16, warnings);
	const bool pcm8 = options.encoding == "pcm8";
	const double attenScale = bank.dls ? 1.0 : 0.4;
	if(song.programs.size() > MaxVoices) Warn(warnings, "TON: the song plays " + std::to_string(song.programs.size()) + " instruments; the TON holds 128 voices, the rest are silent.");

	// Voices: a voice a song program. Melodic keys in runs of the same zone,
	// drum keys a layer each, at the pitch the zone gives them.
	std::map<const BankSample *, TonSample> samples;
	std::vector<TonVoice> voices(std::min<size_t>(song.programs.size(), MaxVoices));
	for(size_t p = 0; p < voices.size(); ++p)
	{
		const auto &prog = song.programs[p];
		auto &voice = voices[p];
		voice.bend = std::clamp(prog.bendRange, 1, 15);
		if(prog.bendRange > 15) Warn(warnings, "TON: pitch bend ranges above 15 semitones are cut to 15.");
		const BankInstrument *ins = FindInstrument(bank, prog.drum ? 128 : prog.bank, prog.program, prog.drum, warnings);
		if(!ins) continue;
		for(int k : prog.notes)
		{
			const BankZone *z = ZoneFor(*ins, k);
			if(!z || z->sample < 0) continue;
			if(!prog.drum && !voice.layers.empty() && voice.layers.back().zone == z)
			{
				voice.layers.back().hi = k;
				continue;
			}
			auto &s = samples[&bank.samples[z->sample]];
			s.source = &bank.samples[z->sample];
			voice.layers.push_back({k, k, z, &s, 0});
		}
		for(auto &l : voice.layers) l.root = RootAt(*l.zone, prog.drum ? l.lo : (l.lo + l.hi) / 2.0);
		if(voice.layers.size() > MaxLayers)
		{
			Warn(warnings, "TON: an instrument needs more than 128 layers; the highest keys are dropped.");
			voice.layers.resize(MaxLayers);
		}
		if(voice.layers.empty()) Warn(warnings, "TON: no zone of '" + ins->name + "' covers the notes it plays.");
		// A base note must be 0-127: a sample playing far above its root at
		// 44.1 kHz needs a lower rate.
		for(auto &l : voice.layers)
		{
			const double eff = l.root + 12.0 * std::log2(ScspRate / l.sample->source->rate);
			if(eff < -0.5) l.sample->cap = std::min(l.sample->cap, l.sample->source->rate * std::pow(2.0, (eff + 0.5) / 12.0));
		}
	}
	if(samples.empty()) throw std::runtime_error("Nothing in the song can be played with its sound bank.");

	// SEQ (it does not depend on the samples).
	Scaled scale;
	{
		int resolution = midi.division;
		while((resolution >> scale.shift) > 960) ++scale.shift;
		if(scale.shift == 0)
			while((resolution << -scale.shift) < 24) --scale.shift;
		if(scale.shift) Warn(warnings, "SEQ: the MIDI division " + std::to_string(resolution) + " is outside the driver's 24-960; ticks are rescaled.");
	}
	const uint32_t resolution = scale.shift > 0 ? midi.division >> scale.shift : midi.division << -scale.shift;
	const bool loop = song.loopStart >= 0 && song.loopEnd > song.loopStart && scale(song.loopEnd) > scale(song.loopStart);
	const uint32_t loopStart = loop ? scale(song.loopStart) : 0, loopEnd = loop ? scale(song.loopEnd) : 0;
	struct Item
	{
		uint32_t tick;
		size_t track, index;
		const TrackEvent *e;
	};
	std::vector<Item> items;
	for(size_t t = 0; t < song.tracks.size(); ++t)
		for(size_t i = 0; i < song.tracks[t].size(); ++i)
			if(song.tracks[t][i].kind != TrackEvent::Tempo) items.push_back({scale(song.tracks[t][i].tick), t, i, &song.tracks[t][i]});
	std::stable_sort(items.begin(), items.end(), [](const Item &a, const Item &b) { return std::tie(a.tick, a.track, a.index) < std::tie(b.tick, b.track, b.index); });
	SeqData seq;
	for(int ch = 0; ch < 16; ++ch) seq.Event(0, {0xB0 | ch, 0x20, 1});  // tone bank 1: the user's TON
	struct State
	{
		int program = -1, volume = 100, expression = 127, pan = 64, bend = 64;
	};
	std::vector<State> state(song.tracks.size());
	for(size_t ch = 0; ch < song.tracks.size(); ++ch) seq.Event(0, {0xB0 | int(ch), 7, SaturnLevel(MidiDb(100))});
	bool labelled = false;
	uint32_t endTick = 0;
	int dropped = 0;
	auto putLabel = [&](uint32_t tick) {
		seq.Event(tick, {0x82});
		labelled = true;
		// Each pass starts as the first: the channels' state again.
		for(size_t ch = 0; ch < state.size(); ++ch)
		{
			const auto &s = state[ch];
			const int c = static_cast<int>(ch);
			if(s.program >= 0) seq.Event(tick, {0xC0 | c, s.program});
			seq.Event(tick, {0xB0 | c, 7, SaturnLevel(MidiDb(s.volume) + MidiDb(s.expression))});
			seq.Event(tick, {0xB0 | c, 10, SaturnPan(s.pan)});
			seq.Event(tick, {0xE0 | c, s.bend});
		}
	};
	for(const auto &item : items)
	{
		if(loop && item.tick >= loopEnd) break;
		if(loop && !labelled && item.tick >= loopStart) putLabel(loopStart);
		const auto &e = *item.e;
		const int ch = static_cast<int>(item.track);
		auto &s = state[item.track];
		switch(e.kind)
		{
		case TrackEvent::Note:
		{
			if(e.a < 0 || e.a > 127) break;
			uint32_t stop = scale(uint64_t(e.tick) + e.length);
			if(loop) stop = std::min(stop, loopEnd);
			seq.Note(item.tick, ch, e.a, std::clamp(e.b, 1, 127), stop > item.tick ? stop - item.tick : 1);
			endTick = std::max(endTick, stop);
			break;
		}
		case TrackEvent::Program:
			if(e.a >= MaxVoices)
			{
				++dropped;
				break;
			}
			seq.Event(item.tick, {0xC0 | ch, s.program = e.a});
			break;
		case TrackEvent::Volume:
		case TrackEvent::Expression:
			(e.kind == TrackEvent::Volume ? s.volume : s.expression) = std::clamp(e.a, 0, 127);
			seq.Event(item.tick, {0xB0 | ch, 7, SaturnLevel(MidiDb(s.volume) + MidiDb(s.expression))});
			break;
		case TrackEvent::Pan:
			s.pan = std::clamp(e.a, 0, 127);
			seq.Event(item.tick, {0xB0 | ch, 10, SaturnPan(s.pan)});
			break;
		case TrackEvent::Bend:
			s.bend = std::clamp((e.a + 8192) >> 7, 0, 127);
			seq.Event(item.tick, {0xE0 | ch, s.bend});
			break;
		default:
			break;
		}
		endTick = std::max(endTick, item.tick);
	}
	if(dropped) Warn(warnings, "SEQ: " + std::to_string(dropped) + " program changes past the 128 voices are dropped.");
	if(loop)
	{
		if(!labelled) putLabel(loopStart);
		seq.Event(loopEnd, {0x82});
		endTick = loopEnd;
	}
	Put8(seq.out, 0x83);

	// The tempo track: an event for each tempo segment, one starting at the
	// loop start (the driver goes back to it with the sequence), and a
	// lead-in of no length when the music starts at tick 0 (mid2seq's layout).
	std::vector<std::pair<uint32_t, uint32_t>> tempos{{0, song.tempo}};
	for(const auto &e : song.tracks.front())
		if(e.kind == TrackEvent::Tempo && e.tick > 0)
		{
			const uint32_t t = scale(e.tick);
			if(loop && t >= loopEnd) break;
			if(tempos.back().first == t)
				tempos.back().second = e.value;
			else
				tempos.emplace_back(t, e.value);
		}
	size_t loopIndex = 0;
	if(loop)
	{
		auto it = std::find_if(tempos.begin(), tempos.end(), [&](const auto &p) { return p.first >= loopStart; });
		if(it == tempos.end() || it->first != loopStart)
		{
			const uint32_t mspb = std::prev(it)->second;
			it = tempos.insert(it, {loopStart, mspb});
		}
		loopIndex = static_cast<size_t>(it - tempos.begin());
	}
	tempos.insert(tempos.begin(), {0, song.tempo});  // the lead-in
	++loopIndex;
	if(tempos.size() > 4000) throw std::runtime_error("SEQ: the song has more tempo changes than the header holds.");
	std::string songData;
	Put16(songData, resolution);
	Put16(songData, static_cast<unsigned>(tempos.size()));
	Put16(songData, static_cast<unsigned>(8 + 8 * tempos.size()));
	Put16(songData, static_cast<unsigned>(8 + 8 * loopIndex));
	for(size_t i = 0; i < tempos.size(); ++i)
	{
		const uint32_t end = i == 0 ? 0 : i + 1 < tempos.size() ? tempos[i + 1].first : std::max(endTick, tempos[i].first);
		Put32(songData, end > tempos[i].first ? end - tempos[i].first : 0);
		Put32(songData, tempos[i].second);
	}
	std::string seqFile;
	Put16(seqFile, 1);
	Put32(seqFile, 6);
	seqFile += songData + seq.out;

	// TON size without the PCM; the PCM gets what is left of the sound RAM.
	size_t headerSize = 8 + 2 * voices.size() + 0x12 + 10 + 10 + 4;
	for(const auto &v : voices) headerSize += 4 + 32 * std::max<size_t>(1, v.layers.size());
	if(headerSize > 0xFFFF) throw std::runtime_error("TON: the voices need more than the 64 KiB the header's offsets reach.");
	const uint32_t seqAddress = Bank1Base, tonAddress = (seqAddress + static_cast<uint32_t>(seqFile.size()) + 3) & ~3u;
	const size_t budget = tonAddress < PcmStreamBuffer ? PcmStreamBuffer - tonAddress : 0;
	// Samples under 2 KiB keep their rate (sf2vab's and sf2ton's compaction).
	auto capFor = [](const BankSample *src, double cap) { return 2 * src->pcm.size() < SmallSample ? 1e300 : cap; };
	auto pcmTotal = [&](double cap) {
		size_t sum = headerSize;
		for(auto &[src, s] : samples)
		{
			TonSample trial = s;
			PlanSample(trial, capFor(src, cap));
			sum += SampleBytes(trial, pcm8);
		}
		return sum;
	};
	double cap = 1e300;
	const size_t full = pcmTotal(cap);
	if(full > budget && options.fit)
	{
		int lo = 8000, hi = 1;
		for(auto &[src, s] : samples) hi = std::max(hi, static_cast<int>(std::ceil(src->rate)));
		if(pcmTotal(lo) > budget)
			cap = lo;
		else
		{
			while(hi - lo > 1)
			{
				const int mid = (lo + hi) / 2;
				(pcmTotal(mid) <= budget ? lo : hi) = mid;
			}
			cap = lo;
		}
		std::cerr << "TON: --fit lowered sample rates to " << cap << " Hz or less: " << full << " -> " << pcmTotal(cap) << " bytes.\n";
	}
	std::string pcm;
	for(auto &[src, s] : samples)
	{
		PlanSample(s, capFor(src, cap));
		s.offset = static_cast<uint32_t>(pcm.size());
		if(pcm8)
		{
			for(auto v : s.pcm) Put8(pcm, std::clamp((v + 128) >> 8, -128, 127));
			if(pcm.size() & 1) pcm.push_back('\0');  // later 16-bit data stays word aligned
		} else
			for(auto v : s.pcm) Put16(pcm, static_cast<uint16_t>(v));
		if(s.rate < src->rate * 0.999 && src->looped && s.lea - s.lsa < 16) Warn(warnings, "TON: sample '" + src->name + "' has a very short loop after resampling.");
	}

	// TON: offsets, mixer (no effect sends), VL table, empty PEG and PLFO,
	// voices, PCM.
	std::string ton;
	const unsigned mixerAt = static_cast<unsigned>(8 + 2 * voices.size()), vlAt = mixerAt + 0x12, pegAt = vlAt + 10, plfoAt = pegAt + 10;
	Put16(ton, mixerAt);
	Put16(ton, vlAt);
	Put16(ton, pegAt);
	Put16(ton, plfoAt);
	std::string voiceData;
	const size_t voicesAt = plfoAt + 4;
	for(const auto &v : voices)
	{
		Put16(ton, static_cast<unsigned>(voicesAt + voiceData.size()));
		Put8(voiceData, v.bend & 0xF);
		Put8(voiceData, 0);
		Put8(voiceData, static_cast<int>(std::max<size_t>(1, v.layers.size())) - 1);
		Put8(voiceData, 0);
		for(const auto &l : v.layers) voiceData += LayerBytes(l, attenScale, pcm8, static_cast<uint32_t>(headerSize), warnings);
		if(v.layers.empty())
		{
			// No layer may cover a key: the driver finds none and plays nothing.
			std::string silent(32, '\0');
			silent[0] = 127;
			silent[1] = 0;
			silent[0x0F] = static_cast<char>(255);
			voiceData += silent;
		}
	}
	ton += std::string(0x12, '\0');
	ton.append(reinterpret_cast<const char *>(VelocityTable), 10);
	ton += std::string(14, '\0');
	ton += voiceData;
	if(ton.size() != headerSize) throw std::logic_error("TON: header size mismatch.");
	ton += pcm;
	if(ton.size() > 0xFFFFF) throw std::runtime_error("TON: the samples reach past the 20-bit sample addresses (1 MiB).");

	// MAP: SGL's bank 0 defaults, then the SEQ and TONE of bank 1.
	std::string map;
	auto entry = [&](int type, int bankNumber, uint32_t address, uint32_t size) {
		Put8(map, type << 4 | bankNumber);
		Put24(map, address);
		Put8(map, 0x80);
		Put24(map, size);
	};
	entry(3, 0, SglDspRam, SglDspRamSize);
	entry(2, 0, SglDspProg, SglDspProgSize);
	entry(1, 0, SglSeq0, SglSeq0Size);
	entry(0, 0, SglTone0, SglTone0Size);
	entry(1, 1, seqAddress, static_cast<uint32_t>(seqFile.size()));
	entry(0, 1, tonAddress, static_cast<uint32_t>(ton.size()));
	map += std::string(8, '\xFF');

	for(const auto &w : warnings) std::cerr << "Warning: " << w << '\n';
	size_t layers = 0;
	for(const auto &v : voices) layers += v.layers.size();
	std::cerr << "TON: " << voices.size() << " voices, " << layers << " layers, " << samples.size() << (pcm8 ? " 8-bit" : " 16-bit") << " samples; SEQ " << seqFile.size()
			  << " bytes at 0x" << std::hex << seqAddress << ", TON " << std::dec << ton.size() << " bytes at 0x" << std::hex << tonAddress << std::dec << " (" << budget
			  << " bytes free before the PCM stream buffer).\n";
	if(ton.size() > budget)
		throw std::runtime_error(options.fit ? "The TON does not fit in sound RAM even at 8 kHz." : "The TON (" + std::to_string(ton.size()) + " bytes) does not fit in sound RAM (" + std::to_string(budget) + " bytes after the SEQ); use --fit to lower sample rates or --pcm8.");
	auto base = output;
	return {{output, ton}, {base.replace_extension(".seq"), seqFile}, {base.replace_extension(".map"), map}};
}
}  // namespace conv
