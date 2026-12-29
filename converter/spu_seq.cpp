// Sony SPU sequences from MIDI plus an SF2/DLS bank.
// PS1: libsnd SEQ and VAB, John-Spier/mid2seqp (song-specific program
// numbering, libsnd's controllers, NRPN loops) and John-Spier/sf2vab --seq
// (only the zones the song plays, 16 tones per program, 254 VAGs, SPU pitch
// limits, ADSR registers, loop-seamless ADPCM, compaction to the SPU RAM
// budget) in one step.
// PS2: the CSL's SQ, HD and BD (sq.irx, modmidi and modhsyn play them), with
// the same bank building: a program a song program, a split a tone, SPU2
// ADSR registers at 48 kHz; volumes are linear there (measured with Sony's
// modules through the PSF2 core), so the MIDI's squared curves are converted.
#include "seq_model.h"
#include "seq_out.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <stdexcept>
#include <tuple>

namespace conv
{
namespace
{
constexpr int MaxPrograms = 128, VabVersion = 7, Block = 28;

// What differs between the PS1 and PS2 outputs of the shared code.
struct Target
{
	bool ps2;
	double rate;      // the SPU's output rate: pitch 0x1000 plays a sample at it
	size_t tones;     // tones (PS2: splits) a program
	size_t vags;      // samples in a bank
	size_t drumGroup; // drum kit notes a program
	const char *bank; // "VAB" or "HD", for messages
	const char *seq;  // "SEQ" or "SQ"
};
const Target Ps1{false, 44100, 16, 254, 16, "VAB", "SEQ"};
const Target Ps2{true, 48000, 128, 4096, 128, "HD", "SQ"};
constexpr double SpuMaxUp = 24.0;  // pitch 0x3FFF: two octaves above the center note
constexpr int PitchFixMaxKey = 108;
constexpr double MaxEffNote = 127.0;
constexpr int MinResampledLoop = 8, UnrollMax = 2048, RepresentativeVelocity = 100;
constexpr unsigned VbMaxSize = 516096, SpuRamSize = 0x80000, SpuVbStart = 0x1010, VbAlign = 64;
constexpr int LevelMax = 0x7FFF, Level60dB = 33;
constexpr double Infinity = std::numeric_limits<double>::infinity();

int FloorShift(int64_t v, int bits) { return static_cast<int>(v >= 0 ? v >> bits : -((-v + (int64_t(1) << bits) - 1) >> bits)); }

// ------------------------------------------------ SPU envelope (sf2vab)
// Each rate is (shift, step). Per update, every 1 << max(0, shift - 11)
// samples, step << max(0, 11 - shift) is added; an exponential decrease
// multiplies it by level / 32768 first.
const std::vector<int> &ExpTrajectory(int m)
{
	static std::map<int, std::vector<int>> cache;
	auto it = cache.find(m);
	if(it != cache.end()) return it->second;
	std::vector<int> t;
	int level = LevelMax;
	t.push_back(-level);
	while(level > 0)
	{
		level = std::max(0, level + FloorShift(-int64_t(m) * level, 15));
		t.push_back(-level);
	}
	return cache.emplace(m, std::move(t)).first->second;
}

int64_t DecaySamples(int shift, int step, int target, int start = LevelMax)
{
	const int m = (8 - step) << std::max(0, 11 - shift);
	const auto &t = ExpTrajectory(m);
	const auto a = std::lower_bound(t.begin(), t.end(), -target) - t.begin();
	const auto b = std::lower_bound(t.begin(), t.end(), -start) - t.begin();
	return std::max<int64_t>(0, a - b) << std::max(0, shift - 11);
}

int64_t AttackSamples(int rate)
{
	const int shift = rate >> 2, step = rate & 3;
	const int inc = (7 - step) << std::max(0, 11 - shift);
	return int64_t((LevelMax + inc - 1) / inc) << std::max(0, shift - 11);
}

int Closest(const std::vector<std::pair<int, int64_t>> &candidates, double target)
{
	target = std::max(0.0, target);
	int best = candidates.front().first;
	double bestCost = Infinity;
	for(const auto &[value, samples] : candidates)
	{
		const double cost = std::abs(std::log((samples + 1.0) / (target + 1.0)));
		if(cost < bestCost)
		{
			bestCost = cost;
			best = value;
		}
	}
	return best;
}

std::pair<unsigned, unsigned> ZoneAdsr(const BankZone &z, double rate)
{
	static std::vector<std::pair<int, int64_t>> attack, sustain, release;
	static std::map<int, std::vector<std::pair<int, int64_t>>> decay;
	if(attack.empty())
	{
		for(int r = 0; r < 127; ++r) attack.emplace_back(r, AttackSamples(r));
		for(int r = 0; r < 128; ++r) sustain.emplace_back(r, DecaySamples(r >> 2, r & 3, Level60dB));
		for(int r = 0; r < 32; ++r) release.emplace_back(r, DecaySamples(r, 0, Level60dB));
	}
	const double ms = rate / 1000.0;
	const int ar = Closest(attack, TimecentsToMs(z.attack) * ms);
	const double dec = TimecentsToMs(z.decay) * ms, rel = TimecentsToMs(z.release) * ms;  // SF2: samples per 100 dB
	const double susDb = std::clamp(z.sustain / 10.0, 0.0, 100.0);
	const double sl0Db = -20.0 * std::log10(1 / 16.0);  // lowest SPU sustain level, about 24 dB down
	int susMode = 0, susRate = 0x7F, sl, dr;
	if(susDb < 0.5)
	{
		sl = 15;
		dr = 15;
	} else if(susDb < sl0Db)
	{
		sl = std::clamp(static_cast<int>(std::nearbyint(16 * std::pow(10.0, -susDb / 20))) - 1, 0, 14);
		const double actual = -20.0 * std::log10((sl + 1) / 16.0);
		const int level = (sl + 1) * 0x800 - 1;
		auto &table = decay[sl];
		if(table.empty())
			for(int d = 0; d < 16; ++d) table.emplace_back(d, DecaySamples(d, 0, level));
		dr = Closest(table, dec * actual / 100.0);
	} else
	{
		// Below the lowest sustain level: no decay phase, decay in the sustain phase.
		sl = 15;
		dr = 15;
		susMode = 1;
		susRate = Closest(sustain, dec * 0.6);
	}
	const int rr = Closest(release, rel * 0.6);
	return {unsigned(ar << 8 | dr << 4 | sl), unsigned(susMode << 15 | 1 << 14 | susRate << 6 | 1 << 5 | rr)};
}

// Note at which a sample plays at 44.1 kHz -> center note and shift (in
// 1/128 semitones, a multiple of 8: libsnd's pitch table has 16 steps a
// semitone), and whether it had to be clamped.
std::tuple<int, int, bool> CenterShift(double eff)
{
	const int64_t t = static_cast<int64_t>(std::nearbyint(eff * 16));
	const int64_t center = t >= 0 ? (t + 15) / 16 : -((-t) / 16);
	const int shift = static_cast<int>((center * 16 - t) * 8);
	if(center > 127) return {127, 0, true};
	if(center < 0) return {0, 0, true};
	return {static_cast<int>(center), shift, false};
}

// ------------------------------------------------ samples and tones
struct VagEntry
{
	std::string name;
	std::vector<int16_t> data;
	double rate = 44100;
	int lsa = 0, lea = 0;  // loop end (exclusive); data.size() for one-shots
	bool looped = false;
	int src = -1, partner = -1;
	double maxEff = -1e9;     // highest tone eff using it (center <= 127)
	double pitchCap = Infinity;  // highest rate at which all its tones reach their top keys
	double outRate = 0;
	std::string adpcm;
	size_t Size16() const { return 2 * data.size(); }
};

struct Plan
{
	double r = 1;
	int lsa = 0, loopLength = 0, unroll = 1, n = 0, pad = 0;
	size_t bytes = 0;
};

Plan PlanEntry(const VagEntry &e, double cap)
{
	const double target = std::min(cap, e.pitchCap);
	double r0 = std::min(1.0, target / e.rate);
	if(e.maxEff > -1e8) r0 = std::max(r0, 1.0 / std::pow(2.0, (MaxEffNote - e.maxEff) / 12.0));  // may even upsample
	const bool resample = std::abs(r0 - 1.0) > 1e-4;
	Plan p;
	if(e.looped)
	{
		const int length = e.lea - e.lsa;
		int lr = resample ? std::max(MinResampledLoop, static_cast<int>(std::ceil(length * r0 - 1e-9))) : length;
		if(r0 < 1.0) lr = std::min(length, lr);
		int k = 1;
		if(lr % Block)
		{
			k = Block / std::gcd(lr, Block);
			if(lr * k > UnrollMax)
			{
				k = 1;
				lr = (lr + Block - 1) / Block * Block;
			}
		}
		p.r = double(lr) / length;
		p.lsa = static_cast<int>(std::nearbyint(e.lsa * p.r));
		p.pad = (Block - p.lsa % Block) % Block;
		p.loopLength = lr;
		p.unroll = k;
		p.n = p.lsa + lr * k;
		p.bytes = 16 * (1 + (p.pad + p.n) / Block);
		return p;
	}
	const int n0 = e.lea;
	p.n = resample ? std::max(2, static_cast<int>(n0 * r0)) : n0;
	p.r = double(p.n) / n0;
	p.bytes = 16 * (2 + (p.n + Block - 1) / Block);
	return p;
}

std::pair<std::vector<int16_t>, int> RenderEntry(const VagEntry &e, const Plan &p)
{
	if(e.looped)
	{
		std::vector<int16_t> attack, body;
		if(p.r != 1.0)
			std::tie(attack, body) = ResampleLooped(e.data, e.lsa, e.lea, p.lsa, p.loopLength);
		else
		{
			attack.assign(e.data.begin(), e.data.begin() + e.lsa);
			body.assign(e.data.begin() + e.lsa, e.data.begin() + e.lea);
		}
		std::vector<int16_t> out(p.pad, 0);
		out.insert(out.end(), attack.begin(), attack.end());
		const int loopStart = static_cast<int>(out.size());
		for(int i = 0; i < p.unroll; ++i) out.insert(out.end(), body.begin(), body.end());
		return {out, loopStart};
	}
	if(p.r != 1.0) return {ResampleOneShot(e.data, e.lea, p.n), -1};
	return {std::vector<int16_t>(e.data.begin(), e.data.begin() + e.lea), -1};
}

// ------------------------------------------------ SPU ADPCM (sf2vab)
constexpr int Filters[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};

int ShiftFor(int peak)
{
	for(int shift = 12; shift >= 0; --shift)
	{
		const int q = 1 << (12 - shift);
		if(peak <= 7 * q + (q >> 1)) return shift;
	}
	return 0;
}

struct Encoded
{
	int64_t error;
	uint8_t nibbles[Block];
	int h1, h2;
};

Encoded TryBlock(const int16_t *x, int h1, int h2, int a, int b, int shift)
{
	Encoded r{};
	const int qBits = 12 - shift, half = (1 << qBits) >> 1;
	for(int i = 0; i < Block; ++i)
	{
		const int s = x[i];
		const int p = FloorShift(int64_t(h1) * a + int64_t(h2) * b + 32, 6);
		int n = FloorShift(int64_t(s) - p + half, qBits);
		n = std::clamp(n, -8, 7);
		const int y = std::clamp(p + n * (1 << qBits), -32768, 32767);
		r.error += int64_t(s - y) * (s - y);
		r.nibbles[i] = static_cast<uint8_t>(n & 15);
		h2 = h1;
		h1 = y;
	}
	r.h1 = h1;
	r.h2 = h2;
	return r;
}

// 28 samples -> a 16-byte block (flags 0) and the new history.
std::array<uint8_t, 16> EncodeBlock(const int16_t *x, int &h1, int &h2)
{
	std::vector<std::pair<int, int>> peaks;
	for(int f = 0; f < 5; ++f)
	{
		int p1 = h1, p2 = h2, mx = 0;
		for(int i = 0; i < Block; ++i)
		{
			const int d = std::abs(x[i] - FloorShift(int64_t(p1) * Filters[f][0] + int64_t(p2) * Filters[f][1] + 32, 6));
			mx = std::max(mx, d);
			p2 = p1;
			p1 = x[i];
		}
		peaks.emplace_back(mx, f);
	}
	std::sort(peaks.begin(), peaks.end());
	// The best two filters by open-loop peak residual, each at the shift that
	// covers the peak and one finer.
	bool have = false;
	Encoded best{};
	int bestFilter = 0, bestShift = 0;
	for(int i = 0; i < 2; ++i)
	{
		const auto [mx, f] = peaks[i];
		const int s = ShiftFor(mx);
		for(int sh = s; sh <= std::min(s + 1, 12); ++sh)
		{
			const auto r = TryBlock(x, h1, h2, Filters[f][0], Filters[f][1], sh);
			if(!have || r.error < best.error)
			{
				have = true;
				best = r;
				bestFilter = f;
				bestShift = sh;
			}
		}
	}
	std::array<uint8_t, 16> block{};
	block[0] = static_cast<uint8_t>(bestFilter << 4 | bestShift);
	for(int i = 0; i < 14; ++i) block[2 + i] = static_cast<uint8_t>(best.nibbles[2 * i] | best.nibbles[2 * i + 1] << 4);
	h1 = best.h1;
	h2 = best.h2;
	return block;
}

// 16-bit PCM -> a VAG body: a silent leading block, the data, then loop
// flags (the loop start block-aligned) or an end flag and a silent
// terminator. The loop is encoded again until the history at its end is the
// one its first block was encoded with, so repeats decode seamlessly.
std::string EncodeVag(std::vector<int16_t> pcm, int loopStart)
{
	const size_t nb = (pcm.size() + Block - 1) / Block;
	pcm.resize(nb * Block, 0);
	std::vector<std::array<uint8_t, 16>> blocks(nb);
	int h1 = 0, h2 = 0;
	const size_t lb = loopStart >= 0 ? loopStart / Block : nb;
	for(size_t b = 0; b < lb; ++b) blocks[b] = EncodeBlock(&pcm[b * Block], h1, h2);
	std::string out(16, '\0');
	if(loopStart >= 0 && lb < nb)
	{
		std::pair<int, int> history{h1, h2};
		std::vector<std::pair<int, int>> previous;
		for(int pass = 0; pass < 4; ++pass)
		{
			int c1 = history.first, c2 = history.second;
			std::vector<std::pair<int, int>> bounds;
			bool reused = false;
			for(size_t b = lb; b < nb; ++b)
			{
				if(!previous.empty() && std::make_pair(c1, c2) == previous[b - lb])
				{
					bounds.insert(bounds.end(), previous.begin() + (b - lb), previous.end());
					reused = true;
					break;
				}
				bounds.emplace_back(c1, c2);
				blocks[b] = EncodeBlock(&pcm[b * Block], c1, c2);
			}
			if(!reused) bounds.emplace_back(c1, c2);
			if(bounds.back() == history) break;
			previous = bounds;
			history = bounds.back();
		}
		for(auto &block : blocks) block[1] = 0x02;
		blocks[lb][1] |= 0x04;
		blocks.back()[1] |= 0x01;
		for(const auto &block : blocks) out.append(reinterpret_cast<const char *>(block.data()), 16);
		return out;
	}
	if(!blocks.empty()) blocks.back()[1] = 0x01;
	for(const auto &block : blocks) out.append(reinterpret_cast<const char *>(block.data()), 16);
	out += std::string("\x00\x07", 2) + std::string(14, '\0');
	return out;
}

// ------------------------------------------------ programs
struct Tone
{
	int keyLo, keyHi;
	VagEntry *entry;
	double eff;   // note at which the source sample plays at 44.1 kHz
	double root;  // key at which it plays at its own pitch
	double atten; // centibels, already scaled
	double pan;   // SF2 units
	unsigned adsr1, adsr2;
	bool locked;  // drum tone: never merged into another key range
};

struct Program
{
	std::string name;
	std::vector<Tone *> tones;
	int bend = 2;
};

struct Pool
{
	std::deque<VagEntry> entries;
	std::deque<Tone> tones;
	std::map<std::pair<VagEntry *, VagEntry *>, VagEntry *> mixes;
	Tone *Add(const Tone &t)
	{
		tones.push_back(t);
		return &tones.back();
	}
};

std::vector<std::vector<Tone *>> Layers(std::vector<Tone *> tones)
{
	std::stable_sort(tones.begin(), tones.end(), [](const Tone *a, const Tone *b) { return std::tie(a->keyLo, a->keyHi) < std::tie(b->keyLo, b->keyHi); });
	std::vector<std::vector<Tone *>> layers;
	for(auto *t : tones)
	{
		bool placed = false;
		for(auto &layer : layers)
			if(layer.back()->keyHi < t->keyLo)
			{
				layer.push_back(t);
				placed = true;
				break;
			}
		if(!placed) layers.push_back({t});
	}
	return layers;
}

struct Merge
{
	double cost;
	Tone *neighbour;
	int lo, hi;
};

// The cheapest neighbour in t's layer to take over t's keys (the cost: the
// semitones its sample is stretched from its root).
std::optional<Merge> BestMerge(const std::vector<std::vector<Tone *>> &layers, const Tone *t, const VagEntry *exclude = nullptr)
{
	for(const auto &layer : layers)
	{
		const auto it = std::find(layer.begin(), layer.end(), t);
		if(it == layer.end()) continue;
		const int i = static_cast<int>(it - layer.begin());
		std::optional<Merge> best;
		for(int j : {i - 1, i + 1})
		{
			if(j < 0 || j >= static_cast<int>(layer.size()) || layer[j]->locked || layer[j]->entry == exclude) continue;
			Tone *nb = layer[j];
			const int lo = std::min(nb->keyLo, t->keyLo), hi = std::max(nb->keyHi, t->keyHi);
			const double cost = std::max(std::abs(lo - nb->root), std::abs(hi - nb->root));
			if(!best || cost < best->cost) best = Merge{cost, nb, lo, hi};
		}
		return best;
	}
	return std::nullopt;
}

bool StereoPartners(const Tone *a, const Tone *b)
{
	if(a->keyLo != b->keyLo || a->keyHi != b->keyHi || a->entry == b->entry) return false;
	const auto *ea = a->entry, *eb = b->entry;
	if(ea->src >= 0 && (ea->partner == eb->src || eb->partner == ea->src)) return true;
	return a->pan * b->pan < 0 && std::abs(a->pan) > 100 && std::abs(b->pan) > 100;
}

VagEntry *MixEntries(Pool &pool, VagEntry *a, VagEntry *b)
{
	const auto key = std::make_pair(a, b);
	if(pool.mixes.count(key)) return pool.mixes[key];
	VagEntry *m = nullptr;
	if(a->rate == b->rate && a->looped == b->looped && (!a->looped || (a->lsa == b->lsa && a->lea == b->lea)))
	{
		const size_t n = a->looped ? a->lea : std::max(a->data.size(), b->data.size());
		VagEntry e;
		e.name = a->name + "+" + b->name;
		e.rate = a->rate;
		e.looped = a->looped;
		e.lsa = a->looped ? a->lsa : 0;
		e.lea = static_cast<int>(n);
		e.data.resize(n);
		for(size_t i = 0; i < n; ++i)
		{
			const int x = i < a->data.size() ? a->data[i] : 0, y = i < b->data.size() ? b->data[i] : 0;
			e.data[i] = static_cast<int16_t>((x + y) >> 1);
		}
		pool.entries.push_back(std::move(e));
		m = &pool.entries.back();
	}
	pool.mixes[key] = m;
	return m;
}

// Stereo pairs become one centred mono tone (a mix of both, or the left one
// if they cannot be mixed) until at most limit tones are left (0: all).
int MergeStereo(Pool &pool, std::vector<Tone *> &tones, size_t limit)
{
	int merged = 0;
	size_t i = 0;
	while(i < tones.size() && (!limit || tones.size() > limit))
	{
		Tone *a = tones[i];
		size_t j = i + 1;
		while(j < tones.size() && !StereoPartners(a, tones[j])) ++j;
		if(j == tones.size())
		{
			++i;
			continue;
		}
		Tone *b = tones[j];
		tones.erase(tones.begin() + j);
		Tone *left = a->pan <= b->pan ? a : b, *right = left == a ? b : a;
		VagEntry *mixed = MixEntries(pool, left->entry, right->entry);
		Tone t = *left;
		t.entry = mixed ? mixed : left->entry;
		t.atten = std::min(left->atten, right->atten);
		t.pan = 0;
		tones[i] = pool.Add(t);
		++merged;
		++i;
	}
	return merged;
}

void ReduceProgram(Pool &pool, Program &prog, std::vector<std::string> &warnings, const Target &target)
{
	auto &tones = prog.tones;
	const size_t limit = target.tones;
	if(tones.size() <= limit) return;
	const size_t before = tones.size();
	const int stereo = MergeStereo(pool, tones, limit);
	int merged = 0, dropped = 0;
	while(tones.size() > limit)
	{
		const auto layers = Layers(tones);
		std::optional<Merge> best;
		Tone *bestTone = nullptr;
		for(auto *t : tones)
		{
			if(t->locked) continue;
			const auto m = BestMerge(layers, t);
			if(m && (!best || m->cost < best->cost))
			{
				best = m;
				bestTone = t;
			}
		}
		if(!best)
		{
			// Only single-tone layers (or drum tones) left: drop the quietest
			// tone whose keys another tone also covers, else the quietest.
			auto covered = [&](const Tone *t) {
				for(int k = t->keyLo; k <= t->keyHi; ++k)
					if(std::none_of(tones.begin(), tones.end(), [&](const Tone *o) { return o != t && o->keyLo <= k && k <= o->keyHi; })) return false;
				return true;
			};
			std::vector<Tone *> candidates;
			for(auto *t : tones)
				if(covered(t)) candidates.push_back(t);
			if(candidates.empty()) candidates = tones;
			Tone *quietest = *std::max_element(candidates.begin(), candidates.end(), [](const Tone *a, const Tone *b) { return a->atten < b->atten; });
			tones.erase(std::find(tones.begin(), tones.end(), quietest));
			++dropped;
			continue;
		}
		best->neighbour->keyLo = best->lo;
		best->neighbour->keyHi = best->hi;
		tones.erase(std::find(tones.begin(), tones.end(), bestTone));
		++merged;
	}
	std::string parts;
	if(stereo) parts += std::to_string(stereo) + " stereo pairs made mono";
	if(merged) parts += (parts.empty() ? "" : ", ") + std::to_string(merged) + " key splits merged";
	if(dropped) parts += (parts.empty() ? "" : ", ") + std::to_string(dropped) + " layers dropped";
	Warn(warnings, std::string(target.bank) + ": '" + prog.name + "' has " + std::to_string(before) + " zones, " + std::to_string(tones.size()) + " tones fit a program: " + parts + ".");
}

// Merges samples away until at most max are used: each step removes the
// sample whose tones neighbouring key splits can take over with the least
// pitch stretch.
void LimitVags(std::vector<Program *> &programs, std::vector<std::string> &warnings, const Target &target)
{
	const size_t max = target.vags;
	int removed = 0, dropped = 0;
	for(;;)
	{
		std::vector<VagEntry *> order;
		std::map<VagEntry *, std::vector<std::pair<Program *, Tone *>>> users;
		for(auto *p : programs)
			for(auto *t : p->tones)
			{
				if(!users.count(t->entry)) order.push_back(t->entry);
				users[t->entry].emplace_back(p, t);
			}
		if(users.size() <= max) break;
		std::map<Program *, std::vector<std::vector<Tone *>>> layers;
		for(auto *p : programs) layers[p] = Layers(p->tones);
		std::tuple<int, double, int64_t> bestKey{2, 0, 0};
		VagEntry *bestEntry = nullptr;
		std::vector<std::tuple<Program *, Tone *, Merge>> bestMoves;
		bool bestMovable = false;
		for(auto *e : order)
		{
			const auto &list = users[e];
			std::vector<std::tuple<Program *, Tone *, Merge>> moves;
			bool movable = true;
			double cost = 0;
			for(const auto &[p, t] : list)
			{
				const auto m = t->locked ? std::nullopt : BestMerge(layers[p], t, e);
				if(!m)
				{
					movable = false;
					break;
				}
				cost = std::max(cost, m->cost);
				moves.emplace_back(p, t, *m);
			}
			const std::tuple<int, double, int64_t> key = movable ? std::make_tuple(0, cost, -int64_t(e->Size16())) : std::make_tuple(1, double(list.size()), -int64_t(e->Size16()));
			if(!bestEntry || key < bestKey)
			{
				bestKey = key;
				bestEntry = e;
				bestMoves = moves;
				bestMovable = movable;
			}
		}
		if(bestMovable)
		{
			for(auto &[p, t, m] : bestMoves)
			{
				m.neighbour->keyLo = std::min(m.neighbour->keyLo, m.lo);
				m.neighbour->keyHi = std::max(m.neighbour->keyHi, m.hi);
				p->tones.erase(std::find(p->tones.begin(), p->tones.end(), t));
			}
			++removed;
		} else
		{
			for(const auto &[p, t] : users[bestEntry]) p->tones.erase(std::find(p->tones.begin(), p->tones.end(), t));
			++dropped;
		}
	}
	if(removed || dropped)
		Warn(warnings, std::string(target.bank) + ": more than " + std::to_string(max) + " samples: " + std::to_string(removed) + " merged into neighbouring key splits"
			+ (dropped ? ", " + std::to_string(dropped) + " dropped with their tones" : "") + ".");
}

size_t VbSize(size_t bytes) { return (bytes + VbAlign - 1) / VbAlign * VbAlign; }

// The highest sample rate cap at which the VB fits the budget (sf2vab's
// compaction): samples of 2 KiB and less are left alone, none goes below
// 8 kHz. Returns each entry's plan and whether it fits.
std::map<const VagEntry *, Plan> ChooseCap(const std::vector<VagEntry *> &entries, bool compact, size_t budget, bool &fits, const Target &target)
{
	std::map<const VagEntry *, Plan> plans;
	constexpr size_t keepSmall = 2048;
	constexpr int minRate = 8000;
	std::vector<VagEntry *> small, big;
	for(auto *e : entries) (e->Size16() < keepSmall ? small : big).push_back(e);
	size_t fixed = 0;
	for(auto *e : small) fixed += PlanEntry(*e, Infinity).bytes;
	auto total = [&](double cap) {
		size_t sum = fixed;
		for(auto *e : big) sum += PlanEntry(*e, cap).bytes;
		return VbSize(sum);
	};
	double cap = Infinity;
	const size_t original = total(Infinity);
	if(compact && original > budget && !big.empty())
	{
		int top = 0;
		for(auto *e : big) top = std::max(top, static_cast<int>(std::ceil(e->rate)));
		int lo = std::max(1, std::min(minRate, top)), hi = top;
		if(total(lo) > budget)
			cap = lo;
		else
		{
			while(hi - lo > 1)
			{
				const int mid = (lo + hi) / 2;
				(total(mid) <= budget ? lo : hi) = mid;
			}
			cap = lo;
		}
	}
	for(auto *e : small) plans[e] = PlanEntry(*e, Infinity);
	for(auto *e : big) plans[e] = PlanEntry(*e, cap);
	const size_t now = total(cap);
	fits = now <= budget;
	if(cap != Infinity)
	{
		int resampled = 0;
		for(auto *e : big) resampled += plans[e].r < PlanEntry(*e, Infinity).r - 1e-9;
		std::cerr << target.bank << ": --fit lowered " << resampled << " of " << entries.size() << " samples to " << cap << " Hz or less: " << original << " -> " << now << " bytes.\n";
	}
	return plans;
}

// ------------------------------------------------ SEQ (mid2seqp)
// The programs a song plays: melodic (bank, program) pairs first, then each
// drum kit in groups of at most 16 notes.
struct SongMapper
{
	std::set<std::pair<int, int>> melodicUsed;
	std::map<int, std::set<int>> kitNotes;
	std::map<std::pair<int, int>, int> melodicNumber;
	struct Group
	{
		int lo, hi, number;
	};
	std::map<int, std::vector<Group>> kitGroups;
	bool collecting = true;
	size_t group = 16;  // drum kit notes a program

	std::optional<int> Map(int bank, int program, bool drum, int note)
	{
		if(collecting)
		{
			if(drum)
				kitNotes[program].insert(note);
			else
				melodicUsed.emplace(bank, program);
			return 0;
		}
		if(drum)
		{
			for(const auto &g : kitGroups[program])
				if(g.lo <= note && note <= g.hi) return g.number;
			return std::nullopt;
		}
		const auto it = melodicNumber.find({bank, program});
		if(it == melodicNumber.end()) return std::nullopt;
		return it->second;
	}

	void Finish(std::vector<std::string> &warnings)
	{
		collecting = false;
		int number = 0;
		for(const auto &key : melodicUsed) melodicNumber[key] = number++;
		for(const auto &[kit, notesSet] : kitNotes)
		{
			const std::vector<int> notes(notesSet.begin(), notesSet.end());
			std::vector<std::vector<int>> groups;
			for(size_t i = 0; i < notes.size(); i += group) groups.emplace_back(notes.begin() + i, notes.begin() + std::min(notes.size(), i + group));
			for(size_t gi = 0; gi < groups.size(); ++gi)
			{
				const int lo = gi == 0 ? 0 : groups[gi].front();
				const int hi = gi + 1 == groups.size() ? 127 : groups[gi + 1].front() - 1;
				kitGroups[kit].push_back({lo, hi, number++});
			}
		}
		if(number > MaxPrograms)
		{
			Warn(warnings, "SEQ: the song plays " + std::to_string(number) + " instruments and drum groups, more than the " + std::to_string(MaxPrograms) + " VAB programs; the last " + std::to_string(number - MaxPrograms) + " are dropped.");
			for(auto it = melodicNumber.begin(); it != melodicNumber.end();) it = it->second >= MaxPrograms ? melodicNumber.erase(it) : std::next(it);
			for(auto &[kit, groupList] : kitGroups) groupList.erase(std::remove_if(groupList.begin(), groupList.end(), [](const Group &g) { return g.number >= MaxPrograms; }), groupList.end());
		}
	}

	struct Entry
	{
		int bank, program, number;
		bool drum;
		int lo, hi;
	};
	std::vector<Entry> Table() const
	{
		std::vector<Entry> out;
		for(const auto &[key, n] : melodicNumber) out.push_back({key.first, key.second, n, false, 0, 127});
		for(const auto &[kit, groupList] : kitGroups)
			for(const auto &g : groupList) out.push_back({128, kit, g.number, true, g.lo, g.hi});
		std::sort(out.begin(), out.end(), [](const Entry &a, const Entry &b) { return a.number < b.number; });
		return out;
	}
};

class SeqWriter
{
public:
	explicit SeqWriter(bool ps2 = false) : ps2(ps2) { }
	bool ps2;  // the CSL's SQ: note-offs without velocity, meta lengths, delta-skip bit
	std::string out;
	uint32_t tick = 0;
	int status = -1;
	size_t lastData = std::string::npos;  // the last data byte of the previous channel message
	void Delta(uint32_t t)
	{
		const uint32_t dt = t > tick ? t - tick : 0;
		tick = std::max(tick, t);
		// SQ: bit 7 on a channel message's last data byte means the next
		// delta time is 0 and left out (modmidi, VGMTrans read it so).
		if(ps2 && dt == 0 && lastData != std::string::npos)
		{
			out[lastData] = static_cast<char>(out[lastData] | 0x80);
			lastData = std::string::npos;
			return;
		}
		lastData = std::string::npos;
		char buf[5];
		int n = 0;
		uint32_t v = dt;
		buf[n++] = static_cast<char>(v & 0x7F);
		while(v >>= 7) buf[n++] = static_cast<char>(0x80 | (v & 0x7F));
		while(n) out.push_back(buf[--n]);
	}
	void Channel(uint32_t t, int st, std::initializer_list<int> data)
	{
		Delta(t);
		// SQ: a message with one data byte always has its status, since that
		// byte may get the delta-skip bit and would read as a status.
		if(st != status || (ps2 && data.size() == 1))
		{
			out.push_back(static_cast<char>(st));
			status = st;
		}
		for(int d : data) out.push_back(static_cast<char>(d));
		lastData = out.size() - 1;
	}
	void NoteOff(uint32_t t, int ch, int note)
	{
		if(ps2)
			Channel(t, 0x80 | ch, {note});
		else
			Channel(t, 0x90 | ch, {note, 0});
	}
	void Tempo(uint32_t t, uint32_t us)
	{
		Delta(t);
		us = std::min<uint32_t>(us, 0xFFFFFF);
		out += ps2 ? std::string("\xFF\x51\x03", 3) : std::string("\xFF\x51", 2);
		out.push_back(static_cast<char>(us >> 16));
		out.push_back(static_cast<char>(us >> 8));
		out.push_back(static_cast<char>(us));
		status = -1;
	}
	void End(uint32_t t)
	{
		Delta(t);
		out += std::string("\xFF\x2F\x00", 3);
		status = -1;
	}
};

constexpr int CcDataMsb = 6, CcNrpnLsb = 98, CcNrpnMsb = 99, CcRpnLsb = 100, CcRpnMsb = 101, CcBankMsb = 0, CcBankLsb = 32;
constexpr int NrpnLoopStart = 20, NrpnLoopEnd = 30;
bool PassController(int cc, bool ps2) { return cc == 7 || cc == 10 || cc == 11 || cc == 64 || (!ps2 && (cc == 91 || cc == 121)); }
// modmidi's velocity, volume and expression are linear amplitudes; MIDI's
// (General MIDI synths, OpenMPT's import) are squared.
int LinearLevel(int v) { return std::clamp(static_cast<int>(std::lround(v * v / 127.0)), v > 0 ? 1 : 0, 127); }

struct ChannelPlan
{
	std::vector<int> seqChannel;  // MIDI channel (with ports) -> SEQ channel
};

// Up to 16 SEQ channels for the MIDI channels that play notes; ports above
// the first take free channels, or share when all 16 are taken.
ChannelPlan PlanChannels(const MidiSong &song, std::vector<std::string> &warnings)
{
	std::set<int> used;
	for(const auto &e : song.events)
		if(e.kind == MidiEvent::NoteOn) used.insert(e.channel);
	ChannelPlan plan;
	plan.seqChannel.assign(256, -1);
	std::set<int> taken;
	for(int c : used)
		if(c < 16)
		{
			plan.seqChannel[c] = c;
			taken.insert(c);
		}
	int shared = 0;
	for(int c : used)
		if(c >= 16)
		{
			int target = c % 16;
			if(taken.count(target))
				for(int f = 0; f < 16; ++f)
					if(!taken.count(f))
					{
						target = f;
						break;
					}
			if(taken.count(target)) ++shared;
			plan.seqChannel[c] = target;
			taken.insert(target);
		}
	for(int c = 0; c < 256; ++c)
		if(plan.seqChannel[c] < 0) plan.seqChannel[c] = c % 16;
	if(shared) Warn(warnings, "SEQ: the song plays on " + std::to_string(used.size()) + " MIDI channels; " + std::to_string(shared) + " share a SEQ channel with another (16 at most).");
	return plan;
}

struct SeqResult
{
	std::string seq;
	std::map<int, std::set<int>> notes;  // SEQ program -> notes played
	std::map<int, int> bend;             // SEQ program -> pitch bend range
	std::vector<SongMapper::Entry> table;
};

// One pass over the song (writer null: only collecting for the mapper).
void Convert(const MidiSong &song, SongMapper &mapper, SeqWriter *writer, const ChannelPlan &channels, std::pair<int64_t, int64_t> loop, SeqResult &result, std::map<int, int> *dropped, bool ps2)
{
	constexpr int n = 256;
	std::vector<int> msb(n, 0), lsb(n, 0), prog(n, 0), seqProg(16, -1), bendRange(n, 2), rpnMsb(n, 127), rpnLsb(n, 127);
	std::vector<int> param(n, 0);  // 1 RPN, 2 NRPN: what CC6 edits
	std::vector<bool> drumPart(n, false);
	for(int c = 0; c < n; ++c) drumPart[c] = c % 16 == 9;
	std::map<std::pair<int, int>, std::deque<int>> active;  // (SEQ channel, note) -> programs
	std::map<std::tuple<uint32_t, int, int>, std::pair<int, int>> orphanOff;
	int unmapped = 0;
	auto emit = [&](uint32_t t, int st, std::initializer_list<int> data) {
		if(writer) writer->Channel(t, st, data);
	};
	auto setProg = [&](uint32_t t, int ch, int p) {
		if(seqProg[ch] != p)
		{
			emit(t, 0xC0 | ch, {p});
			seqProg[ch] = p;
		}
	};
	auto noteOff = [&](uint32_t t, int ch, int note) {
		auto it = active.find({ch, note});
		if(it == active.end() || it->second.empty()) return false;
		const int p = it->second.front();
		it->second.pop_front();
		setProg(t, ch, p);
		if(writer) writer->NoteOff(t, ch, note);
		return true;
	};
	std::vector<std::tuple<uint32_t, int, int>> loopMarks;
	if(loop.first >= 0) loopMarks = {{uint32_t(loop.first), NrpnLoopStart, 127}, {uint32_t(loop.second), NrpnLoopEnd, 0}};
	auto putLoopMarks = [&](uint64_t upto) {
		while(!loopMarks.empty() && std::get<0>(loopMarks.front()) <= upto)
		{
			const auto [t, kind, value] = loopMarks.front();
			loopMarks.erase(loopMarks.begin());
			if(kind == NrpnLoopEnd)  // notes held across the jump would never end
				for(auto &[key, stack] : active)
					while(!stack.empty()) noteOff(t, key.first, key.second);
			if(ps2)
			{
				// As Sony's tools write them: NRPN 0 then data entry 127 starts the
				// loop; CC38 0, data entry 127 and NRPN 1 end it (repeat forever).
				if(kind == NrpnLoopStart)
				{
					emit(t, 0xB0, {CcNrpnMsb, 0});
					emit(t, 0xB0, {CcDataMsb, 127});
				} else
				{
					emit(t, 0xB0, {38, 0});
					emit(t, 0xB0, {CcDataMsb, 127});
					emit(t, 0xB0, {CcNrpnMsb, 1});
				}
				continue;
			}
			emit(t, 0xB0, {CcNrpnMsb, kind});
			emit(t, 0xB0, {CcDataMsb, value});
		}
	};
	for(const auto &e : song.events)
	{
		putLoopMarks(e.tick);
		const int c = e.channel, ch = channels.seqChannel[c & 0xFF];
		switch(e.kind)
		{
		case MidiEvent::NoteOn:
		{
			const bool drum = drumPart[c] || msb[c] == 120 || msb[c] == 127;
			const int bank = msb[c] ? msb[c] : lsb[c];
			const auto p = mapper.Map(drum ? 128 : bank, prog[c], drum, e.a);
			if(!p)
			{
				++unmapped;
				break;
			}
			setProg(e.tick, ch, *p);
			emit(e.tick, 0x90 | ch, {e.a, ps2 ? LinearLevel(e.b) : e.b});
			active[{ch, e.a}].push_back(*p);
			if(writer)
			{
				result.notes[*p].insert(e.a);
				result.bend[*p] = std::max(result.bend.count(*p) ? result.bend[*p] : 0, bendRange[c]);
			}
			const auto orphan = orphanOff.find({e.tick, ch, e.a});
			if(orphan != orphanOff.end() && orphan->second > std::make_pair(e.track, e.index))
			{
				// Its note-off came after it in the file (zero-length note).
				orphanOff.erase(orphan);
				noteOff(e.tick, ch, e.a);
			}
			break;
		}
		case MidiEvent::NoteOff:
			if(!noteOff(e.tick, ch, e.a)) orphanOff[{e.tick, ch, e.a}] = {e.track, e.index};
			break;
		case MidiEvent::Program:
			prog[c] = e.a;
			break;
		case MidiEvent::Bend:
			emit(e.tick, 0xE0 | ch, {e.a, e.b});
			break;
		case MidiEvent::SysEx:
		{
			bool drum = false;
			const int part = GsRhythmPart(e, drum);
			if(part >= 0 && part < n) drumPart[part] = drum;
			break;
		}
		case MidiEvent::Control:
		{
			const int num = e.a, val = e.b;
			if(num == CcBankMsb)
				msb[c] = val;
			else if(num == CcBankLsb)
				lsb[c] = val;
			else if(num == 120 || num == 123)
			{
				for(auto &[key, stack] : active)
					if(key.first == ch)
						while(!stack.empty()) noteOff(e.tick, key.first, key.second);
			} else if(num == CcRpnMsb || num == CcRpnLsb)
			{
				param[c] = 1;
				(num == CcRpnMsb ? rpnMsb : rpnLsb)[c] = val;
				if(!ps2) emit(e.tick, 0xB0 | ch, {num, val});  // SQ: the bend range is in the HD
			} else if(num == CcNrpnMsb || num == CcNrpnLsb)
				param[c] = 2;
			else if(num == CcDataMsb)
			{
				if(param[c] == 1)
				{
					if(rpnMsb[c] == 0 && rpnLsb[c] == 0) bendRange[c] = std::clamp(val, 0, 127);
					if(!ps2) emit(e.tick, 0xB0 | ch, {num, val});
				}
			} else if(PassController(num, ps2))
			{
				if(num == 121) param[c] = 0;
				emit(e.tick, 0xB0 | ch, {num, ps2 && (num == 7 || num == 11) ? LinearLevel(val) : val});
			}
			if(dropped && !PassController(num, ps2) && num != CcDataMsb && num != CcRpnMsb && num != CcRpnLsb) ++(*dropped)[num];
			break;
		}
		case MidiEvent::Tempo:
			if(writer && e.tick > 0) writer->Tempo(e.tick, e.value);
			break;
		default:
			break;
		}
	}
	const uint32_t last = song.events.empty() ? 0 : song.events.back().tick;
	for(auto &[key, stack] : active)
		while(!stack.empty()) noteOff(last, key.first, key.second);
	putLoopMarks(std::numeric_limits<uint64_t>::max());
	if(unmapped && writer) std::cerr << "Warning: " << (ps2 ? "SQ" : "SEQ") << ": " << unmapped << " notes have no program and were dropped.\n";
}

SeqResult MidiToSeq(const MidiSong &song, std::vector<std::string> &warnings, const Target &target)
{
	const bool ps2 = target.ps2;
	SeqResult result;
	const auto channels = PlanChannels(song, warnings);
	auto loop = FindMidiLoop(song);
	SongMapper mapper;
	mapper.group = target.drumGroup;
	Convert(song, mapper, nullptr, channels, {-1, -1}, result, nullptr, ps2);
	mapper.Finish(warnings);
	SeqWriter writer(ps2);
	if(ps2)
	{
		// The SQ has no header tempo; channels start at General MIDI's volume 100.
		uint32_t first = 500000;
		for(const auto &e : song.events)
			if(e.tick > 0)
				break;
			else if(e.kind == MidiEvent::Tempo)
				first = e.value;
		writer.Tempo(0, first);
		std::set<int> used;
		for(const auto &e : song.events)
			if(e.kind == MidiEvent::NoteOn) used.insert(channels.seqChannel[e.channel & 0xFF]);
		for(int ch : used) writer.Channel(0, 0xB0 | ch, {7, LinearLevel(100)});
	}
	std::map<int, int> dropped;
	Convert(song, mapper, &writer, channels, loop, result, &dropped, ps2);
	writer.End(std::max<uint32_t>(song.endTick, writer.tick + (loop.first >= 0 ? 1 : 0)));
	for(const auto &[num, count] : dropped)
	{
		if(num == CcBankMsb || num == CcBankLsb || num == 38 || num == 120 || num == 123 || num == 111 || num == 102 || num == 103 || num == CcNrpnMsb || num == CcNrpnLsb) continue;
		if(ps2 && num == 121) continue;  // a reset at the start: nothing is lost
		Warn(warnings, std::string(ps2 ? "SQ: modmidi" : "SEQ: libsnd") + " has no controller " + std::to_string(num) + "; " + std::to_string(count) + " events dropped.");
	}
	uint32_t tempo = 500000;
	int numerator = 4, denominator = 2;
	for(const auto &e : song.events)
	{
		if(e.tick > 0) break;
		if(e.kind == MidiEvent::Tempo) tempo = e.value;
		if(e.kind == MidiEvent::TimeSignature)
		{
			numerator = e.value >> 8;
			denominator = e.value & 0xFF;
		}
	}
	if(!song.hasTempo) Warn(warnings, std::string(target.seq) + ": the MIDI file has no tempo; 120 BPM is used.");
	if(ps2)
	{
		result.seq = writer.out;
		result.table = mapper.Table();
		return result;
	}
	std::string &seq = result.seq;
	seq = "pQES";
	seq += std::string("\x00\x00\x00\x01", 4);
	seq.push_back(static_cast<char>(song.division >> 8));
	seq.push_back(static_cast<char>(song.division));
	tempo = std::min<uint32_t>(tempo, 0xFFFFFF);
	seq.push_back(static_cast<char>(tempo >> 16));
	seq.push_back(static_cast<char>(tempo >> 8));
	seq.push_back(static_cast<char>(tempo));
	seq.push_back(static_cast<char>(numerator));
	seq.push_back(static_cast<char>(denominator));
	seq += writer.out;
	// mid2seqp's instrument table after the end-of-track (libsnd stops
	// reading there), so sf2vab --seq can build a VAB from another bank.
	result.table = mapper.Table();
	std::string text;
	for(const auto &t : result.table)
		text += std::to_string(t.bank) + " " + std::to_string(t.program) + " " + std::to_string(t.number) + (t.drum ? " keys=" + std::to_string(t.lo) + "-" + std::to_string(t.hi) + " drums" : " melodic") + "\n";
	if(!text.empty())
	{
		seq += "VMAP";
		const uint32_t len = static_cast<uint32_t>(text.size());
		for(int i = 0; i < 4; ++i) seq.push_back(static_cast<char>(len >> (8 * i)));
		seq += text;
	}
	return result;
}

void Put16(std::string &s, unsigned v)
{
	s.push_back(static_cast<char>(v & 0xFF));
	s.push_back(static_cast<char>((v >> 8) & 0xFF));
}
void Put32(std::string &s, uint32_t v)
{
	Put16(s, v & 0xFFFF);
	Put16(s, v >> 16);
}

constexpr double SpuMaxRate16 = 63000;  // PS2: VAG info rates are 16-bit, with room for a semitone fraction
constexpr size_t Spu2RamSize = 0x200000, Spu2DataStart = 0x5010, Spu2EffectAreas = 2 * 0x20000;

// The programs, tones and encoded samples of a song for one SPU.
struct SpuBank
{
	Pool pool;
	std::vector<std::unique_ptr<Program>> programs = std::vector<std::unique_ptr<Program>>(MaxPrograms);
	std::vector<Program *> used;
	std::vector<VagEntry *> entries;
	size_t budget = 0;
};

// Tones for each song program from the zones its notes play (velocity
// 100), reduced to the target's limits, then the samples resampled for the
// pitch limits and the RAM budget and encoded.
void BuildBank(SpuBank &out, SeqResult &seq, const SoundBank &bank, const Target &target, const SeqOptions &options, std::vector<std::string> &warnings)
{
	const double attenScale = bank.dls ? 1.0 : 0.4;  // EMU/FluidSynth convention for SF2
	Pool &pool = out.pool;
	std::map<std::pair<const BankSample *, int>, VagEntry *> entryOf;
	for(const auto &t : seq.table)
	{
		const auto notesIt = seq.notes.find(t.number);
		if(notesIt == seq.notes.end() || t.number >= MaxPrograms) continue;
		std::set<int> notes;
		for(int k : notesIt->second)
			if(t.lo <= k && k <= t.hi) notes.insert(k);
		const BankInstrument *ins = FindInstrument(bank, t.drum ? 128 : t.bank, t.program, t.drum, warnings);
		if(!ins) continue;  // FindInstrument warned
		std::vector<const BankZone *> zones;
		for(const auto &z : ins->zones)
			if(z.velLo <= RepresentativeVelocity && RepresentativeVelocity <= z.velHi) zones.push_back(&z);
		if(zones.empty())
			for(const auto &z : ins->zones) zones.push_back(&z);
		auto prog = std::make_unique<Program>();
		prog->name = ins->name + " (bank " + std::to_string(ins->bank) + " program " + std::to_string(ins->program) + ")";
		prog->bend = seq.bend.count(t.number) ? std::clamp(seq.bend[t.number], 1, 48) : 2;
		for(const auto *z : zones)
		{
			const auto &s = bank.samples[z->sample];
			auto &entry = entryOf[{&s, 0}];
			if(!entry)
			{
				VagEntry e;
				e.name = s.name;
				e.data = s.pcm;
				e.rate = s.rate;
				e.looped = s.looped;
				e.lsa = s.looped ? static_cast<int>(s.loopStart) : 0;
				e.lea = static_cast<int>(s.looped ? s.loopEnd : s.pcm.size());
				e.src = s.source;
				e.partner = s.partner;
				pool.entries.push_back(std::move(e));
				entry = &pool.entries.back();
			}
			std::vector<int> played;
			for(int k : notes)
				if(z->keyLo <= k && k <= z->keyHi) played.push_back(k);
			if(played.empty()) continue;  // the song plays none of its notes
			const auto [a1, a2] = ZoneAdsr(*z, target.rate);
			auto addTone = [&](int lo, int hi) {
				const double root = RootAt(*z, (lo + hi) / 2.0);
				Tone tone{lo, hi, entry, root + 12.0 * std::log2(target.rate / entry->rate), root, std::max(0.0, z->attenuation * attenScale), z->pan, a1, a2, t.drum};
				prog->tones.push_back(pool.Add(tone));
			};
			// Drum zones whose keys do not change the pitch get a tone a key.
			if(t.drum && z->scaleTuning != 100)
				for(int k : played) addTone(k, k);
			else
				addTone(played.front(), played.back());
		}
		if(prog->tones.empty())
		{
			Warn(warnings, std::string(target.bank) + ": " + target.seq + " program " + std::to_string(t.number) + " ('" + ins->name + "'): no zone covers the notes it plays.");
			continue;
		}
		ReduceProgram(pool, *prog, warnings, target);
		out.programs[t.number] = std::move(prog);
	}
	for(auto &p : out.programs)
		if(p) out.used.push_back(p.get());
	if(out.used.empty()) throw std::runtime_error("Nothing in the song can be played with its sound bank.");
	LimitVags(out.used, warnings, target);

	// Per-sample bounds from the final key ranges: the SPU plays at most 4x
	// its output rate, a VAB center note must be 0-127 and a PS2 VAG info
	// rate fit 16 bits.
	{
		std::set<VagEntry *> seen;
		for(auto *p : out.used)
			for(auto *t : p->tones)
				if(seen.insert(t->entry).second) out.entries.push_back(t->entry);
	}
	for(auto *p : out.used)
		for(auto *t : p->tones)
		{
			auto *e = t->entry;
			if(!target.ps2) e->maxEff = std::max(e->maxEff, t->eff);
			const double room = t->eff + SpuMaxUp - std::min(t->keyHi + p->bend, PitchFixMaxKey);
			if(room < 0)
			{
				// Rate at which the lowest key still plays at the output rate or
				// more: going down to it loses nothing audible.
				const double lossless = target.rate / std::pow(2.0, (t->keyLo - t->root) / 12.0);
				const double need = e->rate * std::pow(2.0, room / 12.0);
				e->pitchCap = std::min(e->pitchCap, std::max(need, std::min(lossless, 8000.0)));
			}
			if(!target.ps2 && t->eff < 0) e->pitchCap = std::min(e->pitchCap, e->rate * std::pow(2.0, t->eff / 12.0));
			if(target.ps2) e->pitchCap = std::min(e->pitchCap, SpuMaxRate16);
		}
	if(target.ps2)
		out.budget = Spu2RamSize - Spu2DataStart - Spu2EffectAreas - std::min<size_t>(options.reserve, Spu2RamSize - Spu2DataStart - Spu2EffectAreas);
	else if(options.console == "ps2")
		// A VAB for the PS2's PSM player: SPU2 RAM, VAG sizes in 16 bits.
		out.budget = Spu2RamSize - Spu2DataStart - Spu2EffectAreas - std::min<size_t>(options.reserve, Spu2RamSize - Spu2DataStart - Spu2EffectAreas);
	else
		out.budget = std::min<size_t>(VbMaxSize, SpuRamSize - SpuVbStart - std::min<size_t>(options.reserve, SpuRamSize - SpuVbStart));
	bool fits = true;
	const auto plans = ChooseCap(out.entries, options.fit, out.budget, fits, target);
	int pitchFixed = 0;
	for(auto *e : out.entries)
	{
		const auto &plan = plans.at(e);
		pitchFixed += plan.r < 1.0 && plan.r * e->rate <= e->pitchCap * 1.0001;
		auto [pcm, loopStart] = RenderEntry(*e, plan);
		e->outRate = e->rate * plan.r;
		e->adpcm = EncodeVag(std::move(pcm), loopStart);
	}
	if(pitchFixed) std::cerr << target.bank << ": " << pitchFixed << " samples resampled so their key ranges stay within the SPU's pitch limits.\n";
}

std::vector<Tone *> SortedTones(const Program *p)
{
	std::vector<Tone *> tones;
	if(p) tones = p->tones;
	std::stable_sort(tones.begin(), tones.end(), [](const Tone *a, const Tone *b) { return std::tie(a->keyLo, a->keyHi) < std::tie(b->keyLo, b->keyHi); });
	return tones;
}

// The bank's samples in program and key order, each once: id -> entry.
std::vector<const VagEntry *> SampleOrder(const SpuBank &b)
{
	std::vector<const VagEntry *> order;
	std::set<const VagEntry *> seen;
	for(auto *p : b.used)
		for(auto *t : SortedTones(p))
			if(seen.insert(t->entry).second) order.push_back(t->entry);
	return order;
}

void CheckBudget(size_t used, const SpuBank &b, const SeqOptions &options, const char *what)
{
	if(used <= b.budget) return;
	throw std::runtime_error(options.fit ? std::string("The ") + what + " does not fit in SPU RAM even at 8 kHz."
										 : std::string("The ") + what + " (" + std::to_string(used) + " bytes) does not fit in SPU RAM (" + std::to_string(b.budget) + " bytes); use --fit to lower sample rates.");
}
}  // namespace

std::vector<Output> WritePs1Seq(const std::string &midiData, const std::string &bankData, const std::filesystem::path &output, const SeqOptions &options)
{
	std::vector<std::string> warnings;
	const auto song = ReadMidi(midiData, warnings);
	const auto bank = ReadSoundBank(bankData, warnings);
	auto seq = MidiToSeq(song, warnings, Ps1);
	const bool reverb = options.reserve > 0;
	SpuBank built;
	BuildBank(built, seq, bank, Ps1, options, warnings);

	// Pack the VH and VB.
	std::map<const VagEntry *, int> vagId;
	std::string vb;
	std::vector<unsigned> sizes{0};
	for(const auto *e : SampleOrder(built))
	{
		vagId[e] = static_cast<int>(sizes.size());
		sizes.push_back(static_cast<unsigned>(e->adpcm.size() / 8));
		vb += e->adpcm;
	}
	if(sizes.size() - 1 > Ps1.vags) throw std::runtime_error("The VAB needs more than 254 samples.");
	std::string progTable, toneTable;
	unsigned ps = 0, ts = 0;
	std::set<std::string> clamped;
	int shortTones = 0;
	std::string emptyTone(32, '\0');
	emptyTone[14] = '\xB1';
	emptyTone[15] = '\xB2';
	for(int i = 0; i < 4; ++i) emptyTone[24 + 2 * i] = static_cast<char>(0xC0 + i);
	for(int num = 0; num < MaxPrograms; ++num)
	{
		Program *p = built.programs[num].get();
		const auto tones = SortedTones(p);
		progTable.push_back(static_cast<char>(tones.size()));
		progTable += std::string("\x7F\x14\xFF\x40\x00", 5);
		Put16(progTable, 0);
		Put32(progTable, 0xFFFFFFFF);
		Put32(progTable, 0xFFFFFFFF);
		if(tones.empty()) continue;
		++ps;
		ts += static_cast<unsigned>(tones.size());
		for(auto *t : tones)
		{
			const auto *e = t->entry;
			const double eff = t->eff + 12.0 * std::log2(e->rate / e->outRate);
			auto [center, shift, clamp] = CenterShift(eff);
			// psmplayer: the center note and a shift in signed cents, and a linear volume.
			if(options.psmBank)
			{
				center = std::clamp(static_cast<int>(std::lround(eff)), 0, 127);
				clamp = std::abs(center - eff) > 0.5;
				shift = static_cast<int>(std::lround(100 * (center - eff))) & 0xFF;
			}
			if(clamp) clamped.insert(p->name);
			if(std::min(t->keyHi, PitchFixMaxKey) > static_cast<int>(std::floor(eff + SpuMaxUp - p->bend + 0.01))) ++shortTones;
			const int vol = std::clamp(static_cast<int>(std::nearbyint(127 * std::pow(10.0, -t->atten / (options.psmBank ? 200.0 : 400.0)))), 0, 127);
			const int pan = std::clamp(static_cast<int>(std::nearbyint(64 + t->pan * 64 / 500.0)), 0, 127);
			const int bytes[16] = {0, reverb ? 4 : 0, vol, pan, center, shift, t->keyLo, t->keyHi, 0, 0, 0, 0, p->bend, p->bend, 0xB1, 0xB2};
			for(int b : bytes) toneTable.push_back(static_cast<char>(b));
			Put16(toneTable, t->adsr1);
			Put16(toneTable, t->adsr2);
			Put16(toneTable, static_cast<unsigned>(num));
			Put16(toneTable, static_cast<unsigned>(vagId[e]));
			if(options.psmBank)
			{
				// midi2psm's sample rate / 16 for the player, then zeroes.
				Put16(toneTable, static_cast<unsigned>(std::min(65535.0, std::round(e->outRate / 16))));
				for(int i = 1; i < 4; ++i) Put16(toneTable, 0);
			} else
				for(int i = 0; i < 4; ++i) Put16(toneTable, 0xC0 + i);
		}
		for(size_t i = tones.size(); i < Ps1.tones; ++i) toneTable += emptyTone;
	}
	if(!clamped.empty()) Warn(warnings, "VAB: a center note is out of range (the pitch is wrong) in " + *clamped.begin() + (clamped.size() > 1 ? " and others." : "."));
	if(shortTones) Warn(warnings, "VAB: " + std::to_string(shortTones) + " tones cannot reach their top keys in tune (the SPU plays at most 4x; higher keys play flat).");
	std::string vagTable;
	for(size_t i = 0; i < 256; ++i) Put16(vagTable, i < sizes.size() ? sizes[i] : 0);
	const size_t vhSize = 32 + progTable.size() + toneTable.size() + vagTable.size();
	std::string vh = "pBAV";
	Put32(vh, VabVersion);
	Put32(vh, 0);
	Put32(vh, static_cast<uint32_t>(vhSize + vb.size()));
	Put16(vh, 0);
	Put16(vh, ps);
	Put16(vh, ts);
	Put16(vh, static_cast<unsigned>(sizes.size() - 1));
	vh += std::string("\x7F\x40\x00\x00", 4);
	Put32(vh, 0);
	vh += progTable + toneTable + vagTable;

	for(const auto &w : warnings) std::cerr << "Warning: " << w << '\n';
	std::cerr << "SEQ: " << seq.table.size() << " programs, " << ps << " in the VAB with " << ts << " tones and " << sizes.size() - 1 << " samples; VB " << vb.size()
			  << " bytes of " << built.budget << " available in SPU RAM.\n";
	CheckBudget(VbSize(vb.size()), built, options, "VAB body");
	std::vector<Output> files{{output, seq.seq}};
	auto base = output;
	if(options.split)
	{
		files.push_back({base.replace_extension(".vh"), vh});
		files.push_back({base.replace_extension(".vb"), vb});
	} else
		files.push_back({base.replace_extension(".vab"), vh + vb});
	return files;
}

namespace
{
// A CSL chunk: "IECS" and the type reversed (the libraries compare words),
// size, highest index, offsets from the chunk start (0xFFFFFFFF: none), the
// records; padded to 16 bytes.
std::string CslChunk(const char *type, const std::vector<std::string> &records)
{
	std::string c = "IECS";
	c += std::string(type, 4);
	std::reverse(c.begin() + 4, c.end());
	Put32(c, 0);
	Put32(c, static_cast<uint32_t>(records.empty() ? 0 : records.size() - 1));
	size_t at = 16 + 4 * records.size();
	std::string body;
	for(const auto &r : records)
	{
		Put32(c, r.empty() ? 0xFFFFFFFF : static_cast<uint32_t>(at + body.size()));
		body += r;
	}
	c += body;
	while(c.size() % 16) c.push_back('\0');
	for(int i = 0; i < 4; ++i) c[8 + i] = static_cast<char>(c.size() >> (8 * i));
	return c;
}

std::string CslVersion()
{
	std::string v = "IECSsreV";
	Put32(v, 16);
	Put16(v, 0);
	v.push_back(2);  // version 2.0, as Sony's tools write
	v.push_back(0);
	return v;
}
}  // namespace

std::vector<Output> WritePs2Csl(const std::string &midiData, const std::string &bankData, const std::filesystem::path &output, const SeqOptions &options)
{
	std::vector<std::string> warnings;
	const auto song = ReadMidi(midiData, warnings);
	const auto bank = ReadSoundBank(bankData, warnings);
	if(song.division == 0 || song.division >= 0x8000) throw std::runtime_error("SQ: the MIDI file's division is not in ticks a quarter note.");
	auto seq = MidiToSeq(song, warnings, Ps2);
	bool reverb = false;
	for(const auto &e : song.events) reverb |= e.kind == MidiEvent::Control && e.a == 91 && e.b > 0;
	SpuBank built;
	BuildBank(built, seq, bank, Ps2, options, warnings);

	// BD: the samples (each starts with a silent block, so the BD does too).
	std::map<const VagEntry *, uint32_t> offsetOf;
	std::string bd;
	for(const auto *e : SampleOrder(built))
	{
		offsetOf[e] = static_cast<uint32_t>(bd.size());
		bd += e->adpcm;
	}
	// HD: a program a song program, a split a tone with its own sample set,
	// sample and VAG info. The VAG info's rate puts the fractional root in
	// (base note: the nearest key), so keys play as the zone does.
	std::vector<std::string> vagInfos, samples, sets, programs(MaxPrograms);
	std::map<std::tuple<uint32_t, unsigned, bool>, int> vagInfoOf;
	int shortTones = 0, splits = 0;
	std::set<std::string> clamped;
	for(int num = 0; num < MaxPrograms; ++num)
	{
		const Program *p = built.programs[num].get();
		const auto tones = SortedTones(p);
		if(tones.empty()) continue;
		std::string splitBlocks;
		int number = 0;
		for(auto *t : tones)
		{
			const auto *e = t->entry;
			const int base = std::clamp(static_cast<int>(std::lround(t->root)), 0, 127);
			double rate = e->outRate * std::pow(2.0, (base - t->root) / 12.0);
			if(rate > 0xFFFF || rate < 1)
			{
				clamped.insert(p->name);
				rate = std::clamp(rate, 1.0, double(0xFFFF));
			}
			const double eff = t->root + 12.0 * std::log2(Ps2.rate / e->outRate);
			if(std::min(t->keyHi, PitchFixMaxKey) > static_cast<int>(std::floor(eff + SpuMaxUp - p->bend + 0.01))) ++shortTones;
			const auto key = std::make_tuple(offsetOf[e], static_cast<unsigned>(std::lround(rate)), e->looped);
			auto [it, added] = vagInfoOf.try_emplace(key, static_cast<int>(vagInfos.size()));
			if(added)
			{
				std::string v;
				Put32(v, std::get<0>(key));
				Put16(v, std::get<1>(key));
				v.push_back(e->looped ? 1 : 0);
				v.push_back('\xFF');
				vagInfos.push_back(v);
			}
			// Sample param (42 bytes): VAG info, velocity range, base note,
			// pan, priority, linear volume, ADSR, key follow centres at 60,
			// SPU routing (direct L/R on both cores, effect sends with reverb).
			const int vol = std::clamp(static_cast<int>(std::lround(127 * std::pow(10.0, -t->atten / 200.0))), 0, 127);
			const int pan = std::clamp(static_cast<int>(std::lround(64 + t->pan * 64 / 500.0)), 0, 127);
			std::string s;
			Put16(s, static_cast<unsigned>(it->second));
			for(int b : {0, 64, 127, 0, 1, 0, 0, 1, 0, base, 0, pan, 0, 10, vol, 0xFF}) s.push_back(static_cast<char>(b));
			Put16(s, t->adsr1);
			Put16(s, t->adsr2);
			for(int i = 0; i < 5; ++i)
			{
				s.push_back(0);
				s.push_back(60);
			}
			for(int i = 0; i < 4; ++i) Put16(s, 0);
			s.push_back(0);
			s.push_back(static_cast<char>(0x33 | (reverb ? 0x0C : 0)));
			const int sampleIndex = static_cast<int>(samples.size());
			samples.push_back(s);
			std::string set;
			for(int b : {0, 0, 127, 1}) set.push_back(static_cast<char>(b));
			Put16(set, static_cast<unsigned>(sampleIndex));
			const int setIndex = static_cast<int>(sets.size());
			sets.push_back(set);
			// Split block (20 bytes); the bend range in 1/128 semitones.
			Put16(splitBlocks, static_cast<unsigned>(setIndex));
			for(int b : {t->keyLo, 0, t->keyHi, number++}) splitBlocks.push_back(static_cast<char>(b));
			Put16(splitBlocks, static_cast<unsigned>(p->bend * 128));
			Put16(splitBlocks, static_cast<unsigned>(p->bend * 128));
			for(int b : {0, 60, 0, 60, 0, 60, 127, 64, 0, 0}) splitBlocks.push_back(static_cast<char>(b));
			++splits;
		}
		if(number > 255) throw std::runtime_error("HD: a program needs more than 255 splits.");
		// Program param (36 bytes), then its splits.
		std::string prog;
		Put32(prog, 36);
		for(int b : {number, 20, 127, 64, 0, 0, 0, 60, 0, 0xFF, 0, 0, 0, 0, 0, 0}) prog.push_back(static_cast<char>(b));
		Put16(prog, 100);
		Put16(prog, 100);
		for(int i = 0; i < 4; ++i) Put16(prog, 128);
		for(int i = 0; i < 4; ++i) prog.push_back(0);
		programs[num] = prog + splitBlocks;
	}
	while(!programs.empty() && programs.back().empty()) programs.pop_back();
	if(!clamped.empty()) Warn(warnings, "HD: a sample rate is out of range (the pitch is wrong) in " + *clamped.begin() + (clamped.size() > 1 ? " and others." : "."));
	if(shortTones) Warn(warnings, "HD: " + std::to_string(shortTones) + " splits cannot reach their top keys in tune (the SPU2 plays at most 4x; higher keys play flat).");
	const std::string vagi = CslChunk("Vagi", vagInfos), smpl = CslChunk("Smpl", samples), sset = CslChunk("Sset", sets), progc = CslChunk("Prog", programs);
	const uint32_t atVagi = 0x50, atSmpl = atVagi + uint32_t(vagi.size()), atSset = atSmpl + uint32_t(smpl.size()), atProg = atSset + uint32_t(sset.size());
	std::string hd = CslVersion() + "IECSdaeH";
	Put32(hd, 64);
	Put32(hd, atProg + static_cast<uint32_t>(progc.size()));
	Put32(hd, static_cast<uint32_t>(bd.size()));
	Put32(hd, atProg);
	Put32(hd, atSset);
	Put32(hd, atSmpl);
	Put32(hd, atVagi);
	Put32(hd, 0xFFFFFFFF);  // no sound effect timbres
	for(int i = 0; i < 6; ++i) Put32(hd, 0xFFFFFFFF);
	hd += vagi + smpl + sset + progc;

	// SQ: version, header, one MIDI data block (number 0).
	std::string block;
	Put32(block, 6);
	Put16(block, song.division);
	block += seq.seq;
	std::string midi = "IECSidiM";
	Put32(midi, 0);
	Put32(midi, 0);
	Put32(midi, 0x14);
	midi += block;
	while(midi.size() % 16) midi.push_back('\0');
	for(int i = 0; i < 4; ++i) midi[8 + i] = static_cast<char>(midi.size() >> (8 * i));
	std::string sq = CslVersion() + "IECSuqeS";
	Put32(sq, 32);
	Put32(sq, static_cast<uint32_t>(0x30 + midi.size()));
	Put32(sq, 0xFFFFFFFF);  // no song chunk
	Put32(sq, 0x30);
	Put32(sq, 0xFFFFFFFF);
	Put32(sq, 0xFFFFFFFF);
	sq += midi;

	for(const auto &w : warnings) std::cerr << "Warning: " << w << '\n';
	int ps = 0;
	for(const auto &p : programs) ps += !p.empty();
	std::cerr << "SQ: " << seq.table.size() << " programs, " << ps << " in the HD with " << splits << " splits and " << offsetOf.size() << " samples; BD " << bd.size() << " bytes of "
			  << built.budget << " available in SPU2 RAM.\n";
	CheckBudget(bd.size(), built, options, "BD");
	auto base = output;
	return {{output, sq}, {base.replace_extension(".hd"), hd}, {base.replace_extension(".bd"), bd}};
}

}  // namespace conv
