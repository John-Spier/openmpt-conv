// Nintendo DS Nitro Composer SDAT (SSEQ, SBNK, SWAR) from MIDI plus an
// SF2/DLS bank. The SSEQ has a track for each MIDI channel (16 at most),
// notes with lengths at 48 ticks a quarter note, and a goto at the loop end;
// the SBNK an instrument for each bank program the song plays (one region,
// a key split of up to 8 regions, or a drum set over the keys it plays); the
// SWAR the samples as IMA ADPCM (default), PCM8 or PCM16. Envelopes and
// volumes follow in_xsf's SSEQ player (FeOS Sound System), which the NCSF
// input uses.
#include "seq_model.h"
#include "seq_out.h"
#include "console_codecs.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <map>
#include <numeric>
#include <set>
#include <stdexcept>

namespace conv
{
namespace
{
constexpr double TickSeconds = 64.0 * 2728.0 / 33513982.0;  // the sequencer's timer
constexpr double TimerClock = 33513982.0 / 2.0;
constexpr int SseqPpq = 48, MaxTracks = 16, MaxSplits = 8, UnrollMax = 2048;

void Put8(std::string &s, int v) { s.push_back(static_cast<char>(v & 0xFF)); }
void Put16(std::string &s, unsigned v)
{
	Put8(s, v);
	Put8(s, v >> 8);
}
void Put24(std::string &s, unsigned v)
{
	Put16(s, v & 0xFFFF);
	Put8(s, v >> 16);
}
void Put32(std::string &s, uint32_t v)
{
	Put16(s, v & 0xFFFF);
	Put16(s, v >> 16);
}
void Set32(std::string &s, size_t at, uint32_t v)
{
	for(int i = 0; i < 4; ++i) s[at + i] = static_cast<char>(v >> (8 * i));
}
void Align(std::string &s, size_t n)
{
	while(s.size() % n) s.push_back('\0');
}
void VarLen(std::string &s, uint32_t v)
{
	char buf[5];
	int n = 0;
	buf[n++] = static_cast<char>(v & 0x7F);
	while(v >>= 7) buf[n++] = static_cast<char>(0x80 | (v & 0x7F));
	while(n) s.push_back(buf[--n]);
}

// ------------------------------------------------ envelopes (FSS)
int CnvAttack(int a)
{
	static const int lut[] = {0x00, 0x01, 0x05, 0x0E, 0x1A, 0x26, 0x33, 0x3F, 0x49, 0x54, 0x5C, 0x64, 0x6D, 0x74, 0x7B, 0x7F, 0x84, 0x89, 0x8F};
	return a >= 0x6D ? lut[0x7F - a] : 0xFF - a;
}
int CnvFall(int f)
{
	if(f == 0x7F) return 0xFFFF;
	if(f == 0x7E) return 0x3C00;
	if(f < 0x32) return (f << 1) + 1;
	return 0x1E00 / (0x7E - f);
}
int CnvSust(int s)
{
	static const int16_t lut[] = {
		-32768, -722, -721, -651, -601, -562, -530, -503, -480, -460, -442, -425, -410, -396, -383, -371,
		-360, -349, -339, -330, -321, -313, -305, -297, -289, -282, -276, -269, -263, -257, -251, -245,
		-239, -234, -229, -224, -219, -214, -210, -205, -201, -196, -192, -188, -184, -180, -176, -173,
		-169, -165, -162, -158, -155, -152, -149, -145, -142, -139, -136, -133, -130, -127, -125, -122,
		-119, -116, -114, -111, -109, -106, -103, -101, -99, -96, -94, -91, -89, -87, -85, -82,
		-80, -78, -76, -74, -72, -70, -68, -66, -64, -62, -60, -58, -56, -54, -52, -50,
		-49, -47, -45, -43, -42, -40, -38, -36, -35, -33, -31, -30, -28, -27, -25, -23,
		-22, -20, -19, -17, -16, -14, -13, -11, -10, -8, -7, -6, -4, -3, -1, 0};
	return lut[s & 0x7F];
}

struct Adsr
{
	int a, d, s, r;
};

// The SF2 volume envelope as the DS's: attack in timer ticks (simulated),
// decay and release as falls in 1/128 cB a tick, the sustain level in cB.
Adsr ZoneAdsr(const BankZone &z)
{
	static std::vector<int> attackTicks;
	if(attackTicks.empty())
		for(int a = 0; a < 128; ++a)
		{
			const int level = CnvAttack(a);
			int ampl = -723 * 128, ticks = 0;
			while(ampl && ticks < 100000)
			{
				int next = ampl;
				const int old = ampl >> 7;
				do
					next = (next * level) / 256;
				while((next >> 7) == old && next);
				ampl = next;
				++ticks;
			}
			attackTicks.push_back(ticks);
		}
	auto closestTicks = [&](double ms) {
		const double target = ms / 1000.0 / TickSeconds;
		int best = 127;
		double cost = 1e300;
		for(int a = 0; a < 128; ++a)
		{
			const double c = std::abs(std::log((attackTicks[a] + 1.0) / (target + 1.0)));
			if(c < cost)
			{
				cost = c;
				best = a;
			}
		}
		return best;
	};
	// A fall rate (1/128 cB a tick) for a time per 100 dB.
	auto closestFall = [](double ms) {
		if(ms <= 0) return 127;
		const double target = 1000.0 * 128.0 * TickSeconds * 1000.0 / ms;
		int best = 0;
		double cost = 1e300;
		for(int f = 0; f < 128; ++f)
		{
			const double c = std::abs(std::log(CnvFall(f) / target));
			if(c < cost)
			{
				cost = c;
				best = f;
			}
		}
		return best;
	};
	Adsr out;
	out.a = closestTicks(TimecentsToMs(z.attack));
	out.d = closestFall(TimecentsToMs(z.decay));
	out.r = closestFall(TimecentsToMs(z.release));
	const double sustain = std::clamp(z.sustain, 0.0, 1440.0);
	int best = 127;
	for(int s = 1; s < 128; ++s)
		if(std::abs(CnvSust(s) + sustain) < std::abs(CnvSust(best) + sustain)) best = s;
	out.s = sustain >= 723 ? 0 : best;
	return out;
}

// ------------------------------------------------ samples
enum class Encoding
{
	Adpcm,
	Pcm8,
	Pcm16
};

// Hardware loops start and span whole words: silence in front aligns the
// loop start, the loop is repeated (up to 2048 points) or resampled to a
// whole number of words.
struct Aligned
{
	std::vector<int16_t> pcm;
	int loopStart = -1;
	double rate = 0;
};
Aligned AlignSample(const BankSample &s, int block)
{
	Aligned out;
	out.rate = s.rate;
	if(!s.looped)
	{
		out.pcm = s.pcm;
		out.pcm.resize((out.pcm.size() + block - 1) / block * block, 0);
		return out;
	}
	const int length = static_cast<int>(s.loopEnd - s.loopStart);
	int lr = length, k = 1;
	std::vector<int16_t> attack, body;
	if(lr % block)
	{
		k = block / std::gcd(lr, block);
		if(lr * k > UnrollMax)
		{
			k = 1;
			lr = (lr + block - 1) / block * block;
		}
	}
	if(lr != length)
	{
		const double r = double(lr) / length;
		std::tie(attack, body) = ResampleLooped(s.pcm, s.loopStart, s.loopEnd, static_cast<size_t>(std::lround(s.loopStart * r)), lr);
		out.rate = s.rate * r;
	} else
	{
		attack.assign(s.pcm.begin(), s.pcm.begin() + s.loopStart);
		body.assign(s.pcm.begin() + s.loopStart, s.pcm.begin() + s.loopEnd);
	}
	out.pcm.assign((block - attack.size() % block) % block, 0);
	out.pcm.insert(out.pcm.end(), attack.begin(), attack.end());
	out.loopStart = static_cast<int>(out.pcm.size());
	for(int i = 0; i < k; ++i) out.pcm.insert(out.pcm.end(), body.begin(), body.end());
	return out;
}

constexpr int ImaIndex[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};
constexpr int ImaStep[89] = {7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157,
	173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749,
	3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};

void ImaDecode(int nibble, int &index, int &predicted)
{
	const int step = ImaStep[index];
	index = std::clamp(index + ImaIndex[nibble], 0, 88);
	int diff = step >> 3;
	if(nibble & 4) diff += step;
	if(nibble & 2) diff += step >> 1;
	if(nibble & 1) diff += step >> 2;
	predicted = std::clamp(nibble & 8 ? predicted - diff : predicted + diff, -0x8000, 0x7FFF);
}

int ImaNibble(int sample, int index, int predicted)
{
	const int step = ImaStep[index];
	int diff = sample - predicted, nibble = 0;
	if(diff < 0)
	{
		nibble = 8;
		diff = -diff;
	}
	if(diff >= step)
	{
		nibble |= 4;
		diff -= step;
	}
	if(diff >= step >> 1)
	{
		nibble |= 2;
		diff -= step >> 1;
	}
	if(diff >= step >> 2) nibble |= 1;
	return nibble;
}

// The DS's IMA ADPCM: a word of state (first sample, step index), then
// nibbles, low first. The start index is the one that encodes the first
// 64 points best.
std::string EncodeAdpcm(const std::vector<int16_t> &pcm)
{
	int bestIndex = 0;
	int64_t bestError = -1;
	for(int start = 0; start <= 88; start += 4)
	{
		int index = start, predicted = pcm.empty() ? 0 : pcm[0];
		int64_t error = 0;
		for(size_t i = 0; i < std::min<size_t>(64, pcm.size()); ++i)
		{
			ImaDecode(ImaNibble(pcm[i], index, predicted), index, predicted);
			error += int64_t(pcm[i] - predicted) * (pcm[i] - predicted);
		}
		if(bestError < 0 || error < bestError)
		{
			bestError = error;
			bestIndex = start;
		}
	}
	std::string out;
	int predicted = pcm.empty() ? 0 : pcm[0], index = bestIndex;
	Put16(out, static_cast<uint16_t>(predicted));
	Put16(out, static_cast<unsigned>(index));
	for(size_t i = 0; i < pcm.size(); i += 2)
	{
		const int lo = ImaNibble(pcm[i], index, predicted);
		ImaDecode(lo, index, predicted);
		int hi = 0;
		if(i + 1 < pcm.size())
		{
			hi = ImaNibble(pcm[i + 1], index, predicted);
			ImaDecode(hi, index, predicted);
		}
		Put8(out, lo | hi << 4);
	}
	return out;
}

// An SWAV: header and data for one sample at one attenuation.
std::string MakeSwav(const BankSample &s, double gain, double rateScale, Encoding encoding, std::vector<std::string> &warnings)
{
	const int block = encoding == Encoding::Adpcm ? 8 : encoding == Encoding::Pcm8 ? 4 : 2;
	Aligned a = AlignSample(s, block);
	if(gain != 1.0)
		for(auto &v : a.pcm) v = static_cast<int16_t>(std::clamp<long>(std::lround(v * gain), -32768, 32767));
	std::string data;
	if(encoding == Encoding::Adpcm)
		data = EncodeAdpcm(a.pcm);
	else if(encoding == Encoding::Pcm8)
		for(auto v : a.pcm) Put8(data, static_cast<int8_t>(std::clamp((v + 128) >> 8, -128, 127)));
	else
		for(auto v : a.pcm) Put16(data, static_cast<uint16_t>(v));
	Align(data, 4);
	const double rate = a.rate * rateScale;
	const unsigned timer = static_cast<unsigned>(std::clamp<long>(std::lround(TimerClock / rate), 1, 0xFFFF));
	unsigned loopWords = 0;
	if(a.loopStart >= 0)
	{
		const size_t bytes = encoding == Encoding::Adpcm ? 4 + a.loopStart / 2 : encoding == Encoding::Pcm8 ? a.loopStart : 2 * size_t(a.loopStart);
		loopWords = static_cast<unsigned>(bytes / 4);
		if(loopWords > 0xFFFF)
		{
			Warn(warnings, "SDAT: sample '" + s.name + "' starts its loop too late for an SWAV; it plays without its loop.");
			loopWords = 0;
			a.loopStart = -1;
		}
	}
	std::string out;
	Put8(out, static_cast<int>(encoding == Encoding::Adpcm ? 2 : encoding == Encoding::Pcm16 ? 1 : 0));
	Put8(out, a.loopStart >= 0 ? 1 : 0);
	Put16(out, static_cast<unsigned>(std::clamp<long>(std::lround(rate), 1, 0xFFFF)));
	Put16(out, timer);
	Put16(out, loopWords);
	Put32(out, static_cast<uint32_t>(data.size() / 4 - loopWords));
	return out + data;
}

// ------------------------------------------------ instruments
struct Region
{
	int lo, hi;
	const BankZone *zone;
};

// A region of zone z playing as the zone does around root (RootAt).
std::string RegionBytes(int swav, const BankZone &z, double root)
{
	const auto adsr = ZoneAdsr(z);
	std::string s;
	Put16(s, static_cast<unsigned>(swav));
	Put16(s, 0);  // the bank's first wave archive
	Put8(s, std::clamp(static_cast<int>(std::lround(root)), 0, 127));
	Put8(s, adsr.a);
	Put8(s, adsr.d);
	Put8(s, adsr.s);
	Put8(s, adsr.r);
	Put8(s, std::clamp(static_cast<int>(std::lround(64 + z.pan * 64 / 500.0)), 0, 127));
	return s;
}

// ------------------------------------------------ sequence
std::string BuildSseqData(const TrackedSong &song, std::vector<std::string> & /*warnings*/)
{
	// The sequencer steps tempo / 240 ticks each timer tick (192 Hz), 48 ticks
	// a quarter note: at 120 BPM a tick is 10.4 ms. Tempos and lengths are
	// multiplied by the whole factor that keeps the fastest tempo within
	// 240, so a tick is one timer tick (5.2 ms at 120 BPM: factor 2).
	uint32_t fastest = song.tempo;
	for(const auto &e : song.tracks.front())
		if(e.kind == TrackEvent::Tempo) fastest = std::min(fastest, e.value);
	const int factor = std::max(1, static_cast<int>(240.0 / (60e6 / fastest) + 1e-9));
	auto bpm = [&](uint32_t us) { return static_cast<unsigned>(std::clamp<long>(std::lround(60e6 / us * factor), 1, 0xFFFF)); };
	// Tempos are whole BPM; ticks are counted at the rounded tempo, so the
	// song keeps its real timing: each tempo segment's MIDI ticks become
	// real time, then SSEQ ticks at the tempo written for it.
	std::vector<std::pair<uint64_t, uint32_t>> tempos{{0, song.tempo}};
	for(const auto &e : song.tracks.front())
		if(e.kind == TrackEvent::Tempo && e.tick > 0) tempos.emplace_back(e.tick, e.value);
	std::vector<double> segmentStart{0};
	for(size_t i = 1; i < tempos.size(); ++i)
		segmentStart.push_back(segmentStart.back() + double(tempos[i].first - tempos[i - 1].first) / song.division * tempos[i - 1].second / 1e6 * bpm(tempos[i - 1].second) * SseqPpq / 60.0);
	auto at = [&](uint64_t tick) {
		size_t i = std::upper_bound(tempos.begin(), tempos.end(), tick, [](uint64_t v, const auto &p) { return v < p.first; }) - tempos.begin() - 1;
		const double ticks = segmentStart[i] + double(tick - tempos[i].first) / song.division * tempos[i].second / 1e6 * bpm(tempos[i].second) * SseqPpq / 60.0;
		return static_cast<uint32_t>(std::llround(ticks));
	};
	const bool loop = song.loopStart >= 0 && song.loopEnd > song.loopStart && at(song.loopEnd) > at(song.loopStart);
	const uint32_t loopTick = loop ? at(song.loopStart) : 0, loopEnd = loop ? at(song.loopEnd) : 0;
	uint32_t end = at(song.endTick);
	const size_t tracks = song.tracks.size();
	std::vector<std::string> bodies(tracks);
	std::vector<size_t> labels(tracks, 0);
	for(size_t t = 0; t < tracks; ++t)
	{
		auto &out = bodies[t];
		uint32_t now = 0;
		bool labelled = false;
		// The track's state, set again after the loop label so that each
		// pass starts as the first did.
		int program = -1, volume = 127, expression = 127, pan = 64, bend = 0, bendRange = 2;
		uint32_t tempo = song.tempo;
		auto restTo = [&](uint32_t tick) {
			if(loop && !labelled && tick >= loopTick)
			{
				if(loopTick > now)
				{
					Put8(out, 0x80);
					VarLen(out, loopTick - now);
					now = loopTick;
				}
				labels[t] = out.size();
				labelled = true;
				if(program >= 0)
				{
					Put8(out, 0x81);
					VarLen(out, static_cast<uint32_t>(program));
				}
				for(auto [command, value] : {std::pair{0xC1, volume}, {0xD5, expression}, {0xC0, pan}, {0xC4, bend}, {0xC5, bendRange}})
				{
					Put8(out, command);
					Put8(out, value);
				}
				if(t == 0)
				{
					Put8(out, 0xE1);
					Put16(out, bpm(tempo));
				}
			}
			if(tick > now)
			{
				Put8(out, 0x80);
				VarLen(out, tick - now);
				now = tick;
			}
		};
		Put8(out, 0xC7);  // notes do not wait for each other
		Put8(out, 0x00);
		if(t == 0)
		{
			Put8(out, 0xE1);
			Put16(out, bpm(song.tempo));
		}
		for(const auto &e : song.tracks[t])
		{
			uint32_t tick = at(e.tick);
			if(loop && tick >= loopEnd) break;
			restTo(tick);
			switch(e.kind)
			{
			case TrackEvent::Note:
			{
				uint32_t stop = at(e.tick + e.length);
				if(loop) stop = std::min(stop, loopEnd);
				Put8(out, std::clamp(e.a, 0, 127));
				Put8(out, std::clamp(e.b, 1, 127));
				VarLen(out, std::max<uint32_t>(1, stop > tick ? stop - tick : 1));
				break;
			}
			case TrackEvent::Program:
				Put8(out, 0x81);
				VarLen(out, static_cast<uint32_t>(program = e.a));
				break;
			case TrackEvent::Volume:
				Put8(out, 0xC1);
				Put8(out, volume = std::clamp(e.a, 0, 127));
				break;
			case TrackEvent::Expression:
				Put8(out, 0xD5);
				Put8(out, expression = std::clamp(e.a, 0, 127));
				break;
			case TrackEvent::Pan:
				Put8(out, 0xC0);
				Put8(out, pan = std::clamp(e.a, 0, 127));
				break;
			case TrackEvent::Bend:
				Put8(out, 0xC4);
				Put8(out, bend = std::clamp(static_cast<int>(std::lround(e.a / 64.0)), -128, 127));
				break;
			case TrackEvent::BendRange:
				Put8(out, 0xC5);
				Put8(out, bendRange = std::clamp(e.a, 0, 127));
				break;
			case TrackEvent::Tempo:
				Put8(out, 0xE1);
				tempo = e.value;
				Put16(out, bpm(e.value));
				break;
			}
		}
		if(loop)
		{
			restTo(loopEnd);
			Put8(out, 0x94);
			Put24(out, 0);  // patched below: the track's loop label
		} else
		{
			restTo(end);
			Put8(out, 0xFF);
		}
	}
	// Track 0 opens the others: FE mask, then 93 track offset for each.
	std::string head;
	if(tracks > 1)
	{
		Put8(head, 0xFE);
		Put16(head, (1u << tracks) - 1);
		head.append(5 * (tracks - 1), '\0');
	}
	std::string data = head;
	std::vector<size_t> starts(tracks);
	for(size_t t = 0; t < tracks; ++t)
	{
		starts[t] = data.size();
		data += bodies[t];
	}
	for(size_t t = 1; t < tracks; ++t)
	{
		const size_t p = 3 + 5 * (t - 1);
		data[p] = static_cast<char>(0x93);
		data[p + 1] = static_cast<char>(t);
		for(int i = 0; i < 3; ++i) data[p + 2 + i] = static_cast<char>(starts[t] >> (8 * i));
	}
	if(loop)
		for(size_t t = 0; t < tracks; ++t)
		{
			const size_t target = starts[t] + labels[t], p = starts[t] + bodies[t].size() - 3;
			for(int i = 0; i < 3; ++i) data[p + i] = static_cast<char>(target >> (8 * i));
		}
	return data;
}

std::string NitroFile(const char *type, const std::string &blocks, int count)
{
	std::string f(type, 4);
	Put32(f, 0x0100FEFF);
	Put32(f, static_cast<uint32_t>(16 + blocks.size()));
	Put16(f, 16);
	Put16(f, static_cast<unsigned>(count));
	return f + blocks;
}

std::string DataBlock(const std::string &body)
{
	std::string b = "DATA";
	Put32(b, static_cast<uint32_t>(8 + body.size()));
	return b + body;
}
}  // namespace

std::string DsImaAdpcm(const std::vector<int16_t> &pcm) { return EncodeAdpcm(pcm); }

std::vector<Output> WriteSdat(const std::string &midiData, const std::string &bankData, const std::filesystem::path &output, const SeqOptions &options)
{
	std::vector<std::string> warnings;
	const auto midi = ReadMidi(midiData, warnings);
	const auto bank = ReadSoundBank(bankData, warnings);
	const auto song = TrackSong(midi, MaxTracks, warnings);
	const Encoding encoding = options.encoding == "pcm8" ? Encoding::Pcm8 : options.encoding == "pcm16" ? Encoding::Pcm16 : Encoding::Adpcm;
	const double attenScale = bank.dls ? 1.0 : 0.4;

	// Instruments and their waves: one SWAV a sample, attenuation and
	// tuning (the SBNK has no volume, and its base note is a whole key).
	std::map<std::tuple<int, long, long>, int> swavOf;
	std::vector<std::string> swavs;
	auto waveFor = [&](const BankZone &z, double root) {
		const double gain = std::pow(10.0, -std::max(0.0, z.attenuation * attenScale) / 200.0);
		const double rateScale = std::pow(2.0, (std::lround(root) - root) / 12.0);
		const auto key = std::make_tuple(z.sample, std::lround(gain * 1e4), std::lround(rateScale * 1e6));
		auto [it, added] = swavOf.try_emplace(key, static_cast<int>(swavs.size()));
		if(added) swavs.push_back(MakeSwav(bank.samples[z.sample], gain, rateScale, encoding, warnings));
		return it->second;
	};
	std::vector<std::string> instruments;  // (record byte, data)
	std::vector<int> records;
	int splitsMerged = 0, silentWave = -1;
	for(const auto &p : song.programs)
	{
		const BankInstrument *ins = FindInstrument(bank, p.drum ? 128 : p.bank, p.program, p.drum, warnings);
		std::string data;
		int record = 0;
		if(!ins || p.notes.empty())
		{
			// FindInstrument warned
		} else if(p.drum)
		{
			// Drum set: a region for each key from the lowest to the highest
			// played key that has a zone. Keys between without one play a
			// silent wave: readers such as VGMTrans ignore the "no region"
			// record and play wave 0.
			std::vector<std::pair<int, const BankZone *>> keys;
			for(int k : p.notes)
				if(const BankZone *z = ZoneFor(*ins, k)) keys.emplace_back(k, z);
			if(keys.empty())
			{
				Warn(warnings, "SDAT: no zone of '" + ins->name + "' covers the notes it plays.");
				records.push_back(0);
				instruments.emplace_back();
				continue;
			}
			const int lo = keys.front().first, hi = keys.back().first;
			record = 16;
			Put8(data, lo);
			Put8(data, hi);
			for(int k = lo; k <= hi; ++k)
			{
				const auto it = std::find_if(keys.begin(), keys.end(), [k](const auto &e) { return e.first == k; });
				Put16(data, 1);
				if(it != keys.end())
				{
					const double root = RootAt(*it->second, k);
					data += RegionBytes(waveFor(*it->second, root), *it->second, root);
				} else
				{
					if(silentWave < 0)
					{
						silentWave = static_cast<int>(swavs.size());
						BankSample silence;
						silence.name = "silence";
						silence.pcm.assign(16, 0);
						silence.rate = 8000;
						swavs.push_back(MakeSwav(silence, 1.0, 1.0, encoding, warnings));
					}
					data += RegionBytes(silentWave, BankZone{}, 60);
				}
			}
		} else
		{
			// Melodic: runs of played keys with the same zone, merged to 8.
			std::vector<Region> regions;
			for(int k : p.notes)
			{
				const BankZone *z = ZoneFor(*ins, k);
				if(!z) continue;
				if(!regions.empty() && regions.back().zone == z)
					regions.back().hi = k;
				else
					regions.push_back({k, k, z});
			}
			while(regions.size() > MaxSplits)
			{
				// Merge the neighbours whose zone stretches least over both.
				size_t best = 0;
				double bestCost = 1e300;
				for(size_t i = 0; i + 1 < regions.size(); ++i)
					for(int keep = 0; keep < 2; ++keep)
					{
						const auto *z = (keep ? regions[i + 1] : regions[i]).zone;
						const double root = RootAt(*z, (regions[i].lo + regions[i + 1].hi) / 2.0);
						const double cost = std::max(std::abs(regions[i].lo - root), std::abs(regions[i + 1].hi - root));
						if(cost < bestCost)
						{
							bestCost = cost;
							best = i * 2 + keep;
						}
					}
				const size_t i = best / 2;
				regions[i].zone = (best & 1) ? regions[i + 1].zone : regions[i].zone;
				regions[i].hi = regions[i + 1].hi;
				regions.erase(regions.begin() + i + 1);
				++splitsMerged;
			}
			if(regions.empty())
				Warn(warnings, "SDAT: no zone of '" + ins->name + "' covers the notes it plays.");
			else if(regions.size() == 1)
			{
				record = 1;
				const double root = RootAt(*regions[0].zone, (regions[0].lo + regions[0].hi) / 2.0);
				data = RegionBytes(waveFor(*regions[0].zone, root), *regions[0].zone, root);
			} else
			{
				record = 17;
				for(size_t i = 0; i < MaxSplits; ++i) Put8(data, i + 1 < regions.size() ? regions[i + 1].lo - 1 : (i + 1 == regions.size() ? 127 : 0));
				for(const auto &r : regions)
				{
					Put16(data, 1);
					const double root = RootAt(*r.zone, (r.lo + r.hi) / 2.0);
					data += RegionBytes(waveFor(*r.zone, root), *r.zone, root);
				}
			}
		}
		records.push_back(record);
		instruments.push_back(data);
	}
	if(splitsMerged) Warn(warnings, "SDAT: " + std::to_string(splitsMerged) + " key splits merged (8 a key split instrument).");
	if(swavs.empty()) throw std::runtime_error("Nothing in the song can be played with its sound bank.");

	// SBNK
	std::string sbnk;
	{
		std::string body(32, '\0');
		Put32(body, static_cast<uint32_t>(instruments.size()));
		const size_t table = body.size();
		body.append(4 * instruments.size(), '\0');
		for(size_t i = 0; i < instruments.size(); ++i)
		{
			const size_t offset = 16 + 8 + body.size();  // from the SBNK start
			body[table + 4 * i] = static_cast<char>(records[i]);
			if(records[i])
			{
				body[table + 4 * i + 1] = static_cast<char>(offset);
				body[table + 4 * i + 2] = static_cast<char>(offset >> 8);
				body += instruments[i];
			}
		}
		Align(body, 4);
		sbnk = NitroFile("SBNK", DataBlock(body), 1);
	}
	// SWAR
	std::string swar;
	{
		std::string body(32, '\0');
		Put32(body, static_cast<uint32_t>(swavs.size()));
		const size_t table = body.size();
		body.append(4 * swavs.size(), '\0');
		for(size_t i = 0; i < swavs.size(); ++i)
		{
			Set32(body, table + 4 * i, static_cast<uint32_t>(16 + 8 + body.size()));
			body += swavs[i];
			Align(body, 4);
		}
		swar = NitroFile("SWAR", DataBlock(body), 1);
	}
	// SSEQ
	std::string sseq;
	{
		const std::string data = BuildSseqData(song, warnings);
		std::string block = "DATA";
		Put32(block, static_cast<uint32_t>(12 + data.size()));
		Put32(block, 0x1C);
		block += data;
		Align(block, 4);
		sseq = NitroFile("SSEQ", block, 1);
	}

	// SDAT: SYMB, INFO, FAT, FILE.
	const std::vector<std::string> files{sseq, sbnk, swar};
	std::string name = output.stem().string();
	for(auto &c : name)
		if(!std::isalnum(static_cast<unsigned char>(c))) c = '_';
	std::string symb;
	{
		symb = "SYMB";
		Put32(symb, 0);
		const size_t records = symb.size();
		symb.append(4 * 8 + 24, '\0');
		const std::vector<std::string> names[8] = {{"SEQ_" + name}, {}, {"BANK_" + name}, {"WAVE_" + name}, {"PLAYER_0"}, {}, {}, {}};
		std::vector<std::pair<size_t, std::string>> strings;
		for(int r = 0; r < 8; ++r)
		{
			Set32(symb, records + 4 * r, static_cast<uint32_t>(symb.size()));
			Put32(symb, static_cast<uint32_t>(names[r].size()));
			for(const auto &n : names[r])
			{
				strings.emplace_back(symb.size(), n);
				Put32(symb, 0);
			}
		}
		for(const auto &[at, text] : strings)
		{
			Set32(symb, at, static_cast<uint32_t>(symb.size()));
			symb += text;
			symb.push_back('\0');
		}
		Align(symb, 4);
		Set32(symb, 4, static_cast<uint32_t>(symb.size()));
	}
	std::string info;
	{
		info = "INFO";
		Put32(info, 0);
		const size_t records = info.size();
		info.append(4 * 8 + 24, '\0');
		auto record = [&](int r, const std::vector<std::string> &entries) {
			Set32(info, records + 4 * r, static_cast<uint32_t>(info.size()));
			Put32(info, static_cast<uint32_t>(entries.size()));
			const size_t offsets = info.size();
			info.append(4 * entries.size(), '\0');
			for(size_t i = 0; i < entries.size(); ++i)
			{
				Set32(info, offsets + 4 * i, static_cast<uint32_t>(info.size()));
				info += entries[i];
			}
		};
		std::string seqEntry, bankEntry, waveEntry, playerEntry;
		Put16(seqEntry, 0);  // file 0
		Put16(seqEntry, 0);
		Put16(seqEntry, 0);  // bank 0
		Put8(seqEntry, 127);
		Put8(seqEntry, 64);  // channel priority
		Put8(seqEntry, 32);  // player priority
		Put8(seqEntry, 0);   // player 0
		Put16(seqEntry, 0);
		Put16(bankEntry, 1);
		Put16(bankEntry, 0);
		Put16(bankEntry, 0);  // wave archive 0
		for(int i = 0; i < 3; ++i) Put16(bankEntry, 0xFFFF);
		Put32(waveEntry, 2);
		Put16(playerEntry, 1);
		Put16(playerEntry, 0xFFFF);
		Put32(playerEntry, 0);
		record(0, {seqEntry});
		record(1, {});
		record(2, {bankEntry});
		record(3, {waveEntry});
		record(4, {playerEntry});
		record(5, {});
		record(6, {});
		record(7, {});
		Align(info, 4);
		Set32(info, 4, static_cast<uint32_t>(info.size()));
	}
	const size_t fatSize = 12 + 16 * files.size();
	size_t symbAt = 0x40, infoAt = symbAt + symb.size(), fatAt = infoAt + info.size(), fileAt = fatAt + fatSize;
	std::string fat = "FAT ";
	Put32(fat, static_cast<uint32_t>(fatSize));
	Put32(fat, static_cast<uint32_t>(files.size()));
	std::string fileBlock = "FILE";
	Put32(fileBlock, 0);
	Put32(fileBlock, static_cast<uint32_t>(files.size()));
	Put32(fileBlock, 0);
	for(const auto &f : files)
	{
		while((fileAt + fileBlock.size()) % 32) fileBlock.push_back('\0');
		Put32(fat, static_cast<uint32_t>(fileAt + fileBlock.size()));
		Put32(fat, static_cast<uint32_t>(f.size()));
		Put32(fat, 0);
		Put32(fat, 0);
		fileBlock += f;
	}
	Align(fileBlock, 4);
	Set32(fileBlock, 4, static_cast<uint32_t>(fileBlock.size()));
	std::string sdat = "SDAT";
	Put32(sdat, 0x0100FEFF);
	Put32(sdat, static_cast<uint32_t>(fileAt + fileBlock.size()));
	Put16(sdat, 0x40);
	Put16(sdat, 4);
	for(auto [at, size] : {std::pair{symbAt, symb.size()}, {infoAt, info.size()}, {fatAt, fat.size()}, {fileAt, fileBlock.size()}})
	{
		Put32(sdat, static_cast<uint32_t>(at));
		Put32(sdat, static_cast<uint32_t>(size));
	}
	sdat.append(16, '\0');
	sdat += symb + info + fat + fileBlock;

	for(const auto &w : warnings) std::cerr << "Warning: " << w << '\n';
	size_t waveBytes = 0;
	for(const auto &w : swavs) waveBytes += w.size();
	const char *what = encoding == Encoding::Adpcm ? "IMA ADPCM" : encoding == Encoding::Pcm8 ? "PCM8" : "PCM16";
	std::cerr << "SDAT: " << song.tracks.size() << " tracks, " << song.programs.size() << " instruments, " << swavs.size() << " " << what << " waves (" << waveBytes << " bytes).\n";
	if(options.psmBank)
	{
		// The bank of a PSM sequence: the SBNK and SWAR as files.
		auto base = output;
		return {{base.replace_extension(".sbnk"), sbnk}, {base.replace_extension(".swar"), swar}};
	}
	return {{output, sdat}};
}
}  // namespace conv
