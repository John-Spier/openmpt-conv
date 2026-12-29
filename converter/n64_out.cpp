// Nintendo 64 SDK (libultra) audio from MIDI plus an SF2/DLS bank: a bank
// file (.ctl: ALBankFile, one bank) with its wave table (.tbl), and a
// sequence bank (.sbk: ALSeqFile) holding the song as compressed MIDI for
// ALCSPlayer. Layouts are libaudio.h's (big-endian; offsets from the
// file's start, which alBnkfNew turns into pointers, so every flags field
// is 0); the compressed MIDI is the one cseq.c reads (16 track offsets and
// the division, note-ons with their length, metas without a length byte
// (FF 51 tt tt tt, FF 2F), FF 2E / FF 2D loops whose count and offset
// bytes are read raw, back-references FE hi lo length, FE escaped as
// FE FE). Samples are VADPCM (default; a 1 + 4 predictor codebook designed
// from each sample) or 16-bit PCM (--pcm16), pitched by key base and
// detune for a 22050 Hz output. Measured with Cruis'n World's player
// through lazyusf2 (bin/n64play.py) and read back with the N64 Soundbank
// Tool's code (bin/n64rom.py): the player squares velocity and CC7 itself,
// a program change resets the channel's volume and pan, pan is constant
// power.
#include "seq_model.h"
#include "seq_out.h"
#include "console_codecs.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <map>
#include <stdexcept>
#include <tuple>
#include <unordered_map>

namespace conv
{
namespace
{
constexpr double MaxRatio = 1.99;   // the synthesizer's resampler stays under 2x
// The player's output rate (--n64-rate) is ALBank.sampleRate, the rate keyBase
// and detune are reckoned at, and the rate the resampler limit applies to.
// 22050 Hz is the lowest rate games commonly run at.
constexpr unsigned DefaultOutputRate = 22050;
constexpr int Order = 2, Predictors = 5;  // predictor 0 is all zeros (frames entered with another history)

void Put8(std::string &s, int v) { s.push_back(static_cast<char>(v & 0xFF)); }
void Be16(std::string &s, int v)
{
	Put8(s, v >> 8);
	Put8(s, v);
}
void Be32(std::string &s, uint32_t v)
{
	Be16(s, static_cast<int>(v >> 16));
	Be16(s, static_cast<int>(v & 0xFFFF));
}
void SetBe32(std::string &s, size_t at, uint32_t v)
{
	for(int i = 0; i < 4; ++i) s[at + i] = static_cast<char>(v >> (24 - 8 * i));
}
void Align(std::string &s, size_t n)
{
	while(s.size() % n) s.push_back('\0');
}

// ------------------------------------------------ VADPCM
using Book = std::array<std::array<std::array<int, 8>, Order>, Predictors>;  // [predictor][history][output]

// The decoder (as the RSP's and the N64 Soundbank Tool's decode_8): 8
// outputs from the two previous ones, the scaled nibbles and the book.
void Decode8(const std::array<std::array<int, 8>, Order> &b, const int *residual, int &h2, int &h1, int16_t *out)
{
	for(int i = 0; i < 8; ++i)
	{
		int64_t total = int64_t(b[0][i]) * h2 + int64_t(b[1][i]) * h1;
		for(int j = 0; j < i; ++j) total += int64_t(residual[j]) * b[1][i - 1 - j];
		const int64_t v = ((int64_t(residual[i]) << 11) + total) >> 11;
		out[i] = static_cast<int16_t>(std::clamp<int64_t>(v, -32768, 32767));
	}
	h2 = out[6];
	h1 = out[7];
}

// The book entries of a second-order predictor x[n] = a1 x[n-1] + a2 x[n-2]:
// row 0 the response to x[-2], row 1 to x[-1] (and so to a residual).
std::array<std::array<int, 8>, Order> PredictorRows(double a1, double a2)
{
	std::array<std::array<int, 8>, Order> rows{};
	double y1m1 = 1, y1m2 = 0, y2m1 = 0, y2m2 = 1;  // responses' previous values
	for(int i = 0; i < 8; ++i)
	{
		const double y1 = a1 * y1m1 + a2 * y1m2, y2 = a1 * y2m1 + a2 * y2m2;
		rows[1][i] = static_cast<int>(std::clamp(std::lround(y1 * 2048), -32768L, 32767L));
		rows[0][i] = static_cast<int>(std::clamp(std::lround(y2 * 2048), -32768L, 32767L));
		y1m2 = y1m1, y1m1 = y1;
		y2m2 = y2m1, y2m1 = y2;
	}
	return rows;
}

// Codebook design: each 16-point frame's autocorrelation; predictors by
// splitting and k-means under each frame's own prediction error (within
// the stability triangle's edge: a sine is a2 = -1, and the residuals
// correct what an 8-point response drifts).
Book DesignBook(const std::vector<int16_t> &pcm)
{
	struct Stats
	{
		double r00, r01, r11, r0, r1;  // E[x1 x1], E[x1 x2], E[x2 x2], E[x x1], E[x x2]
	};
	std::vector<Stats> frames;
	for(size_t f = 0; f + 16 <= pcm.size(); f += 16)
	{
		Stats s{};
		double energy = 0;
		for(size_t n = f; n < f + 16; ++n)
		{
			const double x = pcm[n], x1 = n >= 1 ? pcm[n - 1] : 0, x2 = n >= 2 ? pcm[n - 2] : 0;
			s.r00 += x1 * x1, s.r01 += x1 * x2, s.r11 += x2 * x2, s.r0 += x * x1, s.r1 += x * x2;
			energy += x * x;
		}
		if(energy > 16 * 64.0) frames.push_back(s);
	}
	auto solve = [](const Stats &s, double &a1, double &a2) {
		const double det = s.r00 * s.r11 - s.r01 * s.r01;
		if(std::abs(det) < 1e-6 * (s.r00 * s.r11 + 1))
		{
			a1 = s.r00 > 0 ? s.r0 / s.r00 : 0, a2 = 0;
		} else
		{
			a1 = (s.r0 * s.r11 - s.r1 * s.r01) / det;
			a2 = (s.r1 * s.r00 - s.r0 * s.r01) / det;
		}
		a2 = std::clamp(a2, -1.0, 1.0);
		a1 = std::clamp(a1, a2 - 1, 1 - a2);  // the stability triangle: |a1| <= 1 - a2
	};
	auto cost = [](const Stats &s, double a1, double a2) {  // the prediction error, less the frame's energy
		return -2 * (a1 * s.r0 + a2 * s.r1) + a1 * a1 * s.r00 + 2 * a1 * a2 * s.r01 + a2 * a2 * s.r11;
	};
	std::vector<std::pair<double, double>> centres;
	{
		Stats all{};
		for(const auto &s : frames) all.r00 += s.r00, all.r01 += s.r01, all.r11 += s.r11, all.r0 += s.r0, all.r1 += s.r1;
		double a1 = 0, a2 = 0;
		if(!frames.empty()) solve(all, a1, a2);
		centres.push_back({a1, a2});
	}
	while(centres.size() < Predictors - 1)
	{
		std::vector<std::pair<double, double>> next;
		for(const auto &[a1, a2] : centres)
		{
			next.push_back({a1 * 1.02 + 0.01, a2 * 0.98});
			next.push_back({a1 * 0.98 - 0.01, a2 * 1.02});
		}
		centres = next;
		for(int iteration = 0; iteration < 12 && !frames.empty(); ++iteration)
		{
			std::vector<Stats> sums(centres.size());
			std::vector<int> counts(centres.size());
			for(const auto &s : frames)
			{
				size_t best = 0;
				double bestCost = 1e300;
				for(size_t c = 0; c < centres.size(); ++c)
				{
					const double e = cost(s, centres[c].first, centres[c].second);
					if(e < bestCost) bestCost = e, best = c;
				}
				auto &sum = sums[best];
				sum.r00 += s.r00, sum.r01 += s.r01, sum.r11 += s.r11, sum.r0 += s.r0, sum.r1 += s.r1;
				++counts[best];
			}
			for(size_t c = 0; c < centres.size(); ++c)
				if(counts[c]) solve(sums[c], centres[c].first, centres[c].second);
		}
	}
	Book book{};
	for(size_t c = 0; c < centres.size() && c + 1 < Predictors; ++c) book[c + 1] = PredictorRows(centres[c].first, centres[c].second);

	return book;
}

// Encodes 16-point frames (pcm.size() a multiple of 16), trying every
// predictor and scale against the decoder; frames listed in zeroFrames use
// the zero predictor. decoded receives what the decoder will play.
std::string EncodeVadpcm(const std::vector<int16_t> &pcm, const Book &book, size_t zeroFrame, std::vector<int16_t> &decoded)
{
	std::string out;
	decoded.assign(pcm.size(), 0);
	int h2 = 0, h1 = 0;
	for(size_t f = 0; f + 16 <= pcm.size(); f += 16)
	{
		double best = 1e300;
		std::string bestBytes;
		int bestH2 = 0, bestH1 = 0;
		int16_t bestOut[16];
		const int first = f == 0 || f / 16 == zeroFrame ? 0 : 0, last = f == 0 || f / 16 == zeroFrame ? 0 : Predictors - 1;
		for(int p = first; p <= last; ++p)
			for(int scale = 0; scale <= 12; ++scale)
			{
				int a2 = h2, a1 = h1;
				std::string bytes(9, '\0');
				bytes[0] = static_cast<char>(scale << 4 | p);
				int16_t o[16];
				double err = 0;
				for(int half = 0; half < 2 && err < best; ++half)
				{
					int residual[8];
					// Each nibble chosen in turn from the outputs so far.
					for(int i = 0; i < 8; ++i)
					{
						int64_t total = int64_t(book[p][0][i]) * a2 + int64_t(book[p][1][i]) * a1;
						for(int j = 0; j < i; ++j) total += int64_t(residual[j]) * book[p][1][i - 1 - j];
						const double want = (double(pcm[f + half * 8 + i]) * 2048 - total) / 2048.0;
						int n = static_cast<int>(std::lround(want / (1 << scale)));
						n = std::clamp(n, -8, 7);
						// The neighbour may do better after clamping of the output.
						double bestE = 1e300;
						int pick = n;
						for(int c = std::max(-8, n - 1); c <= std::min(7, n + 1); ++c)
						{
							const int64_t v = std::clamp<int64_t>(((int64_t(c * (1 << scale)) << 11) + total) >> 11, -32768, 32767);
							const double e = double(v - pcm[f + half * 8 + i]) * (v - pcm[f + half * 8 + i]);
							if(e < bestE) bestE = e, pick = c;
						}
						residual[i] = pick * (1 << scale);
						const int k = half * 8 + i;
						bytes[1 + k / 2] = static_cast<char>(bytes[1 + k / 2] | ((pick & 15) << (k & 1 ? 0 : 4)));
					}
					Decode8(book[p], residual, a2, a1, o + half * 8);
					for(int i = 0; i < 8; ++i) err += double(o[half * 8 + i] - pcm[f + half * 8 + i]) * (o[half * 8 + i] - pcm[f + half * 8 + i]);
				}
				if(err < best)
				{
					best = err, bestBytes = bytes, bestH2 = a2, bestH1 = a1;
					std::copy(o, o + 16, bestOut);
				}
			}
		out += bestBytes;
		h2 = bestH2, h1 = bestH1;
		std::copy(bestOut, bestOut + 16, decoded.begin() + f);
	}
	return out;
}

// ------------------------------------------------ samples
struct Wave
{
	const BankSample *source = nullptr;
	double rate = 0;  // wanted, then the points' rate
	double maxUp = 0; // semitones above the root it is played
	std::vector<int16_t> pcm;
	bool looped = false;
	uint32_t loopStart = 0, loopEnd = 0;
	std::string data;  // in the .tbl
	Book book{};
	std::array<int16_t, 16> loopState{};
	uint32_t tblOffset = 0, ctlOffset = 0;
	double snr = 0;  // of the VADPCM against the points
};

// The sample at a rate on whole 16-point frames: the loop start on a frame
// (silence in front) and its length a whole number of frames (a short loop
// repeated first).
void PlanWave(Wave &w, double rate, bool pcm16)
{
	const auto &src = *w.source;
	const double r = rate / src.rate;
	std::vector<int16_t> pcm;
	w.looped = src.looped && src.loopEnd > src.loopStart + 1;
	if(w.looped)
	{
		const size_t length = src.loopEnd - src.loopStart;
		size_t repeats = 1;
		double bestError = 1e300;
		for(size_t k = 1; k * length <= 4096 || k == 1; ++k)
		{
			const double exact = k * length * r;
			const double error = std::abs(std::max(1.0, std::round(exact / 16)) * 16 / exact - 1);
			if(error < bestError - 1e-9) bestError = error, repeats = k;
			if(error < 0.01) break;
		}
		std::vector<int16_t> unrolled(src.pcm.begin(), src.pcm.begin() + src.loopStart);
		for(size_t k = 0; k < repeats; ++k) unrolled.insert(unrolled.end(), src.pcm.begin() + src.loopStart, src.pcm.begin() + src.loopEnd);
		const size_t loopIn = repeats * length;
		const size_t loopOut = static_cast<size_t>(std::max(1.0, std::round(loopIn * r / 16))) * 16;
		const double actual = double(loopOut) / loopIn;
		auto [attack, body] = ResampleLooped(unrolled, src.loopStart, unrolled.size(), static_cast<size_t>(std::lround(src.loopStart * actual)), loopOut);
		pcm.assign((16 - attack.size() % 16) % 16, 0);
		pcm.insert(pcm.end(), attack.begin(), attack.end());
		w.loopStart = static_cast<uint32_t>(pcm.size());
		pcm.insert(pcm.end(), body.begin(), body.end());
		w.loopEnd = static_cast<uint32_t>(pcm.size());
		w.rate = src.rate * actual;
	} else
	{
		const size_t n = std::max<size_t>(16, static_cast<size_t>(std::lround(src.pcm.size() * r)));
		pcm = ResampleOneShot(src.pcm, src.pcm.size(), n);
		pcm.resize((pcm.size() + 15) / 16 * 16, 0);
		w.rate = src.rate * double(n) / std::max<size_t>(1, src.pcm.size());
	}
	w.pcm = std::move(pcm);
	if(pcm16)
	{
		w.data.clear();
		for(auto v : w.pcm) Be16(w.data, v);
		return;
	}
	w.book = DesignBook(w.pcm);
	std::vector<int16_t> decoded;
	w.data = EncodeVadpcm(w.pcm, w.book, w.looped ? w.loopStart / 16 : SIZE_MAX, decoded);
	{
		double signal = 0, noise = 0;
		for(size_t i = 0; i < w.pcm.size(); ++i) signal += double(w.pcm[i]) * w.pcm[i], noise += double(decoded[i] - w.pcm[i]) * (decoded[i] - w.pcm[i]);
		w.snr = 10 * std::log10((signal + 1) / (noise + 1));
	}
	// The decoder's state at the loop jump: the end of the loop as decoded.
	if(w.looped)
		for(int i = 0; i < 16; ++i) w.loopState[i] = decoded[w.loopEnd - 16 + i];
}

// ------------------------------------------------ bank
struct Sound
{
	const BankZone *zone;
	Wave *wave;
	int keyLo, keyHi, velLo, velHi;
	double root;  // the fractional key that plays the sample at its own pitch
};

double Ms(double timecents) { return timecents <= -12000 ? 0.0 : TimecentsToMs(timecents); }

// Velocity and CC7 as they are: the sequence player squares them itself
// (measured: velocity 96, 64, 32 at -9.6, -23.9, -48.4 dB with them squared
// first). CC11 is folded into CC7 (the player has no expression).
int Level(double v) { return std::clamp(static_cast<int>(std::lround(v)), 0, 127); }

}  // namespace

std::string VadpcmSample(const std::vector<int16_t> &pcm, int64_t loopStart)
{
	const Book book = DesignBook(pcm);
	std::vector<int16_t> decoded;
	const std::string frames = EncodeVadpcm(pcm, book, loopStart >= 0 ? static_cast<size_t>(loopStart) / 16 : SIZE_MAX, decoded);
	std::string out;
	Be16(out, Order);
	Be16(out, Predictors);
	for(const auto &pred : book)
		for(const auto &row : pred)
			for(int v : row) Be16(out, v);
	// The decoder's state at the loop jump: the end of the loop as decoded.
	for(int i = 0; i < 16; ++i) Be16(out, loopStart >= 0 && pcm.size() >= 16 ? decoded[pcm.size() - 16 + i] : 0);
	return out + frames;
}
std::vector<Output> WriteN64(const std::string &midiData, const std::string &bankData, const std::filesystem::path &output, const SeqOptions &options)
{
	std::vector<std::string> warnings;
	const auto midi = ReadMidi(midiData, warnings);
	const auto bank = ReadSoundBank(bankData, warnings);
	const auto song = TrackSong(midi, 16, warnings);
	const bool pcm16 = options.encoding == "pcm16";
	const double attenScale = bank.dls ? 1.0 : 0.4;
	const double outputRate = options.outputRate ? options.outputRate : DefaultOutputRate, bankRate = outputRate;

	// Instruments: a song program each (its program change number); a run
	// of played keys with one zone is a sound, a drum key one of its own
	// (a sound plays its keys at 100 cents a key from its root).
	std::map<const BankSample *, Wave> waves;
	std::vector<std::vector<Sound>> programs(song.programs.size());
	for(size_t p = 0; p < song.programs.size(); ++p)
	{
		const auto &prog = song.programs[p];
		const BankInstrument *ins = FindInstrument(bank, prog.drum ? 128 : prog.bank, prog.program, prog.drum, warnings);
		if(!ins) continue;
		auto &sounds = programs[p];
		for(int k : prog.notes)
		{
			const BankZone *z = ZoneFor(*ins, k);
			if(!z || z->sample < 0) continue;
			if(!prog.drum && z->scaleTuning == 100 && !sounds.empty() && sounds.back().zone == z && sounds.back().keyHi == k - 1)
			{
				sounds.back().keyHi = k;
				continue;
			}
			auto &w = waves[&bank.samples[z->sample]];
			w.source = &bank.samples[z->sample];
			sounds.push_back({z, &w, k, k, 0, 127, RootAt(*z, k)});
		}
		for(auto &s : sounds)
			s.wave->maxUp = std::max(s.wave->maxUp, s.keyHi + std::clamp(prog.bendRange, 0, 24) - s.root);
	}
	if(waves.empty()) throw std::runtime_error("Nothing in the song can be played with its sound bank.");
	for(auto &[src, w] : waves)
		PlanWave(w, std::min(src->rate, outputRate * MaxRatio / std::pow(2.0, std::max(0.0, w.maxUp) / 12.0)), pcm16);

	// The .tbl: the waves, 16-byte aligned.
	std::string tbl;
	for(auto &[src, w] : waves)
	{
		Align(tbl, 16);
		w.tblOffset = static_cast<uint32_t>(tbl.size());
		tbl += w.data;
	}
	Align(tbl, 16);

	// The .ctl: ALBankFile, ALBank, instruments, sounds, envelopes, key
	// maps, wave tables, loops and books (8-byte aligned).
	std::string ctl;
	Be16(ctl, 0x4231);  // "B1"
	Be16(ctl, 1);
	const size_t bankPtr = ctl.size();
	Be32(ctl, 0);
	Align(ctl, 8);
	SetBe32(ctl, bankPtr, static_cast<uint32_t>(ctl.size()));
	const size_t bankAt = ctl.size();
	Be16(ctl, static_cast<int>(programs.size()));
	Put8(ctl, 0);  // flags (alBnkfNew sets them)
	Put8(ctl, 0);
	Be32(ctl, static_cast<uint32_t>(bankRate));
	Be32(ctl, 0);  // percussion: kits are programs
	for(size_t p = 0; p < programs.size(); ++p) Be32(ctl, 0);
	(void)bankAt;
	// Wave tables first (sounds share them).
	for(auto &[src, w] : waves)
	{
		Align(ctl, 8);
		size_t loopAt = 0, bookAt = 0;
		if(pcm16)
		{
			if(w.looped)
			{
				loopAt = ctl.size();
				Be32(ctl, w.loopStart);
				Be32(ctl, w.loopEnd);
				Be32(ctl, 0xFFFFFFFF);
				Align(ctl, 8);
			}
		} else
		{
			bookAt = ctl.size();
			Be32(ctl, Order);
			Be32(ctl, Predictors);
			for(const auto &pred : w.book)
				for(const auto &row : pred)
					for(int v : row) Be16(ctl, v);
			Align(ctl, 8);
			if(w.looped)
			{
				loopAt = ctl.size();
				Be32(ctl, w.loopStart);
				Be32(ctl, w.loopEnd);
				Be32(ctl, 0xFFFFFFFF);
				for(int v : w.loopState) Be16(ctl, v);
				Align(ctl, 8);
			}
		}
		w.ctlOffset = static_cast<uint32_t>(ctl.size());
		Be32(ctl, w.tblOffset);
		Be32(ctl, static_cast<uint32_t>(w.data.size()));
		Put8(ctl, pcm16 ? 1 : 0);  // AL_ADPCM_WAVE / AL_RAW16_WAVE
		Put8(ctl, 0);              // flags
		Be16(ctl, 0);
		Be32(ctl, static_cast<uint32_t>(loopAt));
		Be32(ctl, pcm16 ? 0 : static_cast<uint32_t>(bookAt));
	}
	std::map<std::array<int, 5>, uint32_t> envelopes;
	for(size_t p = 0; p < programs.size(); ++p)
	{
		std::vector<uint32_t> soundAt;
		for(const auto &s : programs[p])
		{
			const auto &z = *s.zone;
			// Envelope (linear ramps): attack to full, decay to the sustain
			// level (taking the SF2 decay's time to fall that far, or to 40 dB
			// when it decays out), release in the time to fall 40 dB.
			const double sustainDb = std::clamp(z.sustain / 10.0, 0.0, 100.0);
			const double decayMs = Ms(z.decay) * std::min(sustainDb, 40.0) / 100.0;
			const int decayVolume = sustainDb >= 40 ? 0 : std::clamp(static_cast<int>(std::lround(127 * std::pow(10.0, -sustainDb / 20))), 0, 127);
			const std::array<int, 5> env{static_cast<int>(std::lround(std::max(1.0, Ms(z.attack)) * 1000)), static_cast<int>(std::lround(std::max(1.0, decayMs) * 1000)),
				static_cast<int>(std::lround(std::max(10.0, Ms(z.release) * 0.4) * 1000)), 127, decayVolume};
			auto &envAt = envelopes[env];
			if(!envAt)
			{
				Align(ctl, 8);
				envAt = static_cast<uint32_t>(ctl.size());
				Be32(ctl, static_cast<uint32_t>(env[0]));
				Be32(ctl, static_cast<uint32_t>(env[1]));
				Be32(ctl, static_cast<uint32_t>(env[2]));
				Put8(ctl, env[3]);
				Put8(ctl, env[4]);
				Be16(ctl, 0);
			}
			// Key map: keyBase - detune / 100 plays the wave at its rate x
			// 2^(semitones) at the bank's rate.
			const double base = s.root - 12.0 * std::log2(s.wave->rate / bankRate);
			const int keyBase = std::clamp(static_cast<int>(std::lround(base)), 0, 127);
			const int detune = std::clamp(static_cast<int>(std::lround((keyBase - base) * 100)), -100, 100);
			Align(ctl, 8);
			const uint32_t keyMapAt = static_cast<uint32_t>(ctl.size());
			Put8(ctl, s.velLo);
			Put8(ctl, s.velHi);
			Put8(ctl, s.keyLo);
			Put8(ctl, s.keyHi);
			Put8(ctl, keyBase);
			Put8(ctl, detune);
			Align(ctl, 8);
			soundAt.push_back(static_cast<uint32_t>(ctl.size()));
			Be32(ctl, envAt);
			Be32(ctl, keyMapAt);
			Be32(ctl, s.wave->ctlOffset);
			Put8(ctl, std::clamp(static_cast<int>(std::lround(64 + z.pan * 63 / 500.0)), 0, 127));  // samplePan
			Put8(ctl, std::clamp(static_cast<int>(std::lround(127 * std::pow(10.0, -std::max(0.0, z.attenuation * attenScale) / 200.0))), 0, 127));
			Put8(ctl, 0);  // flags
			Put8(ctl, 0);
		}
		Align(ctl, 8);
		SetBe32(ctl, bankAt + 12 + 4 * p, static_cast<uint32_t>(ctl.size()));
		Put8(ctl, 127);  // volume
		Put8(ctl, 64);   // pan
		Put8(ctl, 5);    // priority
		Put8(ctl, 0);    // flags
		for(int i = 0; i < 8; ++i) Put8(ctl, 0);  // tremolo and vibrato off
		Be16(ctl, std::clamp(song.programs[p].bendRange, 0, 24) * 100);
		Be16(ctl, static_cast<int>(soundAt.size()));
		for(auto at : soundAt) Be32(ctl, at);
	}
	Align(ctl, 16);

	// The compressed MIDI: a track a channel, at the MIDI's own division.
	struct Message
	{
		uint32_t tick;
		std::vector<uint8_t> bytes;  // status and data (meta: FF type ...)
		uint32_t duration = 0;       // note-ons
		int order = 0;
	};
	std::string seq(0x44, '\0');
	SetBe32(seq, 0x40, static_cast<uint32_t>(song.division));
	const bool loop = song.loopStart >= 0 && song.loopEnd > song.loopStart;
	const uint32_t loopStart = loop ? static_cast<uint32_t>(song.loopStart) : 0, loopEnd = loop ? static_cast<uint32_t>(song.loopEnd) : 0;
	uint32_t songEnd = song.endTick;
	for(const auto &t : song.tracks)
		for(const auto &e : t)
			songEnd = std::max<uint32_t>(songEnd, e.kind == TrackEvent::Note ? e.tick + e.length : e.tick);
	const uint32_t endTick = loop ? loopEnd : songEnd;
	for(size_t t = 0; t < song.tracks.size() && t < 16; ++t)
	{
		const int ch = static_cast<int>(t);
		std::vector<Message> messages;
		struct State
		{
			int program = -1, volume = 100, expression = 127, pan = 64, bend = 0;
		} st, atLoop;
		bool loopMarked = false;
		auto stateMessages = [&](uint32_t tick, const State &s, int order) {
			if(s.program >= 0) messages.push_back({tick, {uint8_t(0xC0 | ch), uint8_t(s.program)}, 0, order});
			messages.push_back({tick, {uint8_t(0xB0 | ch), 7, uint8_t(Level(s.volume * s.expression / 127.0))}, 0, order});
			messages.push_back({tick, {uint8_t(0xB0 | ch), 10, uint8_t(s.pan)}, 0, order});
			const int b = std::clamp(s.bend + 8192, 0, 16383);
			messages.push_back({tick, {uint8_t(0xE0 | ch), uint8_t(b & 0x7F), uint8_t(b >> 7)}, 0, order});
		};
		stateMessages(0, st, 0);
		for(const auto &e : song.tracks[t])
		{
			if(loop && e.tick >= loopEnd) break;
			if(loop && !loopMarked && e.tick >= loopStart)
			{
				messages.push_back({loopStart, {0xFF, 0x2E, 0x00, 0xFF}, 0, 1});
				atLoop = st;
				loopMarked = true;
			}
			switch(e.kind)
			{
			case TrackEvent::Note:
				// A note may not end on the loop jump (measured: Cruis'n World's
				// player crashes when one does), so it ends a tick before.
				if(e.a >= 0 && e.a < 128 && (!loop || e.tick + 1 < loopEnd))
				{
					const uint32_t stop = std::min<uint32_t>(e.tick + std::max<uint32_t>(1, e.length), loop ? loopEnd - 1 : UINT32_MAX);
					messages.push_back({e.tick, {uint8_t(0x90 | ch), uint8_t(e.a), uint8_t(std::max(1, Level(std::clamp(e.b, 1, 127))))}, std::max<uint32_t>(1, stop - e.tick), 3});
				}
				break;
			case TrackEvent::Program:
				// A program change sets the channel's volume and pan to the
				// instrument's (libultra's __setInstChanState): they follow it.
				st.program = e.a;
				messages.push_back({e.tick, {uint8_t(0xC0 | ch), uint8_t(e.a & 0x7F)}, 0, 3});
				messages.push_back({e.tick, {uint8_t(0xB0 | ch), 7, uint8_t(Level(st.volume * st.expression / 127.0))}, 0, 3});
				messages.push_back({e.tick, {uint8_t(0xB0 | ch), 10, uint8_t(st.pan)}, 0, 3});
				break;
			case TrackEvent::Volume:
			case TrackEvent::Expression:
				(e.kind == TrackEvent::Volume ? st.volume : st.expression) = std::clamp(e.a, 0, 127);
				messages.push_back({e.tick, {uint8_t(0xB0 | ch), 7, uint8_t(Level(st.volume * st.expression / 127.0))}, 0, 3});
				break;
			case TrackEvent::Pan:
				st.pan = std::clamp(e.a, 0, 127);
				messages.push_back({e.tick, {uint8_t(0xB0 | ch), 10, uint8_t(st.pan)}, 0, 3});
				break;
			case TrackEvent::Bend:
			{
				st.bend = e.a;
				const int b = std::clamp(e.a + 8192, 0, 16383);
				messages.push_back({e.tick, {uint8_t(0xE0 | ch), uint8_t(b & 0x7F), uint8_t(b >> 7)}, 0, 3});
				break;
			}
			case TrackEvent::BendRange: break;  // the instrument's bend range
			case TrackEvent::Tempo:
				messages.push_back({e.tick, {0xFF, 0x51, uint8_t(e.value >> 16), uint8_t(e.value >> 8), uint8_t(e.value)}, 0, 3});
				break;
			}
		}
		if(t == 0) messages.push_back({0, {0xFF, 0x51, uint8_t(song.tempo >> 16), uint8_t(song.tempo >> 8), uint8_t(song.tempo)}, 0, -1});
		if(loop && !loopMarked)
		{
			messages.push_back({loopStart, {0xFF, 0x2E, 0x00, 0xFF}, 0, 1});
			atLoop = st;
		}
		// After the jump back, what the loop's end left different from its
		// start is set again, and only that: a pan change reaching a voice
		// still in its release from before the jump crashes the player
		// (measured with Cruis'n World's).
		if(loop)
		{
			const auto &end = st;
			const bool program = end.program != atLoop.program && atLoop.program >= 0;
			if(program) messages.push_back({loopStart, {uint8_t(0xC0 | ch), uint8_t(atLoop.program)}, 0, 2});
			if(program || end.volume * end.expression != atLoop.volume * atLoop.expression)
				messages.push_back({loopStart, {uint8_t(0xB0 | ch), 7, uint8_t(Level(atLoop.volume * atLoop.expression / 127.0))}, 0, 2});
			if(program || end.pan != atLoop.pan) messages.push_back({loopStart, {uint8_t(0xB0 | ch), 10, uint8_t(atLoop.pan)}, 0, 2});
			if(end.bend != atLoop.bend)
			{
				const int b = std::clamp(atLoop.bend + 8192, 0, 16383);
				messages.push_back({loopStart, {uint8_t(0xE0 | ch), uint8_t(b & 0x7F), uint8_t(b >> 7)}, 0, 2});
			}
		}
		std::stable_sort(messages.begin(), messages.end(), [](const Message &a, const Message &b) { return std::tie(a.tick, a.order) < std::tie(b.tick, b.order); });
		// Volume and pitch bend changes within 40 ms of the next of their kind
		// are left out: each is a synthesizer update for every voice of the
		// channel, and a game's update pool is small (measured: Cruis'n
		// World's player failed on crash-09's CC11 every 17 ms over 13
		// channels).
		{
			const uint32_t gap = std::max<uint32_t>(1, static_cast<uint32_t>(song.division * 40000.0 / song.tempo));
			std::vector<Message> kept;
			for(size_t i = 0; i < messages.size(); ++i)
			{
				const auto &m = messages[i];
				const bool thin = m.order == 3 && (((m.bytes[0] & 0xF0) == 0xB0 && m.bytes[1] == 7) || (m.bytes[0] & 0xF0) == 0xE0);
				bool superseded = false;
				for(size_t j = i + 1; thin && j < messages.size() && messages[j].tick < m.tick + gap; ++j)
					if(messages[j].order == m.order && messages[j].bytes[0] == m.bytes[0] && ((m.bytes[0] & 0xF0) == 0xE0 || messages[j].bytes[1] == m.bytes[1])) superseded = true;
				if(!superseded) kept.push_back(m);
			}
			messages = std::move(kept);
		}
		// The track as logical bytes (deltas, running status for channel
		// messages), then compressed: back-references (FE, 16-bit distance,
		// length) to bytes already written, literal FE as FE FE. The loop
		// end (FF 2D, its counts and offset) is read raw from the stream, so
		// it is written as it is and no back-reference crosses it or the
		// loop's restart point; its offset counts back from its end to there.
		std::vector<uint8_t> logical;
		std::vector<uint8_t> kind;  // bit 0: raw (as it is, never referenced); bit 1: no reference crosses before it
		auto put = [&](uint8_t b, uint8_t k = 0) {
			logical.push_back(b);
			kind.push_back(k);
		};
		auto putVar = [&](uint32_t v) {
			uint8_t bytes[5];
			int n = 0;
			bytes[n++] = v & 0x7F;
			while(v >>= 7) bytes[n++] = static_cast<uint8_t>(0x80 | (v & 0x7F));
			while(n--) put(bytes[n]);
		};
		uint32_t last = 0;
		int status = -1;
		size_t afterLoopStart = SIZE_MAX, loopEndAt = SIZE_MAX;
		for(const auto &m : messages)
		{
			putVar(m.tick - last);
			last = m.tick;
			if(m.bytes[0] == 0xFF)
			{
				for(auto b : m.bytes) put(b);
				status = -1;
				if(m.bytes[1] == 0x2E) afterLoopStart = logical.size();
			} else
			{
				if(m.bytes[0] != status) put(m.bytes[0]);
				status = m.bytes[0];
				for(size_t i = 1; i < m.bytes.size(); ++i) put(m.bytes[i]);
				if((m.bytes[0] & 0xF0) == 0x90) putVar(m.duration);
			}
		}
		putVar(endTick - last);
		if(loop)
		{
			loopEndAt = logical.size();
			for(uint8_t b : {0xFF, 0x2D, 0xFF, 0xFF, 0, 0, 0, 0}) put(b, 1);  // 0xFF counts: for ever
			kind[loopEndAt] |= 2;
			putVar(0);
			kind[loopEndAt + 8] |= 2;
		}
		put(0xFF);
		put(0x2F);
		if(afterLoopStart < kind.size()) kind[afterLoopStart] |= 2;
		std::string data;
		std::vector<char> plain;  // the written byte is a literal a reference may copy
		std::vector<size_t> at(logical.size() + 1);
		std::unordered_map<uint32_t, std::vector<uint32_t>> grams;  // 4 written bytes -> where (latest last)
		auto gram = [](const uint8_t *b) { return uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | b[3]; };
		auto written = [&](uint8_t b, bool copyable) {
			data.push_back(static_cast<char>(b));
			plain.push_back(copyable);
			const size_t n = data.size();
			if(n >= 4 && plain[n - 4] && plain[n - 3] && plain[n - 2] && plain[n - 1])
			{
				auto &list = grams[gram(reinterpret_cast<const uint8_t *>(data.data()) + n - 4)];
				list.push_back(static_cast<uint32_t>(n - 4));
				if(list.size() > 48) list.erase(list.begin());
			}
		};
		for(size_t i = 0; i < logical.size();)
		{
			at[i] = data.size();
			size_t best = 0, from = 0;
			if(!(kind[i] & 1) && i + 4 <= logical.size())
			{
				const auto it = grams.find(gram(&logical[i]));
				if(it != grams.end())
					for(auto j = it->second.rbegin(); j != it->second.rend(); ++j)
					{
						const size_t source = *j, distance = data.size() - source;
						if(distance > 0xFFFF || (distance >> 8) == 0xFE) continue;
						size_t length = 0;
						while(length < 255 && i + length < logical.size() && source + length < data.size() && plain[source + length] &&
							  !(kind[i + length] & 1) && (length == 0 || !(kind[i + length] & 2)) && static_cast<uint8_t>(data[source + length]) == logical[i + length])
							++length;
						if(length > best) best = length, from = source;
					}
			}
			if(best >= 5)
			{
				const size_t distance = data.size() - from;
				written(0xFE, false);
				written(static_cast<uint8_t>(distance >> 8), false);
				written(static_cast<uint8_t>(distance), false);
				written(static_cast<uint8_t>(best), false);
				for(size_t k = 1; k < best; ++k) at[i + k] = at[i];
				i += best;
				continue;
			}
			const uint8_t b = logical[i];
			if(kind[i] & 1)
				written(b, false);
			else if(b == 0xFE)
			{
				written(0xFE, false);
				written(0xFE, false);
			} else
				written(b, true);
			++i;
		}
		at[logical.size()] = data.size();
		if(loop && afterLoopStart != SIZE_MAX)
		{
			const uint32_t back = static_cast<uint32_t>(at[loopEndAt + 8] - at[afterLoopStart]);
			for(int i = 0; i < 4; ++i) data[at[loopEndAt + 4] + i] = static_cast<char>(back >> (24 - 8 * i));
		}
		SetBe32(seq, 4 * t, static_cast<uint32_t>(seq.size()));
		seq += data;
	}

	// The .sbk: ALSeqFile with the one sequence.
	std::string sbk;
	Be16(sbk, 0x5331);  // "S1"
	Be16(sbk, 1);
	Be32(sbk, 16);
	Be32(sbk, static_cast<uint32_t>(seq.size()));
	Align(sbk, 16);
	sbk += seq;
	Align(sbk, 16);

	for(const auto &w : warnings) std::cerr << "Warning: " << w << '\n';
	size_t sounds = 0;
	for(const auto &p : programs) sounds += p.size();
	if(!pcm16)
	{
		double worst = 1e300;
		for(const auto &[src, w] : waves) worst = std::min(worst, w.snr);
		std::cerr << "N64: VADPCM SNR " << static_cast<int>(worst) << " dB at worst.\n";
	}
	std::cerr << "N64: " << std::min<size_t>(16, song.tracks.size()) << " channels, " << programs.size() << " instruments, " << sounds << " sounds, " << waves.size()
			  << (pcm16 ? " raw16" : " VADPCM") << " waves; .ctl " << ctl.size() << " bytes, .tbl " << tbl.size() << " bytes, sequence " << seq.size() << " bytes.\n";
	auto base = output;
	return {{output, ctl}, {base.replace_extension(".tbl"), tbl}, {base.replace_extension(".sbk"), sbk}};
}
}  // namespace conv
