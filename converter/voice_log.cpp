// Voice recordings of sample chips to a Timeline (see voice_log.h).
#include "voice_log.h"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstdio>

namespace conv
{
namespace vgm
{
// vgm_in.cpp
double PickTickRate(const std::vector<double> &times, bool raise);
double PickTickPhase(const std::vector<double> &times, double tickRate);
}  // namespace vgm

namespace
{
uint32_t U32(const std::string &d, size_t o)
{
	if(o + 4 > d.size()) return 0;
	return uint8_t(d[o]) | uint8_t(d[o + 1]) << 8 | uint8_t(d[o + 2]) << 16 | uint32_t(uint8_t(d[o + 3])) << 24;
}

}  // namespace

std::map<std::string, std::string> PsfTags(const std::string &d)
{
	std::map<std::string, std::string> tags;
	const size_t start = size_t(16) + U32(d, 4) + U32(d, 8);
	if(start + 5 > d.size() || d.compare(start, 5, "[TAG]") != 0) return tags;
	size_t pos = start + 5;
	while(pos < d.size())
	{
		size_t end = d.find('\n', pos);
		if(end == std::string::npos) end = d.size();
		std::string line = d.substr(pos, end - pos);
		pos = end + 1;
		const size_t eq = line.find('=');
		if(eq == std::string::npos) continue;
		auto trim = [](std::string s) {
			while(!s.empty() && uint8_t(s.back()) <= ' ') s.pop_back();
			size_t i = 0;
			while(i < s.size() && uint8_t(s[i]) <= ' ') ++i;
			return s.substr(i);
		};
		std::string name = trim(line.substr(0, eq));
		for(auto &c : name) c = static_cast<char>(std::tolower(uint8_t(c)));
		auto &value = tags[name];
		// Repeated names continue the value on a new line.
		if(!value.empty()) value += '\n';
		value += trim(line.substr(eq + 1));
	}
	return tags;
}

// "1:23:45.6", "3:25", "205.5"
double PsfTime(const std::string &s)
{
	double total = 0, part = 0, frac = 0, scale = 0;
	bool any = false;
	for(char c : s)
	{
		if(c >= '0' && c <= '9')
		{
			any = true;
			if(scale > 0)
			{
				frac += (c - '0') * scale;
				scale /= 10;
			} else
				part = part * 10 + (c - '0');
		} else if(c == ':')
		{
			total = (total + part) * 60;
			part = 0;
		} else if(c == '.' || c == ',')
			scale = 0.1;
		else
			break;
	}
	return any ? total + part + frac : -1;
}

void PsfLength(const std::map<std::string, std::string> &tags, int seconds, double &length, double &fade)
{
	length = seconds;
	fade = 0;
	if(seconds > 0) return;
	auto tag = [&](const char *name) {
		auto it = tags.find(name);
		return it == tags.end() ? -1.0 : PsfTime(it->second);
	};
	length = tag("length");
	fade = std::max(0.0, tag("fade"));
	if(length <= 0)
	{
		length = 120;
		fade = 0;
	}
}
std::vector<bool> VoiceLog::Audible(size_t count) const
{
	std::vector<bool> audible(count);
	for(const auto &s : states)
		if((s.left > 0 || s.right > 0) && s.note <= count) audible[s.note - 1] = true;
	return audible;
}

Timeline BuildVoiceTimeline(const VoiceLog &log, std::vector<Sample> samples, double length, double fade, double tickRate)
{
	Timeline tl;
	tl.channels = log.voices;
	for(size_t i = 0; i < samples.size(); ++i) tl.sampleSlot.push_back(static_cast<int>(i + 1));
	tl.samples = std::move(samples);
	const double total = length + fade;
	if(tickRate <= 0)
	{
		// Twice the driver's rate when outputs allow it: the hardware
		// envelopes get finer steps and key-ons land within a quarter tick.
		tickRate = vgm::PickTickRate(log.writes, true);
		if(tickRate > 150) tickRate /= std::ceil(tickRate / 150);
		if(tickRate <= 75) tickRate *= 2;
	}
	// Ticks sample the voices half a tick after the driver's write bursts. Row
	// j plays at j / rate, so a key-on is at most half a tick early or late.
	const double phase = vgm::PickTickPhase(log.writes, tickRate);
	tl.tickRate = tickRate;
	tl.length = total;
	const size_t ticks = static_cast<size_t>(std::ceil(total * tickRate));
	const int64_t frames = static_cast<int64_t>(log.frameStart.size()) - 1;
	auto frameAt = [&](double t) -> int64_t { return static_cast<int64_t>(std::floor(t / log.frameLength)) - 1; };
	std::vector<int> voiceOf(log.voices, -1);
	std::vector<uint32_t> lastNote(log.voices, 0);
	size_t nextNote = 0;
	for(size_t j = 0; j < ticks; ++j)
	{
		const double at = j / tickRate + phase;
		// Newest key-on per voice within this tick.
		std::vector<uint32_t> trig(log.voices, 0);
		while(nextNote < log.notes.size() && log.notes[nextNote].time <= at)
		{
			trig[log.notes[nextNote].voice] = static_cast<uint32_t>(nextNote + 1);
			++nextNote;
		}
		std::vector<const LoggedState *> rec(log.voices, nullptr);
		const int64_t k = frameAt(at);
		if(k >= 0 && k < frames)
			for(uint32_t i = log.frameStart[k]; i < log.frameStart[k + 1]; ++i) rec[log.states[i].voice] = &log.states[i];
		Tick tick;
		tick.time = j / tickRate;
		for(int v = 0; v < log.voices; ++v)
		{
			const LoggedState *f = rec[v];
			if(trig[v] && (!f || f->note != trig[v]))
			{
				// A note shorter than the tick: take its first snapshot.
				f = nullptr;
				const auto &n = log.notes[trig[v] - 1];
				for(int64_t q = std::max<int64_t>(0, frameAt(n.time)); q < frames && !f && q <= k + 64; ++q)
					for(uint32_t i = log.frameStart[q]; i < log.frameStart[q + 1]; ++i)
						if(log.states[i].voice == v && log.states[i].note == trig[v])
						{
							f = &log.states[i];
							break;
						}
			}
			if(!f || !(log.keep >> v & 1) || log.notes[f->note - 1].sample < 0)
			{
				voiceOf[v] = -1;
				continue;
			}
			const auto &n = log.notes[f->note - 1];
			VoiceState s;
			s.trigger = trig[v] != 0 || f->note != lastNote[v];
			if(voiceOf[v] < 0)
			{
				Voice voice;
				voice.channel = v;
				voice.sample = n.sample + 1;
				tl.voices.push_back(voice);
				voiceOf[v] = static_cast<int>(tl.voices.size() - 1);
				s.trigger = true;
			}
			lastNote[v] = f->note;
			s.voice = voiceOf[v];
			s.source = n.sample;
			s.keyOff = f->release;
			s.pitch = f->pitch;
			double gain = 1;
			if(fade > 0 && tick.time > length) gain = std::max(0.0, 1 - (tick.time - length) / fade);
			const double l = gain * f->left, r = gain * f->right;
			s.volume = std::clamp(std::max(l, r), 0.0, 1.0);
			s.pan = l <= 0 && r <= 0 ? 0 : l >= r ? r / l - 1 : 1 - l / r;
			tick.voices.push_back(s);
		}
		tl.ticks.push_back(std::move(tick));
	}
	return tl;
}

void WriteStereoWav(const std::string &path, const std::vector<int16_t> &pcm, int rate)
{
	FILE *f = std::fopen(path.c_str(), "wb");
	if(!f) return;
	auto le32 = [&](uint32_t v) { std::fwrite(&v, 4, 1, f); };
	auto le16 = [&](uint16_t v) { std::fwrite(&v, 2, 1, f); };
	const uint32_t bytes = static_cast<uint32_t>(pcm.size() * 2);
	std::fwrite("RIFF", 1, 4, f);
	le32(36 + bytes);
	std::fwrite("WAVEfmt ", 1, 8, f);
	le32(16);
	le16(1);
	le16(2);
	le32(rate);
	le32(rate * 4);
	le16(4);
	le16(16);
	std::fwrite("data", 1, 4, f);
	le32(bytes);
	std::fwrite(pcm.data(), 2, pcm.size(), f);
	std::fclose(f);
}

void DumpSamples(const std::vector<Sample> &samples, const std::string &folder)
{
	for(size_t i = 0; i < samples.size(); ++i)
	{
		const auto &s = samples[i];
		char name[96];
		std::snprintf(name, sizeof(name), "/%03zu %s loop %d-%d.wav", i, s.name.c_str(), s.loopStart, s.loopEnd);
		std::vector<int16_t> stereo;
		for(auto x : s.pcm) stereo.insert(stereo.end(), {x, x});
		WriteStereoWav(folder + name, stereo, static_cast<int>(std::lround(s.rate)));
	}
}
}  // namespace conv
