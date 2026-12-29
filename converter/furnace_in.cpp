// Capture a Furnace-loadable module (.fur, .dmf, .ftm, ...) as a voice
// timeline, the same representation capture.cpp records from OpenMPT. The song
// is played tick by tick through Furnace's engine. Each tick reads the note,
// pitch and volume every chip channel is producing. Chip instruments are then
// sampled by playing C-4 on their channel with Furnace's emulators.
#include "timeline.h"
#include "furnace_host.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <map>
#include <tuple>

namespace conv
{
namespace
{
constexpr int noteC4 = 108;
constexpr double releaseStep = 0.01;  // seconds per release envelope value

bool IsSampleIns(DivInstrumentType t)
{
	switch(t)
	{
		case DIV_INS_AMIGA: case DIV_INS_SEGAPCM: case DIV_INS_RF5C68: case DIV_INS_MULTIPCM:
		case DIV_INS_YMZ280B: case DIV_INS_C140: case DIV_INS_C219: case DIV_INS_K053260:
		case DIV_INS_QSOUND: case DIV_INS_GA20: case DIV_INS_X1_010: case DIV_INS_ES5506:
		case DIV_INS_ADPCMA: case DIV_INS_ADPCMB: case DIV_INS_MSM6258: case DIV_INS_MSM6295:
		case DIV_INS_K007232: case DIV_INS_SNES: case DIV_INS_NDS: case DIV_INS_GBA_DMA:
		case DIV_INS_GBA_MINMOD: case DIV_INS_SUPERVISION: case DIV_INS_MIKEY:
			return true;
		default:
			return false;
	}
}

bool IsFMIns(DivInstrumentType t)
{
	return t == DIV_INS_FM || t == DIV_INS_OPM || t == DIV_INS_OPL || t == DIV_INS_OPZ || t == DIV_INS_OPL_DRUMS || t == DIV_INS_ESFM;
}

// Amplitude of a channel volume on the chip's own scale.
double Amplitude(DivSystem sys, bool fm, int vol, int volMax)
{
	if(volMax <= 0) return 1;
	vol = std::clamp(vol, 0, volMax);
	if(fm) return std::pow(10.0, -0.75 * (volMax - vol) / 20.0);  // TL steps
	double db = 0;
	switch(sys)
	{
		case DIV_SYSTEM_SMS: case DIV_SYSTEM_SMS_OPLL: case DIV_SYSTEM_T6W28: db = 2.0; break;
		case DIV_SYSTEM_AY8910: case DIV_SYSTEM_AY8930: db = 3.0; break;
		case DIV_SYSTEM_PCE: db = 1.5; break;
		default: break;
	}
	if(db > 0) return vol ? std::pow(10.0, -db * (volMax - vol) / 20.0) : 0.0;
	return double(vol) / volMax;
}

// OPL patch (OpenMPT layout) approximating a Furnace FM instrument with two
// operators: the loudest output operator and its strongest modulator.
Patch ToOPL(const DivInstrument &ins)
{
	const auto &fm = ins.fm;
	int car, mod;
	bool additive;
	auto opl = [](const DivInstrumentFM::Operator &o, bool fromOPN, uint8_t *p, int side) {
		auto mult = o.mult & 15;
		if(fromOPN)
		{
			static constexpr uint8_t toOPL[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 10, 12, 12, 15, 15};
			mult = toOPL[mult];
		}
		const int ar = fromOPN ? o.ar / 2 : o.ar, dr = fromOPN ? o.dr / 2 : o.dr;
		const bool sus = fromOPN ? o.d2r == 0 : o.sus != 0;
		p[0 + side] = static_cast<uint8_t>((o.am ? 0x80 : 0) | (!fromOPN && o.vib ? 0x40 : 0) | (sus ? 0x20 : 0)
			| ((fromOPN ? o.rs >= 2 : o.ksr != 0) ? 0x10 : 0) | (mult & 15));
		p[2 + side] = static_cast<uint8_t>(((fromOPN ? 0 : o.ksl & 3) << 6) | std::min<int>(63, o.tl));
		p[4 + side] = static_cast<uint8_t>((std::min(15, ar) << 4) | std::min(15, dr));
		p[6 + side] = static_cast<uint8_t>(((o.sl & 15) << 4) | (o.rr & 15));
		p[8 + side] = static_cast<uint8_t>(fromOPN ? 0 : o.ws & 7);
	};
	Patch p{};
	if(ins.type == DIV_INS_OPL || ins.type == DIV_INS_OPL_DRUMS)
	{
		opl(fm.op[0], false, p.data(), 0);
		opl(fm.op[1], false, p.data(), 1);
		p[10] = static_cast<uint8_t>(((fm.fb & 7) << 1) | (fm.alg & 1));
		return p;
	}
	// Furnace stores OPN/OPM operators in register order 1, 3, 2, 4.
	static constexpr bool isOut[8][4] = {
		{false, false, false, true}, {false, false, false, true}, {false, false, false, true}, {false, false, false, true},
		{false, false, true, true}, {false, true, true, true}, {false, true, true, true}, {true, true, true, true}};
	const int alg = fm.alg & 7;
	car = -1;
	mod = -1;
	for(int i = 0; i < 4; ++i)
		if(isOut[alg][i] && fm.op[i].enable && (car < 0 || fm.op[i].tl < fm.op[car].tl)) car = i;
	if(car < 0) car = 3;
	for(int i = 0; i < 4; ++i)
		if(i != car && fm.op[i].enable && !isOut[alg][i] && (mod < 0 || fm.op[i].tl < fm.op[mod].tl)) mod = i;
	additive = mod < 0;
	if(additive)
		for(int i = 0; i < 4; ++i)
			if(i != car && fm.op[i].enable && (mod < 0 || fm.op[i].tl < fm.op[mod].tl)) mod = i;
	if(mod < 0)
	{
		mod = car == 0 ? 1 : 0;
		p[2] = 63;  // silent modulator
	}
	opl(fm.op[mod], true, p.data(), 0);
	opl(fm.op[car], true, p.data(), 1);
	if(additive && p[2] == 0) p[2] = static_cast<uint8_t>(std::min<int>(63, fm.op[mod].tl));
	// Feedback only applies to operator 1 on OPN and OPM.
	p[10] = static_cast<uint8_t>(((mod == 0 ? fm.fb & 7 : 0) << 1) | (additive ? 1 : 0));
	return p;
}

struct Rendered
{
	std::vector<float> hold, release;
	double rms = 0;  // level at the end of the held part
};

Rendered RenderNote(DivEngine &e, int chan, int ins, double holdSeconds, double releaseSeconds)
{
	const double rate = e.getAudioDescGot().rate > 0 ? e.getAudioDescGot().rate : 44100;
	Rendered r;
	float left[512], right[512];
	float *out[2] = {left, right};
	auto run = [&](std::vector<float> &dst, size_t frames) {
		while(frames)
		{
			const unsigned n = static_cast<unsigned>(std::min<size_t>(frames, 512));
			e.nextBuf(nullptr, out, 0, 2, n);
			for(unsigned i = 0; i < n; ++i) dst.push_back(0.5f * (left[i] + right[i]));
			frames -= n;
		}
	};
	e.stop();
	e.noteOn(chan, ins, noteC4, 127);
	run(r.hold, static_cast<size_t>(holdSeconds * rate));
	e.noteOff(chan);
	run(r.release, static_cast<size_t>(releaseSeconds * rate));
	e.stop();
	const size_t tail = std::min<size_t>(r.hold.size(), static_cast<size_t>(releaseStep * rate));
	double sum = 0;
	for(size_t i = r.hold.size() - tail; i < r.hold.size(); ++i) sum += double(r.hold[i]) * r.hold[i];
	r.rms = tail ? std::sqrt(sum / tail) : 0;
	return r;
}

// Turn a rendered held note into a sample, looping it if it keeps sounding.
Sample MakeSample(const Rendered &r, double rate, double scale, const std::string &name, std::vector<float> &env)
{
	Sample s;
	s.name = name;
	s.rate = rate;
	std::vector<float> pcm = r.hold;
	double peak = 0;
	for(float v : pcm) peak = std::max(peak, double(std::abs(v)));
	const size_t n = pcm.size();
	if(peak > 0 && r.rms > peak * 0.02 && n > 4096)
	{
		// Find the loop start whose preceding samples best match the end.
		constexpr size_t window = 256;
		size_t best = n / 2;
		double bestCost = 1e300;
		for(size_t p = n * 2 / 5; p + window * 2 < n; ++p)
		{
			double cost = 0;
			for(size_t j = 1; j <= window && cost < bestCost; ++j)
			{
				const double d = double(pcm[p - j]) - pcm[n - j];
				cost += d * d;
			}
			if(cost < bestCost)
			{
				bestCost = cost;
				best = p;
			}
		}
		for(size_t j = 1; j <= window; ++j)
		{
			const double w = double(j) / window;
			pcm[n - j] = static_cast<float>(pcm[n - j] * w + pcm[best - j] * (1 - w));
		}
		s.loopStart = static_cast<int>(best);
		s.loopEnd = static_cast<int>(n);
	} else
	{
		// One-shot: trim the trailing silence.
		size_t end = n;
		while(end > 1 && std::abs(pcm[end - 1]) < peak * 0.001) --end;
		pcm.resize(end);
	}
	s.pcm.resize(pcm.size());
	for(size_t i = 0; i < pcm.size(); ++i) s.pcm[i] = static_cast<int16_t>(std::clamp(pcm[i] * scale, -32768.0, 32767.0));
	// Release envelope relative to the held level, in 10 ms steps.
	const size_t step = std::max<size_t>(1, static_cast<size_t>(releaseStep * rate));
	env.clear();
	for(size_t i = 0; i + step <= r.release.size(); i += step)
	{
		double sum = 0;
		for(size_t j = 0; j < step; ++j) sum += double(r.release[i + j]) * r.release[i + j];
		env.push_back(r.rms > 0 ? static_cast<float>(std::min(1.0, std::sqrt(sum / step) / r.rms)) : 0.0f);
	}
	return s;
}

struct SourceKey
{
	enum Type { Rendered, SampleData, OPL } type;
	int ins, a, b;  // Rendered: system, channel type. SampleData: sample index
	bool operator<(const SourceKey &o) const { return std::tie(type, ins, a, b) < std::tie(o.type, o.ins, o.a, o.b); }
};

struct Source
{
	SourceKey key;
	int index = -1;    // into samples or patches
	int chan = 0;      // channel to render on
	double rate = 0;   // playback rate at C-4
	std::vector<float> env;
};
}  // namespace

Timeline CaptureFurnace(const std::string &data, const std::filesystem::path &input, bool opl)
{
	auto host = std::make_unique<EngineHost>();
	auto &e = host->e;
	host->Load(data, input.filename().string());
	if(!e.song.compatFlags.linearPitch)
	{
		// Pitch is read in linear units. Slides keep their speed in linear
		// pitch, which can differ slightly from the original period slides.
		std::cerr << "Note: the song uses non-linear pitch. Pitch slides are converted with linear pitch.\n";
		e.song.compatFlags.linearPitch = 1;
	}
	host->Init();
	auto &song = e.song;
	DivSubSong *sub = e.curSubSong;
	constexpr double maxLength = 30.0 * 60;
	const double rate = e.getAudioDescGot().rate > 0 ? e.getAudioDescGot().rate : 44100;

	Timeline tl;
	tl.title = song.name;
	tl.author = song.author;
	tl.channels = song.chans;
	tl.tickRate = sub->hz > 0 ? sub->hz : 60;

	std::vector<int> volMax(song.chans, 0);
	std::vector<bool> fmChan(song.chans, false);
	for(int c = 0; c < song.chans; ++c)
	{
		const int d = song.dispatchOfChan[c], dc = song.dispatchChanOfChan[c];
		if(d < 0 || dc < 0) continue;
		volMax[c] = e.getDispatch(d)->dispatch(DivCommand(DIV_CMD_GET_VOLMAX, static_cast<unsigned char>(dc)));
		fmChan[c] = song.chanDef[c].type == DIV_CH_FM || song.chanDef[c].type == DIV_CH_OP;
	}

	std::map<SourceKey, int> sourceIndex;
	std::vector<Source> sources;
	auto sourceFor = [&](int chan, int insIndex, int note, Kind &kind) -> int {
		DivInstrument *ins = (insIndex >= 0 && insIndex < static_cast<int>(song.ins.size())) ? song.ins[insIndex] : nullptr;
		SourceKey key{SourceKey::Rendered, insIndex, song.dispatchOfChan[chan], song.chanDef[chan].type};
		kind = Kind::PCM;
		if(ins && (IsSampleIns(ins->type) || ins->amiga.useSample) && song.chanDef[chan].type == DIV_CH_PCM)
		{
			const int s = ins->amiga.getSample(note);
			if(s >= 0 && s < static_cast<int>(song.sample.size()) && song.sample[s]->samples > 0)
				key = SourceKey{SourceKey::SampleData, -1, s, 0};
		} else if(opl && ins && IsFMIns(ins->type) && fmChan[chan])
		{
			key = SourceKey{SourceKey::OPL, insIndex, 0, 0};
			kind = Kind::FM;
		}
		if(auto it = sourceIndex.find(key); it != sourceIndex.end()) return it->second;
		Source src;
		src.key = key;
		src.chan = chan;
		sources.push_back(src);
		return sourceIndex[key] = static_cast<int>(sources.size() - 1);
	};

	struct ChanVoice
	{
		int voice = -1, source = -1;
		bool released = false;
		double releaseTime = 0;
	};
	std::vector<ChanVoice> cv(song.chans);
	std::vector<double> voiceRelease;  // release time per voice, or -1
	std::vector<int> voiceSource;

	e.play();
	float left[16], right[16];
	float *out[2] = {left, right};
	TimeMicros last = e.getCurTime();
	double prev = 0;
	// The song ends when playback enters a row it has already played, which
	// is where it loops. That row is the loop point.
	std::map<std::pair<int, int>, size_t> visited;
	std::pair<int, int> lastPos{-1, -1};
	int lastTicksLeft = -1;
	for(size_t guard = 0; guard < 200000000 && e.isPlaying(); ++guard)
	{
		e.nextBuf(nullptr, out, 0, 2, 16);
		TimeMicros now = e.getCurTime();
		if(now.seconds == last.seconds && now.micros == last.micros) continue;
		last = now;
		const double time = prev;
		prev = now.toDouble();
		if(time >= maxLength) break;
		int order = 0, row = 0, ticksLeft = 0, speed = 0;
		e.getPlayPosTick(order, row, ticksLeft, speed);
		// A row starts when the position changes or its tick countdown restarts,
		// which also catches a single row that jumps to itself.
		const bool rowStart = std::make_pair(order, row) != lastPos || ticksLeft > lastTicksLeft;
		lastTicksLeft = ticksLeft;
		if(rowStart)
		{
			lastPos = {order, row};
			auto [it, fresh] = visited.try_emplace(lastPos, tl.ticks.size());
			if(!fresh)
			{
				tl.loopTick = it->second;
				break;
			}
		}
		Tick tick;
		tick.time = time;
		for(int c = 0; c < song.chans; ++c)
		{
			const int d = song.dispatchOfChan[c], dc = song.dispatchChanOfChan[c];
			const bool hit = e.keyHit[c];
			e.keyHit[c] = false;
			if(d < 0 || dc < 0) continue;
			SharedChannel *s = e.getDispatch(d)->getChanState(dc);
			DivChannelState *cs = e.getChanState(c);
			if(!s || !cs) continue;
			auto &v = cv[c];
			if(hit)
			{
				Kind kind;
				const int src = sourceFor(c, s->ins, s->note, kind);
				Voice voice;
				voice.kind = kind;
				voice.adlib = kind == Kind::FM;
				voice.channel = c;
				voice.instrument = s->ins + 1;
				voice.sample = sources[src].key.type == SourceKey::SampleData ? sources[src].key.a + 1 : 0;
				tl.voices.push_back(voice);
				voiceRelease.push_back(-1);
				voiceSource.push_back(src);
				v = ChanVoice{static_cast<int>(tl.voices.size() - 1), src, false, 0};
			}
			if(v.voice < 0) continue;
			const bool off = !s->active || cs->keyOff;
			if(off && !v.released)
			{
				v.released = true;
				v.releaseTime = time;
				voiceRelease[v.voice] = time;
			}
			VoiceState st;
			st.voice = v.voice;
			st.source = v.source;  // remapped to sample or patch indices below
			st.trigger = hit;
			st.keyOff = v.released;
			const int pitch128 = s->fixedArp ? (s->baseNoteOverride << 7) + s->pitch + s->pitch2 : s->baseFreq + s->pitch + s->pitch2 + (s->arpOff << 7);
			st.pitch = pitch128 / 128.0;  // note, converted to a rate below
			st.volume = Amplitude(song.sysOfChan[c], fmChan[c], s->outVol, volMax[c]);
			const int pl = cs->panL, pr = cs->panR;
			st.pan = (pl + pr) ? double(pr - pl) / std::max(pl, pr) : 0.0;
			tick.voices.push_back(st);
		}
		tl.ticks.push_back(std::move(tick));
	}
	tl.length = tl.ticks.empty() ? 0 : prev;
	if(!tl.ticks.empty()) tl.length = tl.ticks.back().time + 1.0 / std::max(1.0, double(e.getCurHz()));
	e.stop();

	// Sample chip instruments, take sample instruments' data, convert FM.
	std::vector<Rendered> rendered(sources.size());
	double peak = 0;
	for(size_t i = 0; i < sources.size(); ++i)
	{
		auto &src = sources[i];
		if(src.key.type != SourceKey::Rendered) continue;
		if(src.key.ins >= 0 && src.key.ins < static_cast<int>(song.ins.size()))
		{
			// Pitch, arpeggio and volume macros are applied per tick from the
			// capture, so leave them out of the recording.
			auto &macros = song.ins[src.key.ins]->std;
			macros.volMacro.len = macros.arpMacro.len = macros.pitchMacro.len = 0;
		}
		rendered[i] = RenderNote(e, src.chan, src.key.ins, 1.5, 1.5);
		for(float v : rendered[i].hold) peak = std::max(peak, double(std::abs(v)));
	}
	const double scale = peak > 0 ? 0.9 * 32767 / peak : 1;
	for(size_t i = 0; i < sources.size(); ++i)
	{
		auto &src = sources[i];
		if(src.key.type == SourceKey::OPL)
		{
			src.index = static_cast<int>(tl.patches.size());
			tl.patches.push_back(ToOPL(*song.ins[src.key.ins]));
			tl.patchSlot.push_back(src.key.ins + 1);
			continue;
		}
		Sample s;
		if(src.key.type == SourceKey::SampleData)
		{
			DivSample *ds = song.sample[src.key.a];
			s.name = ds->name;
			s.rate = ds->centerRate > 0 ? ds->centerRate : 8363;
			if(ds->depth != DIV_SAMPLE_DEPTH_16BIT && ds->depth != DIV_SAMPLE_DEPTH_8BIT) ds->render(1U << DIV_SAMPLE_DEPTH_16BIT);
			s.pcm.resize(ds->samples);
			for(unsigned j = 0; j < ds->samples; ++j)
				s.pcm[j] = ds->depth == DIV_SAMPLE_DEPTH_8BIT && ds->data8 ? static_cast<int16_t>(ds->data8[j] * 256) : (ds->data16 ? ds->data16[j] : 0);
			if(ds->loop && ds->loopEnd > ds->loopStart)
			{
				s.loopStart = ds->loopStart;
				s.loopEnd = std::min<int>(ds->loopEnd, static_cast<int>(ds->samples));
				s.pingPong = ds->loopMode == DIV_SAMPLE_LOOP_PINGPONG;
			}
		} else
		{
			const auto name = src.key.ins >= 0 && src.key.ins < static_cast<int>(song.ins.size()) ? song.ins[src.key.ins]->name : std::string("default");
			s = MakeSample(rendered[i], rate, scale, name + " (" + e.getSystemName(song.sysOfChan[src.chan]) + ")", src.env);
		}
		src.rate = s.rate;
		src.index = static_cast<int>(tl.samples.size());
		tl.samples.push_back(std::move(s));
		tl.sampleSlot.push_back(static_cast<int>(tl.samples.size()));
	}

	// Convert notes to rates, apply release envelopes and end released voices.
	std::vector<bool> ended(tl.voices.size(), false);
	for(auto &tick : tl.ticks)
	{
		std::vector<VoiceState> kept;
		for(auto st : tick.voices)
		{
			const auto &src = sources[voiceSource[st.voice]];
			const double semis = st.pitch - noteC4;
			// Release handling starts at the key-off.
			const double rel = voiceRelease[st.voice] >= 0 && tick.time >= voiceRelease[st.voice] ? voiceRelease[st.voice] : -1;
			if(ended[st.voice]) continue;
			if(src.key.type == SourceKey::OPL)
			{
				st.pitch = 261.6255653 * std::pow(2.0, semis / 12);
				// Attenuation in TL steps relative to OpenMPT's linear TL scaling.
				const int level = 63 - (tl.patches[src.index][3] & 63);
				const double att = st.volume > 0 ? -20 * std::log10(st.volume) / 0.75 : 63;
				st.volume = level > 0 ? std::clamp(1 - att / level, 0.0, 1.0) : 1;
				if(rel >= 0 && tick.time - rel > 2.0) ended[st.voice] = true;
			} else
			{
				st.pitch = src.rate * std::pow(2.0, semis / 12);
				if(rel >= 0)
				{
					if(src.key.type == SourceKey::SampleData)
						ended[st.voice] = true;
					else
					{
						const size_t k = static_cast<size_t>((tick.time - rel) / releaseStep);
						const double env = k < src.env.size() ? src.env[k] : 0.0;
						if(env < 0.001) ended[st.voice] = true;
						st.volume *= env;
					}
				}
			}
			st.source = src.index;
			if(!ended[st.voice]) kept.push_back(st);
		}
		tick.voices = std::move(kept);
	}
	std::cerr << "Furnace capture: " << tl.length << " s, " << tl.ticks.size() << " ticks, " << tl.voices.size() << " notes, "
			  << tl.samples.size() << " samples, " << tl.patches.size() << " OPL patches.\n";
	return tl;
}
}  // namespace conv
