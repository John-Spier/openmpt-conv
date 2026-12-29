// Build a tracker module from a voice timeline, for sound chip input such as
// Furnace modules. Each row is one tick at speed 1. Idle ticks extend the
// previous row with a speed command, notes carry volume, and pitch changes
// between notes become fine portamento, so slides, vibrato and envelopes from
// the chip song keep playing. Larger jumps restart the note at the estimated
// sample position.
#include "stdafx.h"
#include "soundlib/Sndfile.h"
#include "soundlib/mod_specifications.h"
#include "common/FileReader.h"
#include "timeline.h"
#include <cmath>
#include <iostream>
#include <map>
#include <stdexcept>
#include <tuple>

OPENMPT_NAMESPACE_BEGIN

namespace
{
struct ChanState
{
	int voice = -1;
	bool playing = false, keyOff = false;
	int sample = 0;
	double pitch = 0;     // current pitch in semitones relative to the sample's C-5
	int vol = -1, pan = 128;
	double pos = 0;       // estimated play position in samples
};
}  // namespace

void BuildTrackerSong(const conv::Timeline &tl, CSoundFile &song, MODTYPE target)
{
	song.Create(FileReader(), CSoundFile::loadCompleteModule);
	song.ChangeModTypeTo(target == MOD_TYPE_MPT ? MOD_TYPE_MPT : MOD_TYPE_IT);
	song.m_SongFlags.set(SONG_LINEARSLIDES);
	song.m_songName = tl.title;
	song.m_songArtist = mpt::ToUnicode(mpt::Charset::UTF8, tl.author);
	const auto &spec = CSoundFile::GetModSpecifications(target);

	// One pattern channel per chip channel and voice kind, plus two control
	// channels for speed changes and pattern jumps.
	std::map<std::pair<int, conv::Kind>, CHANNELINDEX> chanOf;
	for(const auto &v : tl.voices) chanOf.try_emplace({v.channel, v.kind}, CHANNELINDEX(0));
	CHANNELINDEX next = 0;
	for(auto &[key, c] : chanOf) c = next++;
	const CHANNELINDEX speedChn = next, jumpChn = next + 1, numChannels = next + 2;
	if(numChannels > spec.channelsMax)
		throw std::runtime_error("The song needs " + std::to_string(numChannels) + " channels, but the output format allows " + std::to_string(spec.channelsMax) + ".");
	song.ChnSettings.assign(numChannels, {});

	// Samples: captured PCM first, then OPL patches.
	const size_t numSamples = tl.samples.size() + tl.patches.size();
	if(numSamples > spec.samplesMax)
		throw std::runtime_error("The song needs " + std::to_string(numSamples) + " samples, but the output format allows " + std::to_string(spec.samplesMax) + ".");
	song.m_nSamples = static_cast<SAMPLEINDEX>(numSamples);
	for(size_t i = 0; i < tl.samples.size(); ++i)
	{
		const auto &src = tl.samples[i];
		auto &smp = song.GetSample(static_cast<SAMPLEINDEX>(i + 1));
		smp.Initialize(song.GetType());
		smp.uFlags.set(CHN_16BIT);
		smp.nLength = static_cast<SmpLength>(src.pcm.size());
		smp.nC5Speed = static_cast<uint32>(std::max(1.0, std::round(src.rate)));
		if(!smp.AllocateSample()) throw std::bad_alloc{};
		std::copy(src.pcm.begin(), src.pcm.end(), smp.sample16());
		if(src.loopEnd > src.loopStart) smp.SetLoop(src.loopStart, src.loopEnd, true, src.pingPong, song);
		song.m_szNames[i + 1] = src.name;
	}
	for(size_t i = 0; i < tl.patches.size(); ++i)
	{
		const SAMPLEINDEX index = static_cast<SAMPLEINDEX>(tl.samples.size() + i + 1);
		auto &smp = song.GetSample(index);
		smp.Initialize(song.GetType());
		OPLPatch patch{};
		std::copy(tl.patches[i].begin(), tl.patches[i].end(), patch.begin());
		smp.SetAdlib(true, patch);
		smp.nC5Speed = 8363;  // C-5 plays middle C
		song.m_szNames[index] = "FM " + std::to_string(tl.patchSlot[i]);
	}

	// Classic tempo: tick rate = tempo * 2 / 5. Other players read 8-bit
	// tempos, so faster songs keep every second (third...) tick.
	const double maxRate = std::min<uint32>(spec.tempoMaxInt, target == MOD_TYPE_MPT ? spec.tempoMaxInt : 255) * 0.4, minRate = std::max(1u, spec.tempoMinInt) * 0.4;
	double wanted = tl.tickRate;
	if(wanted > maxRate) wanted /= std::ceil(wanted / maxRate);
	const uint32 tempo = static_cast<uint32>(std::lround(std::clamp(wanted, minRate, maxRate) * 2.5));
	const double rate = tempo * 0.4;
	const auto frames = conv::Resample(tl, rate);
	song.Order().SetDefaultTempoInt(tempo);
	song.Order().SetDefaultSpeed(1);
	const uint32 maxSpeed = std::min<uint32>(spec.speedMax, target == MOD_TYPE_MOD ? 31 : 255);
	const ROWINDEX rowsPerPattern = std::min<ROWINDEX>(spec.patternRowsMax, target == MOD_TYPE_MPT ? 256 : (target == MOD_TYPE_IT ? 200 : 64 * (target == MOD_TYPE_XM ? 4 : 1)));

	PATTERNINDEX pattern = PATTERNINDEX_INVALID;
	ROWINDEX row = 0;
	uint32 speed = 1, lastSpeed = 1;
	ORDERINDEX loopOrder = 0;
	auto cell = [&](CHANNELINDEX c) -> ModCommand & { return *song.Patterns[pattern].GetpModCommand(row, c); };
	auto finishRow = [&] {
		if(pattern == PATTERNINDEX_INVALID) return;
		if(speed != lastSpeed)
		{
			cell(speedChn).command = CMD_SPEED;
			cell(speedChn).param = static_cast<ModCommand::PARAM>(speed);
		}
		lastSpeed = speed;
	};
	auto newPattern = [&] {
		if(song.Order().size() >= spec.ordersMax || song.Patterns.Size() >= spec.patternsMax)
			throw std::runtime_error("The song is too long for the output format. Try MPTM, IT or XM.");
		pattern = song.Patterns.InsertAny(rowsPerPattern);
		if(pattern == PATTERNINDEX_INVALID) throw std::runtime_error("No pattern slot is available.");
		song.Order().push_back(pattern);
		row = 0;
	};
	auto newRow = [&](bool boundary) {
		finishRow();
		if(pattern == PATTERNINDEX_INVALID)
			newPattern();
		else if(row + 1 >= rowsPerPattern || (boundary && row > 0))
		{
			if(row + 1 < rowsPerPattern)
			{
				cell(jumpChn).command = CMD_PATTERNBREAK;
				cell(jumpChn).param = 0;
			}
			newPattern();
		} else
			++row;
		speed = 1;
	};

	std::vector<ChanState> state(numChannels);
	size_t bigJumps = 0;
	for(size_t j = 0; j < frames.frames.size(); ++j)
	{
		const bool boundary = j == frames.loop && j != 0;
		bool rowOpen = false;
		auto get = [&](CHANNELINDEX c) -> ModCommand & {
			if(!rowOpen)
			{
				newRow(boundary);
				rowOpen = true;
			}
			return cell(c);
		};
		const auto &frame = frames.frames[j];
		// The newest note of each pattern channel and kind owns its channel.
		std::map<CHANNELINDEX, const conv::VoiceState *> owner;
		for(const auto &v : frame)
		{
			const CHANNELINDEX c = chanOf.at({tl.voices[v.voice].channel, tl.voices[v.voice].kind});
			auto &o = owner[c];
			if(!o || v.trigger || o->voice < v.voice) o = &v;
		}
		for(CHANNELINDEX c = 0; c < speedChn; ++c)
		{
			auto &st = state[c];
			auto it = owner.find(c);
			if(it == owner.end())
			{
				if(st.playing)
				{
					get(c).note = NOTE_NOTECUT;
					st.playing = false;
					st.voice = -1;
				}
				continue;
			}
			const auto &v = *it->second;
			const bool fm = tl.voices[v.voice].kind == conv::Kind::FM;
			const int sample = fm ? static_cast<int>(tl.samples.size()) + v.source + 1 : v.source + 1;
			const auto &smp = song.GetSample(static_cast<SAMPLEINDEX>(sample));
			const double ref = fm ? 261.6255653 : smp.nC5Speed;
			const double semis = 12.0 * std::log2(std::max(1e-3, v.pitch) / ref);
			const int vol = std::clamp(static_cast<int>(std::lround(v.volume * 64)), 0, 64);
			const int pan = std::clamp(static_cast<int>(std::lround(128 + v.pan * 127)), 0, 255);
			const bool retrigger = v.voice != st.voice || v.trigger || !st.playing;
			auto play = [&](uint32 offset) {
				auto &m = get(c);
				const int note = std::clamp(static_cast<int>(std::lround(semis)) + NOTE_MIDDLEC, int(spec.noteMin), int(spec.noteMax));
				m.note = static_cast<ModCommand::NOTE>(note);
				m.instr = static_cast<ModCommand::INSTR>(sample);
				m.volcmd = VOLCMD_VOLUME;
				m.vol = static_cast<ModCommand::VOL>(vol);
				st.pitch = note - NOTE_MIDDLEC;
				st.vol = vol;
				st.pos = offset;
				if(offset >= 256 && offset < 256 * 256)
				{
					m.command = CMD_OFFSET;
					m.param = static_cast<ModCommand::PARAM>(offset >> 8);
				}
			};
			if(retrigger)
			{
				play(v.offset);
				st.voice = v.voice;
				st.playing = true;
				st.keyOff = false;
				st.sample = sample;
			} else
			{
				const double diff = (semis - st.pitch) * 64.0;  // in 1/64 semitones
				if(std::abs(diff) >= 0.5)
				{
					if(std::abs(diff) > 60)
					{
						// Too far for one fine slide: restart at the current position.
						uint32 offset = static_cast<uint32>(st.pos);
						if(fm || !smp.uFlags[CHN_LOOP] || offset >= smp.nLength) offset = fm ? 0 : std::min<uint32>(offset, smp.nLength);
						play(offset);
						++bigJumps;
					} else
					{
						const int units = static_cast<int>(std::lround(diff));
						const bool extra = std::abs(units) <= 15;
						const int x = extra ? std::abs(units) : std::min(15, static_cast<int>(std::lround(std::abs(diff) / 4)));
						auto &m = get(c);
						m.command = units > 0 ? CMD_PORTAMENTOUP : CMD_PORTAMENTODOWN;
						m.param = static_cast<ModCommand::PARAM>((extra ? 0xE0 : 0xF0) | x);
						st.pitch += (units > 0 ? 1 : -1) * (extra ? x : x * 4) / 64.0;
					}
				}
				if(vol != st.vol)
				{
					auto &m = get(c);
					m.volcmd = VOLCMD_VOLUME;
					m.vol = static_cast<ModCommand::VOL>(vol);
					st.vol = vol;
				}
			}
			if(pan != st.pan)
			{
				auto &m = get(c);
				if(m.command == CMD_NONE)
				{
					m.command = CMD_PANNING8;
					m.param = static_cast<ModCommand::PARAM>(pan);
					st.pan = pan;
				}
			}
			if(fm && v.keyOff && !st.keyOff)
			{
				auto &m = get(c);
				if(m.note == NOTE_NONE)
				{
					m.note = NOTE_KEYOFF;
					st.keyOff = true;
				}
			}
			// Advance the position estimate by one tick.
			if(!fm)
			{
				st.pos += std::pow(2.0, st.pitch / 12.0) * smp.nC5Speed / rate;
				if(smp.uFlags[CHN_LOOP] && smp.nLoopEnd > smp.nLoopStart && st.pos >= smp.nLoopEnd)
					st.pos = smp.nLoopStart + std::fmod(st.pos - smp.nLoopStart, double(smp.nLoopEnd - smp.nLoopStart));
			}
		}
		if(!rowOpen)
		{
			if(pattern == PATTERNINDEX_INVALID || speed >= maxSpeed || boundary)
				newRow(boundary);
			else
				++speed;
		}
		if(j == frames.loop) loopOrder = static_cast<ORDERINDEX>(song.Order().size() - 1);
	}
	if(pattern == PATTERNINDEX_INVALID) newRow(false);
	finishRow();
	cell(jumpChn).command = CMD_POSITIONJUMP;
	cell(jumpChn).param = static_cast<ModCommand::PARAM>(loopOrder);
	// Make the tempo explicit for formats without a header tempo.
	auto &first = *song.Patterns[song.Order()[0]].GetpModCommand(0, jumpChn);
	if(first.command == CMD_NONE && tempo <= 255)
	{
		first.command = CMD_TEMPO;
		first.param = static_cast<ModCommand::PARAM>(tempo);
	}
	song.ChnSettings[speedChn].szName = "Speed";
	song.ChnSettings[jumpChn].szName = "Jumps";
	if(bigJumps) std::cerr << bigJumps << " pitch jumps restart their note, for example arpeggios.\n";
	std::cerr << "Tracker song: " << numChannels << " channels, " << song.Order().size() << " orders at " << rate << " Hz ticks.\n";
}

OPENMPT_NAMESPACE_END
