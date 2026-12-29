#include "stdafx.h"
#include "soundlib/Sndfile.h"
#include "soundlib/OPL.h"
#include "timeline.h"
#include <cmath>
#include <map>

OPENMPT_NAMESPACE_BEGIN

namespace
{
constexpr uint32 captureRate = 44100;

// Records key and frequency registers per tracker channel instead of
// emulating the chip, as OpenMPT's playback tests do.
struct OPLState final : OPL::IRegisterLogger
{
	struct Channel
	{
		uint8 fnumLow = 0, keyBlock = 0;
		bool on = false, edge = false;
	};
	std::array<Channel, MAX_CHANNELS> ch;

	void Port(CHANNELINDEX c, OPL::Register reg, OPL::Value value) override
	{
		if(c >= MAX_CHANNELS) return;
		auto &s = ch[c];
		const auto r = OPL::StripVoiceFromRegister(reg);
		if(r == OPL::FNUM_LOW)
			s.fnumLow = value;
		else if(r == OPL::KEYON_BLOCK)
		{
			const bool on = (value & OPL::KEYON_BIT) != 0;
			if(on && !s.on) s.edge = true;
			s.on = on;
			s.keyBlock = value;
		}
	}
	void MoveChannel(CHANNELINDEX from, CHANNELINDEX to) override
	{
		if(from >= MAX_CHANNELS || to >= MAX_CHANNELS) return;
		ch[to] = ch[from];
		ch[from] = {};
	}
	double Frequency(CHANNELINDEX c) const
	{
		const auto &s = ch[c];
		const int fnum = s.fnumLow | ((s.keyBlock & 3) << 8);
		const int block = (s.keyBlock >> 2) & 7;
		return fnum * 49716.0 / double(1 << (20 - block));
	}
};

struct SlotHistory
{
	int voice = -1;
	const ModSample *sample = nullptr;
	int64 pos = 0, inc = 0;
	SmpLength loopStart = 0, loopEnd = 0;
	bool loop = false, pingPong = false;
	uint16 generation = 0;
};
}  // namespace

conv::Timeline CaptureTimeline(CSoundFile &song, const std::vector<int> &adlibSlots)
{
	conv::Timeline tl;
	tl.adlibSlots = adlibSlots;
	tl.title = song.GetTitle();
	tl.author = mpt::ToCharset(mpt::Charset::UTF8, song.m_songArtist);
	tl.channels = song.GetNumChannels();

	const auto restart = song.GetLength(eNoAdjust).front();

	MixerSettings mixer = song.m_MixerSettings;
	mixer.gdwMixingFreq = captureRate;
	mixer.gnChannels = 2;
	mixer.m_nMaxMixChannels = MAX_CHANNELS;
	song.SetMixerSettings(mixer);
	song.SetRepeatCount(0);
	OPLState opl;
	song.m_opl = std::make_unique<OPL>(opl);
	song.ResetPlayPos();
	const auto subsongs = song.GetAllSubSongs();
	if(!subsongs.empty())
	{
		const auto &sub = subsongs.front();
		song.GetLength(eAdjust, GetLengthTarget(sub.startOrder, sub.startRow).StartPos(sub.sequence, 0, 0));
	}
	song.m_PlayState.m_flags.reset();

	std::map<const ModSample *, int> sampleIndex, patchIndex;
	auto slotOf = [&](const ModSample *s) { return static_cast<int>(s - &song.GetSample(0)); };
	auto source = [&](const ModSample *s, bool fm) -> int {
		auto &index = fm ? patchIndex : sampleIndex;
		if(auto it = index.find(s); it != index.end()) return it->second;
		const int slot = slotOf(s);
		if(fm)
		{
			conv::Patch p{};
			for(size_t i = 0; i < p.size(); ++i) p[i] = s->adlib[i];
			tl.patches.push_back(p);
			tl.patchSlot.push_back(slot);
			return index[s] = static_cast<int>(tl.patches.size() - 1);
		}
		conv::Sample out;
		out.name = song.m_szNames[slot];
		out.rate = std::max<uint32>(1, s->GetSampleRate(song.GetType()));
		out.pcm.resize(s->nLength);
		const int channels = s->GetNumChannels();
		for(SmpLength i = 0; i < s->nLength; ++i)
		{
			int sum = 0;
			for(int c = 0; c < channels; ++c)
				sum += s->uFlags[CHN_16BIT] ? s->sample16()[i * channels + c] : s->sample8()[i * channels + c] * 256;
			out.pcm[i] = static_cast<int16>(sum / channels);
		}
		if(s->uFlags[CHN_LOOP] && s->nLoopEnd > s->nLoopStart)
		{
			out.loopStart = s->nLoopStart;
			out.loopEnd = s->nLoopEnd;
			out.pingPong = s->uFlags[CHN_PINGPONGLOOP];
		} else if(s->HasSustainLoop())
		{
			// Chips cannot leave a loop on key-off. Keep the sustained part.
			out.loopStart = s->nSustainStart;
			out.loopEnd = s->nSustainEnd;
			out.pingPong = s->uFlags[CHN_PINGPONGSUSTAIN];
		}
		tl.samples.push_back(std::move(out));
		tl.sampleSlot.push_back(slot);
		return index[s] = static_cast<int>(tl.samples.size() - 1);
	};
	auto instrumentOf = [&](const ModInstrument *ins) {
		for(INSTRUMENTINDEX i = 1; i <= song.GetNumInstruments(); ++i)
			if(song.Instruments[i] == ins) return int(i);
		return 0;
	};

	std::array<SlotHistory, MAX_CHANNELS> hist;
	const CHANNELINDEX numChannels = song.GetNumChannels();
	const bool globalOnMaster = song.GetPlayConfig().getGlobalVolumeAppliesToMaster();
	double time = 0;
	samplecount_t lastLength = 0;
	bool loopFound = restart.restartOrder == ORDERINDEX_INVALID;
	while(const auto length = song.ReadOneTick())
	{
		auto &chn = song.m_PlayState.Chn;
		const auto &ps = song.m_PlayState;
		if(!loopFound && ps.m_nTickCount == 0 && ps.m_nCurrentOrder == restart.restartOrder && ps.m_nRow == restart.restartRow)
		{
			tl.loopTick = tl.ticks.size();
			loopFound = true;
		}
		if(tl.ticks.empty()) tl.tickRate = double(captureRate) / length;

		// A new note with a New Note Action moves the old note to a background
		// slot. That voice keeps sounding, so keep its identity.
		for(CHANNELINDEX c = 0; c < numChannels; ++c)
		{
			auto &h = hist[c];
			if(chn[c].nnaGeneration == h.generation) continue;
			h.generation = chn[c].nnaGeneration;
			if(h.voice < 0) continue;
			for(CHANNELINDEX b = numChannels; b < MAX_CHANNELS; ++b)
				if(chn[b].nMasterChn == c + 1 && chn[b].nnaGeneration == h.generation)
				{
					hist[b] = h;
					hist[b].generation = 0;
					h.voice = -1;
					break;
				}
		}

		conv::Tick tick;
		tick.time = time;
		for(CHANNELINDEX i = 0; i < MAX_CHANNELS; ++i)
		{
			const auto &c = chn[i];
			auto &h = hist[i];
			const bool fm = c.dwFlags[CHN_ADLIB];
			if(!c.nLength || !c.pModSample || c.dwFlags[CHN_MUTE] || (!fm && !c.pModSample->HasSampleData()))
			{
				h.voice = -1;
				h.sample = nullptr;
				opl.ch[i].edge = false;
				continue;
			}
			// Wait until an OPL voice has a frequency, keeping its key-on edge.
			if(fm && opl.Frequency(i) <= 0)
				continue;
			const auto kind = fm ? conv::Kind::FM : conv::Kind::PCM;
			if(h.voice >= 0 && tl.voices[h.voice].kind != kind) h.voice = -1;
			conv::VoiceState v;
			if(h.voice < 0)
			{
				conv::Voice voice;
				voice.kind = kind;
				voice.channel = i < numChannels ? i : (c.nMasterChn ? c.nMasterChn - 1 : i);
				voice.instrument = instrumentOf(c.pModInstrument);
				voice.sample = slotOf(c.pModSample);
				voice.adlib = fm || std::find(adlibSlots.begin(), adlibSlots.end(), voice.sample) != adlibSlots.end();
				tl.voices.push_back(voice);
				h.voice = static_cast<int>(tl.voices.size() - 1);
				v.trigger = true;
			}
			v.voice = h.voice;
			v.source = source(c.pModSample, fm);
			v.pan = c.dwFlags[CHN_SURROUND] ? 0.0 : std::clamp((c.nRealPan - 128) / 128.0, -1.0, 1.0);
			if(fm)
			{
				auto &o = opl.ch[i];
				if(o.edge) v.trigger = true;
				o.edge = false;
				v.keyOff = !o.on;
				v.pitch = opl.Frequency(i);
				v.volume = std::min(1.0, double(c.nCalcVolume) * c.nGlobalVol * c.nInsVol / double(1 << 26));
			} else
			{
				const int64 pos = c.position.GetRaw();
				if(!v.trigger && h.sample == c.pModSample)
				{
					// A note restart or sample offset moves the play position
					// away from where the previous tick's increment took it.
					int64 expected = h.pos + h.inc * static_cast<int64>(lastLength);
					const int64 start = int64(h.loopStart) << 32, end = int64(h.loopEnd) << 32;
					const int64 tolerance = std::abs(h.inc) * 2 + (int64(4) << 32);
					int64 distance = std::abs(pos - expected);
					if(h.loop && end > start && pos >= start && pos <= end + tolerance && h.pos >= start)
					{
						// Inside a loop, compare positions modulo the loop length. The
						// mixer may leave the position just past the end until it wraps.
						// Ping-pong direction changes are not tracked.
						const int64 len = end - start;
						const int64 d = ((pos - expected) % len + len) % len;
						distance = h.pingPong ? 0 : std::min(d, len - d);
					}
					if(distance > tolerance)
						v.trigger = true;
				} else if(h.sample != c.pModSample)
					v.trigger = true;
				if(v.trigger) v.offset = c.position.GetUInt();
				v.keyOff = c.dwFlags[CHN_KEYOFF] || c.dwFlags[CHN_NOTEFADE];
				v.pitch = std::abs(c.increment.ToDouble()) * captureRate;
				double amp = c.nRealVolume / 16384.0;
				if(globalOnMaster) amp *= ps.m_nGlobalVolume / double(MAX_GLOBAL_VOLUME);
				v.volume = std::clamp(amp, 0.0, 1.0);
				h.pos = pos;
				h.inc = c.increment.GetRaw();
				h.loop = c.dwFlags[CHN_LOOP];
				h.pingPong = c.dwFlags[CHN_PINGPONGLOOP];
				h.loopStart = c.nLoopStart;
				h.loopEnd = c.nLoopEnd;
			}
			h.sample = c.pModSample;
			tick.voices.push_back(v);
		}
		tl.ticks.push_back(std::move(tick));
		time += double(length) / captureRate;
		lastLength = length;
	}
	tl.length = time;
	if(tl.loopTick >= tl.ticks.size()) tl.loopTick = 0;
	return tl;
}

OPENMPT_NAMESPACE_END
