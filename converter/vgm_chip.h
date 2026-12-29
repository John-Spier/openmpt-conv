#pragma once
// Shared parts of the VGM decoders: per-tick channel state, the instrument
// table of the Furnace song being built, and the chip decoder interface.
#include "furnace_song.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace conv::vgm
{
constexpr double vgmRate = 44100;
constexpr int noteC4 = 108;

// One sampled tick of one Furnace channel.
struct ChanTick
{
	bool on = false, trigger = false;
	bool fm = false;      // key off with note release instead of note off
	bool ringing = false; // released (on is false) but still sounding: pitch keeps following, ins is the note's
	double hz = 0;        // tone frequency, or playback rate for samples
	int note = -1;        // fixed Furnace note instead of hz (noise presets); -2: hz is relative to the sample's rate
	int vol = 0, pan = 128, ins = -1;
	int mode = -1, noiseFreq = -1, envShape = -1, envPeriod = -1;  // PSG effects
	std::vector<std::pair<int, int>> sticky;  // effect code and value, written when it changes
	// Values the note's instrument sets when the instrument changes; the
	// writer takes them as the channel's current sticky values.
	std::vector<std::pair<int, int>> preset;
	// Chip-wide effects, written when they change, also while the channel is silent.
	std::vector<std::pair<int, int>> control;
};

class Instruments
{
public:
	explicit Instruments(DivSong &song) : song(song) {}
	template<typename Make>
	int Get(const std::string &key, Make make)
	{
		if(auto it = index.find(key); it != index.end()) return it->second;
		if(song.ins.size() >= 256) return overflow = true, -1;
		song.ins.push_back(make());
		song.insLen = static_cast<int>(song.ins.size());
		return index[key] = static_cast<int>(song.ins.size() - 1);
	}
	// Wavetables, shared by all wave channels and deduplicated by content.
	int Wave(const std::vector<int> &data, int max)
	{
		std::string key = std::to_string(max);
		for(int v : data) key += ',' + std::to_string(v);
		if(auto it = waves.find(key); it != waves.end()) return it->second;
		if(song.wave.size() >= 256) return 0;
		auto *w = new DivWavetable;
		w->len = static_cast<int>(data.size());
		w->min = 0;
		w->max = max;
		std::copy(data.begin(), data.end(), w->data);
		song.wave.push_back(w);
		song.waveLen = static_cast<int>(song.wave.size());
		return waves[key] = static_cast<int>(song.wave.size() - 1);
	}
	int Sample(DivSample *s)
	{
		song.sample.push_back(s);
		song.sampleLen = static_cast<int>(song.sample.size());
		return static_cast<int>(song.sample.size() - 1);
	}
	// One instrument per distinct sample of a sample chip. make() returns the
	// filled DivSample and is only called for samples not seen before.
	template<typename Make>
	int Pcm(const std::string &key, DivInstrumentType type, Make make)
	{
		return Get(key, [&] {
			DivSample *s = make();
			const int index = Sample(s);
			auto *x = new DivInstrument;
			x->type = type;
			x->name = s->name;
			x->amiga.initSample = static_cast<short>(index);
			x->amiga.useSample = true;
			return x;
		});
	}
	DivSong &Song() { return song; }
	bool overflow = false;

private:
	DivSong &song;
	std::map<std::string, int> index, waves;
};

// Sample values written straight to a DAC, cut into notes at pauses. The DAC
// holds each value until the next write, so a note is the held level sampled
// at the writes' usual rate: uneven timing (busy loops paused once a frame)
// keeps its pitch.
struct DacRecorder
{
	struct Note
	{
		double start = 0, end = 0, rate = 0;
		std::vector<int16_t> pcm;
	};
	std::vector<Note> notes;
	std::vector<int16_t> pcm;
	std::vector<double> times;
	double gap = 0.05;
	size_t minimum = 16;  // fewer writes set a level rather than play a sample
	void Add(double t, int16_t v)
	{
		if(!times.empty() && t - times.back() > gap) Flush();
		pcm.push_back(v);
		times.push_back(t);
	}
	void Flush()
	{
		if(pcm.size() >= minimum && times.back() > times.front())
		{
			std::vector<double> steps;
			for(size_t i = 1; i < times.size(); ++i)
				if(times[i] > times[i - 1]) steps.push_back(times[i] - times[i - 1]);
			std::vector<double> sorted = steps;
			std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
			const double median = sorted[sorted.size() / 2];
			double sum = 0;
			size_t count = 0;
			for(double s : steps)
				if(s <= median * 1.5)
				{
					sum += s;
					++count;
				}
			Note n;
			n.rate = count ? count / sum : 1 / median;
			n.start = times.front();
			n.end = times.back() + 1 / n.rate;
			const size_t length = static_cast<size_t>((n.end - n.start) * n.rate);
			n.pcm.resize(length);
			for(size_t k = 0, w = 0; k < length; ++k)
			{
				const double t = n.start + k / n.rate;
				while(w + 1 < times.size() && times[w + 1] <= t + 1e-9) ++w;
				n.pcm[k] = pcm[w];
			}
			notes.push_back(std::move(n));
		}
		pcm.clear();
		times.clear();
	}
};

// A sampled note that replaces a channel's ticks for its duration.
struct DacSegment
{
	int chan = 0;  // Furnace channel
	double start = 0, end = 0, rate = 0;
	const std::vector<int16_t> *pcm = nullptr;
	int vol = 0, pan = 128;
	std::vector<std::pair<int, int>> sticky;
	std::string name;
};

struct Chip
{
	DivSystem system = DIV_SYSTEM_NULL;
	double clock = 0;
	double time = 0;  // seconds, set before each write
	int first = 0, channels = 0;  // Furnace channel range
	// Ticks recorded so far, for decoders that settle a note's instrument
	// after it started (streamed sample RAM).
	std::vector<std::vector<ChanTick>> *frames = nullptr;
	virtual ~Chip() = default;
	virtual void Write(int port, int reg, int value) = 0;
	virtual void Snapshot(std::vector<ChanTick> &out, Instruments &ins) = 0;
	// Called before each snapshot with the time in seconds, for chips whose
	// envelopes, length counters and sweeps run without register writes.
	virtual void Advance(double) {}
	// ROM image (total is the chip's ROM size) or RAM contents from a data
	// block of the given VGM block type.
	virtual void Memory(int /*type*/, uint32_t /*start*/, const uint8_t * /*data*/, size_t /*size*/, uint32_t /*total*/) {}
	// Called once after the last command.
	virtual void Finish(Instruments &) {}
	// Notes recorded from direct DAC writes, applied after decoding.
	virtual std::vector<DacSegment> Segments() { return {}; }
	// Furnace system flags matching the chip setup (clock, variant).
	virtual void Flags(DivConfig &flags) const { flags.set("customClock", static_cast<int>(std::lround(clock))); }
};

// Playback position of one sample chip voice, to know when a one-shot
// sample ends without register writes.
struct PcmVoice
{
	bool on = false, edge = false, release = false;
	double rate = 0;               // Hz
	double pos = 0, last = 0;      // samples played at time last
	double length = 0, loop = -1;  // in samples; loop start or -1
	int ins = -1, vol = 0, pan = 128;
	void Run(double t)
	{
		if(on && rate > 0 && t > last)
		{
			pos += rate * (t - last);
			if(pos >= length)
			{
				if(loop >= 0 && loop < length)
					pos = loop + std::fmod(pos - loop, length - loop);
				else
					on = false;
			}
		}
		last = t;
	}
	void Start(double t, double len, double loopStart, int instrument)
	{
		on = len > 0 && instrument >= 0;
		edge = on;
		pos = 0;
		last = t;
		length = len;
		loop = loopStart;
		ins = instrument;
	}
	void Tick(ChanTick &t)
	{
		t = ChanTick{};
		t.on = on && rate > 0;
		t.trigger = t.on && edge;
		edge = false;
		t.fm = release;
		t.hz = rate;
		t.note = -2;
		t.vol = vol;
		t.pan = pan;
		t.ins = ins;
	}
};

// Furnace linear panning (80xx) for left and right levels.
inline int Pan(double l, double r)
{
	if(l <= 0 && r <= 0) return 128;
	if(l >= r) return static_cast<int>(std::lround(128 * r / l));
	return static_cast<int>(std::lround(255 - 127 * l / r));
}

// Furnace's period pitch tables (POKEY) interpolate the period linearly
// between semitones, so a frequency between notes comes out slightly low.
// This returns the frequency to ask for so that the interpolated period is
// the one for hz (the writer names notes from C-4 = 261.63 Hz).
inline double PeriodTableHz(double hz)
{
	if(hz <= 0) return hz;
	const double s = 12 * std::log2(hz / 261.6255653), k = std::floor(s), x = s - k;
	const double warped = (1 - std::pow(2.0, -x / 12)) / (1 - std::pow(2.0, -1.0 / 12));
	return 261.6255653 * std::pow(2.0, (k + warped) / 12);
}

inline std::string Hash(const std::string &data)
{
	uint64_t h = 1469598103934665603ull;
	for(unsigned char c : data) h = (h ^ c) * 1099511628211ull;
	char buf[24];
	snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
	return buf;
}

// Sample chip decoders (vgm_pcm.cpp). The header bytes select chip variants.
std::unique_ptr<Chip> MakeSegaPCM(int bankShift, int bankMask);
std::unique_ptr<Chip> MakeRF5C(bool rf5c164);
std::unique_ptr<Chip> MakeOKIM6295(bool pin7);
std::unique_ptr<Chip> MakeYMZ280B();
std::unique_ptr<Chip> MakeC140(int type);  // 0: System 2, 1: System 21, 2: ASIC 219
std::unique_ptr<Chip> MakeQSound(bool oldVGM);
std::unique_ptr<Chip> MakeMultiPCM();
// ADPCM parts of FM chips, driven by the FM decoder. DELTA-T (ADPCM-B, Y8950):
// registers numbered as on the YM2608 (0 control, 1 pan/memory type, 2-5
// start/stop, 8 data, 9-10 delta-N, 11 level). The rate is clock / divider
// at delta-N 65536.
std::unique_ptr<Chip> MakeDeltaT(int portShift, double divider, bool ym2610, bool stereo);
std::unique_ptr<Chip> MakeAdpcmA();  // YM2610 ADPCM-A, port 1 registers 0x00-0x2D
// 32X PWM: the first chip decodes both sides, the second holds the right channel.
std::pair<std::unique_ptr<Chip>, std::unique_ptr<Chip>> MakePWM();

// A Furnace song built from chip decoders sampled once per tick. VGM input and
// other register logs (SPC, SID) share it.
class SongBuilder
{
	std::unique_ptr<EngineHost> host;
	std::unique_ptr<DivSong> owned;
	std::vector<ChanTick> current;

public:
	SongBuilder();
	~SongBuilder();
	DivSong &song;
	Instruments instruments;
	std::vector<std::unique_ptr<Chip>> chips;
	int channels = 0;
	std::vector<std::vector<ChanTick>> frames;
	size_t loopFrame = 0;  // frame the song loops to, if loopSet
	bool loopSet = false;
	double tickPhase = 0;  // seconds added to every tick time in TickUntil
	// Adds a chip as the next Furnace system; its channels follow the others.
	Chip &Add(std::unique_ptr<Chip> chip, DivSystem sys, double clock);
	// Samples every chip at the given time (seconds) as the next frame.
	void Tick(double seconds);
	// Samples every frame up to the given time at tickRate.
	void TickUntil(double seconds, double tickRate);
	void FinishChips();
	// Applies DAC segments, drops unused instruments and samples, writes the
	// rows and returns the .fur file. label names the input in messages.
	std::string Finish(const std::string &label, double tickRate);
};

// The most common interval between bursts of register writes, as a tick
// rate of 10-300 Hz; with raise, rates below 45 Hz become a multiple of at
// least 50 Hz. times are the write times in seconds, in order.
double PickTickRate(const std::vector<double> &times, bool raise = true);
// Tick phase (seconds) that samples midway between write bursts, so that no
// tick sees a burst half written.
double PickTickPhase(const std::vector<double> &times, double tickRate);
}  // namespace conv::vgm
