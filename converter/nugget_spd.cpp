// Register dumps (SPUDUMP packets, specs/spd.md) from PSM sequences: the
// song becomes a PSM sequence and bank for the console (nugget_psm.cpp), and
// a simulation of the console's PSM player (psmplayer's rules: voices, gain,
// pan, pitch) records the register writes it would make. Consoles without
// hardware envelopes (N64, GBA, DS) get the envelope as volume writes.
#include "nugget.h"
#include "seq_model.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>

namespace conv
{
namespace
{
using Writes = std::vector<uint32_t>;  // register offset << 16 | value
uint32_t W(uint32_t offset, uint32_t value) { return offset << 16 | (value & 0xFFFF); }

// psmplayer's computePitch: 2^((note - center) / 12 + cents / 1200) * 0x1000
// in its integer steps, at most 0x3FFF.
uint16_t SpuPitch(int note, int center, int shift, int bendCents)
{
	static const uint16_t ratio[12] = {4096, 4340, 4598, 4871, 5161, 5468, 5793, 6137, 6502, 6889, 7298, 7732};
	int diff = std::min(note, 127) - std::min(center, 127), cents = shift + bendCents;
	while(cents >= 50) cents -= 100, ++diff;
	while(cents < -50) cents += 100, --diff;
	const int octaves = diff >= 0 ? diff / 12 : (diff - 11) / 12;
	uint32_t pitch = ratio[diff - octaves * 12];
	if(octaves > 0)
		pitch <<= std::min(octaves, 16);
	else if(octaves < 0)
		pitch >>= std::min(-octaves, 31);
	if(cents)
	{
		pitch = std::min<uint32_t>(pitch, 0x7FFF);
		pitch = (pitch * static_cast<uint32_t>(65536 + cents * 38)) >> 16;
	}
	return static_cast<uint16_t>(std::min<uint32_t>(pitch, 0x3FFF));
}

double Gain(int vol, int pan) { return vol * pan / (127.0 * 127.0); }

// A console's registers as the PSM player drives them.
class Backend
{
public:
	virtual ~Backend() = default;
	virtual const char *Magic() const = 0;
	virtual int Voices() const = 0;
	// A tone's volume (0-127) and pan (0-127); false if it has nothing to play.
	virtual bool Tone(int program, int tone, int &volume, int &pan) const = 0;
	// vol 0-127, panL and panR 0-127, as psmplayer computes them.
	virtual void NoteOn(int v, int program, int tone, int note, int vol, int panL, int panR, int bendCents) = 0;
	virtual void Volume(int v, int vol, int panL, int panR) = 0;
	virtual void Pitch(int v, int note, int bendCents) = 0;
	virtual void NoteOff(int v) = 0;
	// The end of the tick that ends at `seconds`: the writes it makes.
	virtual void Tick(double seconds, Writes &w) = 0;
	virtual void Prologue(Writes &w) = 0;
	virtual void Silence(Writes &w) = 0;
	// Whether a released voice can still be heard (software envelopes).
	virtual bool Sounding() const { return false; }
	// Sample data packets: address in 8-byte units, data.
	virtual std::vector<std::pair<uint32_t, std::string>> Samples() const = 0;
	// Further packets before the order table (type, payload).
	virtual std::vector<std::pair<int, Writes>> Packets() const { return {}; }
	int used = 0;  // voices used: the highest keyed + 1
};

// ------------------------------------------------ PS1 SPU (and the PS2's SPU2)
// The VAB: psmplayer's layout. Samples from 0x1010 (PS1) or 0x5010 (PS2).
struct Vab
{
	std::string vh, body;
	int programs = 0;
	std::vector<uint32_t> addr;  // VAG addresses in bytes
	Vab(const std::vector<Output> &bank, uint32_t base)
	{
		vh = bank[0].bytes;
		programs = static_cast<int>(Le(vh, 18, 2));
		const int vags = static_cast<int>(Le(vh, 22, 2));
		const size_t sizes = 32 + 2048 + size_t(programs) * 512;
		body = bank.size() > 1 ? bank[1].bytes : vh.substr(std::min(vh.size(), sizes + 512));
		uint32_t at = base;
		for(int i = 0; i <= std::min(vags, 254); ++i)
		{
			addr.push_back(at);
			at += Le(vh, sizes + 2 * i, 2) << 3;
		}
	}
	size_t ToneAt(int p, int t) const { return 32 + 2048 + 32 * (16 * size_t(p) + t); }
	bool Tone(int p, int t, int &vol, int &pan) const
	{
		if(p < 0 || p >= programs || t < 0 || t > 15) return false;
		const auto vag = static_cast<int16_t>(Le(vh, ToneAt(p, t) + 22, 2));
		if(vag < 0 || static_cast<size_t>(vag) >= addr.size()) return false;
		vol = Le(vh, ToneAt(p, t) + 2, 1);
		pan = Le(vh, ToneAt(p, t) + 3, 1);
		return true;
	}
};

class Spu : public Backend
{
public:
	// ps2: the SPU2's registers (two cores, 48 voices, addresses in
	// halfwords, 48 kHz pitch); otherwise the PS1's.
	Spu(const std::vector<Output> &bank, bool ps2) : vab(bank, ps2 ? 0x5010 : 0x1010), ps2(ps2) { }
	const char *Magic() const override { return ps2 ? "PS2SPUDUMPv1r1\0\0" : "PSXSPUDUMPv1r1\0\0"; }
	int Voices() const override { return ps2 ? 48 : 24; }
	bool Tone(int p, int t, int &vol, int &pan) const override { return vab.Tone(p, t, vol, pan); }
	void NoteOn(int v, int p, int t, int note, int vol, int panL, int panR, int bend) override
	{
		const size_t at = vab.ToneAt(p, t);
		auto &s = state[v];
		s.center = Le(vab.vh, at + 4, 1);
		s.shift = static_cast<int8_t>(Le(vab.vh, at + 5, 1));
		Volume(v, vol, panL, panR);
		Pitch(v, note, bend);
		const uint32_t addr = vab.addr[static_cast<int16_t>(Le(vab.vh, at + 22, 2))];
		if(ps2)
		{
			pending.push_back(W(Va(v), addr >> 17));
			pending.push_back(W(Va(v) + 2, addr >> 1));
			pending.push_back(W(Vp(v) + 6, Le(vab.vh, at + 16, 2)));
			pending.push_back(W(Vp(v) + 8, Le(vab.vh, at + 18, 2)));
		} else
		{
			pending.push_back(W(Vp(v) + 6, addr >> 3));
			pending.push_back(W(Vp(v) + 8, Le(vab.vh, at + 16, 2)));
			pending.push_back(W(Vp(v) + 10, Le(vab.vh, at + 18, 2)));
		}
		on |= uint64_t(1) << v;
		off &= ~(uint64_t(1) << v);
		used = std::max(used, v + 1);
	}
	void Volume(int v, int vol, int panL, int panR) override
	{
		pending.push_back(W(Vp(v), static_cast<uint32_t>(vol * panL * 0x3FFF / (127 * 127))));
		pending.push_back(W(Vp(v) + 2, static_cast<uint32_t>(vol * panR * 0x3FFF / (127 * 127))));
	}
	void Pitch(int v, int note, int bend) override
	{
		uint32_t pitch = SpuPitch(note, state[v].center, state[v].shift, bend);
		if(ps2) pitch = std::min<uint32_t>(0x3FFF, static_cast<uint32_t>(std::lround(pitch * 44100.0 / 48000.0)));  // the VAB is at 44.1 kHz
		pending.push_back(W(Vp(v) + 4, pitch));
	}
	void NoteOff(int v) override
	{
		off |= uint64_t(1) << v;
		on &= ~(uint64_t(1) << v);
	}
	void Tick(double, Writes &w) override
	{
		w.insert(w.end(), pending.begin(), pending.end());
		pending.clear();
		Keys(w, ps2 ? 0x1A4 : 0x18C, off);
		Keys(w, ps2 ? 0x1A0 : 0x188, on);
		on = off = 0;
	}
	void Prologue(Writes &w) override
	{
		if(ps2)
			for(uint32_t core = 0; core < 2; ++core)
			{
				const uint32_t b = core * 0x400;
				w.push_back(W(b + 0x19A, 0xC000));               // ATTR: core on
				for(uint32_t r = 0x180; r <= 0x196; r += 2) w.push_back(W(b + r, 0));  // PMON, NON, VMIX
				w.push_back(W(b + 0x188, 0xFFFF));               // VMIXL: every voice to the dry mix
				w.push_back(W(b + 0x18A, 0x00FF));
				w.push_back(W(b + 0x190, 0xFFFF));               // VMIXR
				w.push_back(W(b + 0x192, 0x00FF));
				w.push_back(W(b + 0x198, 0x0FF0 | (core ? 0x000C : 0)));  // MMIX: voices; core 1 also takes core 0's output
				w.push_back(W(b + 0x1A4, 0xFFFF));
				w.push_back(W(b + 0x1A6, 0x00FF));
				w.push_back(W(0x760 + core * 0x28, 0x3FFF));      // MVOLL, MVOLR
				w.push_back(W(0x762 + core * 0x28, 0x3FFF));
				w.push_back(W(0x764 + core * 0x28, 0));           // EVOLL, EVOLR
				w.push_back(W(0x766 + core * 0x28, 0));
				for(int v = 0; v < 24; ++v) w.push_back(W(b + v * 0x10, 0)), w.push_back(W(b + v * 0x10 + 2, 0));
			}
		else
		{
			w.push_back(W(0x1AA, 0xC000));
			w.push_back(W(0x18C, 0xFFFF));
			w.push_back(W(0x18E, 0x00FF));
			for(int v = 0; v < 24; ++v) w.push_back(W(v * 0x10, 0)), w.push_back(W(v * 0x10 + 2, 0));
			w.push_back(W(0x184, 0));
			w.push_back(W(0x186, 0));
			for(uint32_t r = 0x190; r <= 0x19A; r += 2) w.push_back(W(r, 0));
		}
	}
	void Silence(Writes &w) override
	{
		off = (uint64_t(1) << used) - 1;
		on = 0;
		Tick(0, w);
	}
	std::vector<std::pair<uint32_t, std::string>> Samples() const override { return {{vab.addr.empty() ? 0 : vab.addr[0] / 8, vab.body}}; }

private:
	uint32_t Vp(int v) const { return ps2 ? (v / 24) * 0x400 + (v % 24) * 0x10 : v * 0x10; }
	uint32_t Va(int v) const { return (v / 24) * 0x400 + 0x1C0 + (v % 24) * 0xC; }
	void Keys(Writes &w, uint32_t reg, uint64_t mask) const
	{
		for(uint32_t core = 0; core < (ps2 ? 2u : 1u); ++core)
		{
			const uint32_t bits = static_cast<uint32_t>(mask >> (24 * core)) & 0xFFFFFF, b = core * 0x400;
			if(bits & 0xFFFF) w.push_back(W(b + reg, bits & 0xFFFF));
			if(bits >> 16) w.push_back(W(b + reg + 2, bits >> 16));
		}
	}
	Vab vab;
	bool ps2;
	struct State
	{
		int center = 60, shift = 0;
	};
	std::array<State, 48> state{};
	Writes pending;
	uint64_t on = 0, off = 0;
};

// ------------------------------------------------ Dreamcast AICA
class Aica : public Backend
{
public:
	static constexpr uint32_t Base = 0x20000;  // where the MPB goes in AICA RAM
	explicit Aica(const std::vector<Output> &bank) : mpb(bank[0].bytes) { }
	const char *Magic() const override { return "DCAICADUMPv1r1\0\0"; }
	int Voices() const override { return 64; }
	bool Tone(int p, int t, int &vol, int &pan) const override
	{
		const size_t at = Split(p, t);
		if(!at) return false;
		vol = 127;  // the split's level is its TL
		const int b = Le(mpb, at + 18, 1);
		const int side = b >= 32 ? b - 32 : -(b - 16);
		pan = std::clamp(64 + side * 64 / 15, 0, 127);
		return true;
	}
	void NoteOn(int v, int p, int t, int note, int vol, int panL, int panR, int bend) override
	{
		auto &s = ch[v];
		s.split = Split(p, t);
		const uint32_t tone = Le(mpb, s.split, 1) << 16 | Le(mpb, s.split + 2, 2);
		const uint32_t sa = Base + (tone & 0x7FFFFF);
		const int pcms = (Le(mpb, s.split, 1) & 0x80) ? 1 : (Le(mpb, s.split + 1, 1) & 1) ? 2 : 0;
		const bool loop = Le(mpb, s.split + 1, 1) & 2;
		s.ctrl = (loop ? 1u << 9 : 0) | uint32_t(pcms) << 7 | (sa >> 16 & 0x7F);
		s.base = Le(mpb, s.split + 38, 1);
		s.tl = Le(mpb, s.split + 21, 1);
		const uint32_t eg = Le(mpb, s.split + 8, 4);
		s.setup = {W(R(v, 0x04), sa), W(R(v, 0x08), Le(mpb, s.split + 4, 2)), W(R(v, 0x0C), Le(mpb, s.split + 6, 2)), W(R(v, 0x10), eg & 0xFFFF), W(R(v, 0x14), (eg >> 16) & 0x3FFF),
			W(R(v, 0x1C), 0), W(R(v, 0x20), 0)};
		if(s.playing) restart |= uint64_t(1) << v;
		on |= uint64_t(1) << v;
		off &= ~(uint64_t(1) << v);
		s.note = note, s.bend = bend;
		s.vol = vol, s.panL = panL, s.panR = panR;
		used = std::max(used, v + 1);
	}
	void Volume(int v, int vol, int panL, int panR) override
	{
		ch[v].vol = vol, ch[v].panL = panL, ch[v].panR = panR;
		if(!(on >> v & 1)) Level(v, pending);
	}
	void Pitch(int v, int note, int bend) override
	{
		ch[v].note = note, ch[v].bend = bend;
		if(!(on >> v & 1)) pending.push_back(PitchWrite(v));
	}
	void NoteOff(int v) override
	{
		if(ch[v].playing) off |= uint64_t(1) << v;
		on &= ~(uint64_t(1) << v);
	}
	void Tick(double, Writes &w) override
	{
		w.insert(w.end(), pending.begin(), pending.end());
		pending.clear();
		// Key-offs (and voices restarted), then the new voices: KYONB on each
		// channel, KYONEX once (the AICA ignores a key-on while a voice plays).
		const uint64_t stop = off | restart;
		if(stop)
		{
			for(int v = 0; v < 64; ++v)
				if(stop >> v & 1) w.push_back(W(R(v, 0), ch[v].ctrl)), ch[v].playing = false;
			w.push_back(W(R(0, 0), ch[0].ctrl | (ch[0].playing ? 0x4000 : 0) | 0x8000));
		}
		if(on)
		{
			for(int v = 0; v < 64; ++v)
				if(on >> v & 1)
				{
					w.insert(w.end(), ch[v].setup.begin(), ch[v].setup.end());
					w.push_back(PitchWrite(v));
					Level(v, w);
					w.push_back(W(R(v, 0), ch[v].ctrl | 0x4000));
					ch[v].playing = true;
				}
			w.push_back(W(R(0, 0), ch[0].ctrl | (ch[0].playing ? 0x4000 : 0) | 0x8000));
		}
		on = off = restart = 0;
	}
	void Prologue(Writes &w) override
	{
		for(int v = 0; v < 64; ++v) w.push_back(W(R(v, 0), 0)), w.push_back(W(R(v, 0x24), 0)), w.push_back(W(R(v, 0x28), 0xFF20));
		w.push_back(W(R(0, 0), 0x8000));
		w.push_back(W(0x2800, 0x000F));  // master volume 15
	}
	void Silence(Writes &w) override
	{
		for(int v = 0; v < used; ++v)
			if(ch[v].playing) off |= uint64_t(1) << v;
		on = 0;
		Tick(0, w);
	}
	std::vector<std::pair<uint32_t, std::string>> Samples() const override { return {{Base / 8, mpb}}; }

private:
	static uint32_t R(int v, uint32_t reg) { return uint32_t(v) * 0x80 + reg; }
	size_t Split(int p, int t) const
	{
		if(p < 0 || static_cast<uint32_t>(p) >= Le(mpb, 20, 4) || t < 0) return 0;
		const uint32_t layer = Le(mpb, Le(mpb, Le(mpb, 16, 4) + 4 * p, 4), 4);
		if(!layer || static_cast<uint32_t>(t) >= Le(mpb, layer, 4)) return 0;
		return Le(mpb, layer + 4, 4) + 48 * size_t(t);
	}
	// OCT/FNS: the split's base note plays at 44.1 kHz (OCT 0, FNS 0).
	uint32_t PitchWrite(int v) const
	{
		const double r = std::pow(2.0, (ch[v].note - ch[v].base) / 12.0 + ch[v].bend / 1200.0);
		int oct = static_cast<int>(std::floor(std::log2(r)));
		int fns = static_cast<int>(std::lround((r / std::ldexp(1.0, oct) - 1) * 1024));
		if(fns >= 1024) fns -= 1024, ++oct;
		if(oct < -8) oct = -8, fns = 0;
		if(oct > 7) oct = 7, fns = 1023;
		return W(R(v, 0x18), static_cast<uint32_t>(oct & 0xF) << 11 | static_cast<uint32_t>(fns));
	}
	// TL from the gain (0.375 dB steps) and the split's own; DIPAN attenuates
	// the far side 3 dB a step.
	void Level(int v, Writes &w) const
	{
		const auto &s = ch[v];
		const double l = Gain(s.vol, s.panL), r = Gain(s.vol, s.panR), top = std::max(l, r);
		int tl = 255, pan = 0;
		if(top > 0)
		{
			tl = std::clamp(s.tl + static_cast<int>(std::lround(-20 * std::log10(top) / 0.375)), 0, 255);
			const double low = std::min(l, r);
			const int steps = low <= 0 ? 15 : std::min(15, static_cast<int>(std::lround(20 * std::log10(top / low) / 3)));
			pan = steps == 0 ? 0 : l > r ? 16 + steps : steps;
		}
		w.push_back(W(R(v, 0x24), 0xF00 | static_cast<uint32_t>(pan)));
		w.push_back(W(R(v, 0x28), static_cast<uint32_t>(tl) << 8 | 0x20));
	}
	std::string mpb;
	struct Channel
	{
		size_t split = 0;
		uint32_t ctrl = 0;
		int base = 60, tl = 0, note = 60, bend = 0, vol = 0, panL = 0, panR = 0;
		bool playing = false;
		Writes setup;
	};
	std::array<Channel, 64> ch{};
	Writes pending;
	uint64_t on = 0, off = 0, restart = 0;
};

// ------------------------------------------------ Nintendo DS
class Nds : public Backend
{
public:
	static constexpr double EnvTick = 64.0 * 2728.0 / 33513982.0;  // Nitro's envelope tick
	Nds(const std::vector<Output> &bank) : sbnk(bank[0].bytes), swar(bank[1].bytes)
	{
		// The SWAVs' sample data, each in the sample area from a word boundary.
		for(uint32_t i = 0; i < Le(swar, 56, 4); ++i)
		{
			const uint32_t at = Le(swar, 60 + 4 * i, 4), next = i + 1 < Le(swar, 56, 4) ? Le(swar, 64 + 4 * i, 4) : static_cast<uint32_t>(swar.size());
			Wave w;
			w.format = Le(swar, at, 1);
			w.loop = Le(swar, at + 1, 1);
			w.timer = Le(swar, at + 4, 2);
			w.loopStart = Le(swar, at + 6, 2);
			w.length = Le(swar, at + 8, 4);
			w.offset = static_cast<uint32_t>(area.size());
			area += swar.substr(at + 12, next > at + 12 ? next - at - 12 : 0);
			while(area.size() % 32) area.push_back('\0');
			waves.push_back(w);
		}
	}
	const char *Magic() const override { return "NDSSNDDUMPv1r1\0\0"; }
	int Voices() const override { return 16; }
	bool Tone(int p, int t, int &vol, int &pan) const override
	{
		const size_t at = Region(p, t);
		if(!at || Le(sbnk, at, 2) >= waves.size()) return false;
		vol = 127;
		pan = Le(sbnk, at + 9, 1);
		return true;
	}
	void NoteOn(int v, int p, int t, int note, int vol, int panL, int panR, int bend) override
	{
		auto &c = ch[v];
		const size_t at = Region(p, t);
		c.wave = &waves[Le(sbnk, at, 2)];
		c.base = Le(sbnk, at + 4, 1);
		c.attack = Attack(Le(sbnk, at + 5, 1));
		c.decay = Fall(Le(sbnk, at + 6, 1));
		c.sustain = Sustain(Le(sbnk, at + 7, 1)) << 7;
		c.release = Fall(Le(sbnk, at + 8, 1));
		c.ampl = -92544;
		c.phase = c.attack == 0 ? 1 : 0;
		if(c.phase == 1) c.ampl = 0;
		c.note = note, c.bend = bend, c.vol = vol, c.panL = panL, c.panR = panR;
		c.start = true;
		c.lastLo = c.lastHi = 0xFFFFFFFF;
		used = std::max(used, v + 1);
	}
	void Volume(int v, int vol, int panL, int panR) override { ch[v].vol = vol, ch[v].panL = panL, ch[v].panR = panR; }
	void Pitch(int v, int note, int bend) override
	{
		ch[v].note = note, ch[v].bend = bend;
		if(ch[v].phase < 4 && !ch[v].start) pending.push_back(W(R(v, 0x8), Timer(ch[v])));
	}
	void NoteOff(int v) override
	{
		if(ch[v].phase < 3) ch[v].phase = 3;
	}
	void Tick(double seconds, Writes &w) override
	{
		w.insert(w.end(), pending.begin(), pending.end());
		pending.clear();
		const long due = static_cast<long>(seconds / EnvTick);
		const long steps = std::max(0L, due - envTicks);
		envTicks = std::max(envTicks, due);
		for(int v = 0; v < 16; ++v)
		{
			auto &c = ch[v];
			if(c.phase >= 4) continue;
			if(c.start)
			{
				const auto &wv = *c.wave;
				if(c.running) w.push_back(W(R(v, 0x2), 0));  // stop it first: the start bit starts on 0 to 1
				w.push_back(W(R(v, 0x4), wv.offset & 0xFFFF));
				w.push_back(W(R(v, 0x6), wv.offset >> 16));
				w.push_back(W(R(v, 0x8), Timer(c)));
				w.push_back(W(R(v, 0xA), wv.loopStart));
				w.push_back(W(R(v, 0xC), wv.length & 0xFFFF));
				w.push_back(W(R(v, 0xE), wv.length >> 16));
				c.start = false;
				c.running = true;
			} else
				for(long i = 0; i < steps && c.phase < 4; ++i) Step(c);
			const auto [lo, hi] = Control(c);
			if(c.phase >= 4)
			{
				w.push_back(W(R(v, 0x2), 0));
				c.running = false;
				continue;
			}
			if(lo != c.lastLo) w.push_back(W(R(v, 0x0), lo)), c.lastLo = lo;
			if(hi != c.lastHi) w.push_back(W(R(v, 0x2), hi)), c.lastHi = hi;
		}
	}
	void Prologue(Writes &w) override
	{
		for(int v = 0; v < 16; ++v) w.push_back(W(R(v, 0x2), 0)), w.push_back(W(R(v, 0x0), 0));
		w.push_back(W(0x100, 0x807F));  // SOUNDCNT: on, master volume 127
		w.push_back(W(0x104, 0x0200));  // SOUNDBIAS
	}
	void Silence(Writes &w) override
	{
		for(int v = 0; v < 16; ++v)
			if(ch[v].phase < 4) ch[v].phase = 4, w.push_back(W(R(v, 0x2), 0)), ch[v].running = false;
	}
	bool Sounding() const override
	{
		return std::any_of(ch.begin(), ch.end(), [](const Channel &c) { return c.phase < 4; });
	}
	std::vector<std::pair<uint32_t, std::string>> Samples() const override { return {{0, area}}; }

private:
	struct Wave
	{
		int format = 0, loop = 0;
		uint32_t timer = 0, loopStart = 0, length = 0, offset = 0;
	};
	struct Channel
	{
		const Wave *wave = nullptr;
		int base = 60, attack = 0, decay = 0, sustain = 0, release = 0, ampl = -92544, phase = 4;  // attack, decay, sustain, release, off
		int note = 60, bend = 0, vol = 0, panL = 0, panR = 0;
		bool start = false, running = false;
		uint32_t lastLo = 0xFFFFFFFF, lastHi = 0xFFFFFFFF;
	};
	static uint32_t R(int v, uint32_t reg) { return uint32_t(v) * 0x10 + reg; }
	size_t Region(int p, int t) const
	{
		if(p < 0 || static_cast<uint32_t>(p) >= Le(sbnk, 56, 4) || t < 0) return 0;
		const int type = Le(sbnk, 60 + 4 * size_t(p), 1);
		const uint32_t at = Le(sbnk, 61 + 4 * size_t(p), 2);
		if(type == 0) return 0;
		if(type == 16) return t <= static_cast<int>(Le(sbnk, at + 1, 1) - Le(sbnk, at, 1)) ? at + 2 + 12 * size_t(t) + 2 : 0;
		if(type == 17) return t < 8 ? at + 8 + 12 * size_t(t) + 2 : 0;
		return t == 0 ? at : 0;
	}
	// Nitro's envelope (as the SDAT output's ZoneAdsr models it).
	static int Attack(int a)
	{
		static const int lut[] = {0x00, 0x01, 0x05, 0x0E, 0x1A, 0x26, 0x33, 0x3F, 0x49, 0x54, 0x5C, 0x64, 0x6D, 0x74, 0x7B, 0x7F, 0x84, 0x89, 0x8F};
		return a >= 0x6D ? lut[0x7F - a] : 0xFF - a;
	}
	static int Fall(int f) { return f == 0x7F ? 0xFFFF : f == 0x7E ? 0x3C00 : f < 0x32 ? (f << 1) + 1 : 0x1E00 / (0x7E - f); }
	static int Sustain(int s)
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
		return std::max<int>(-723, lut[s & 0x7F]);
	}
	static void Step(Channel &c)
	{
		switch(c.phase)
		{
		case 0:
		{
			const int old = c.ampl >> 7;
			do
				c.ampl = (c.ampl * c.attack) / 256;
			while((c.ampl >> 7) == old && c.ampl);
			if(c.ampl >= 0) c.ampl = 0, c.phase = 1;
			break;
		}
		case 1:
			c.ampl -= c.decay;
			if(c.ampl <= c.sustain) c.ampl = c.sustain, c.phase = 2;
			break;
		case 3:
			c.ampl -= c.release;
			if(c.ampl <= -92544) c.phase = 4;
			break;
		default: break;
		}
	}
	static uint32_t Timer(const Channel &c)
	{
		const double t = c.wave->timer * std::pow(2.0, -((c.note - c.base) / 12.0 + c.bend / 1200.0));
		return 0x10000 - static_cast<uint32_t>(std::clamp<long>(std::lround(t), 16, 0xFFFF));
	}
	// SOUNDxCNT halves: volume and divider from the gain and envelope, pan from
	// the two sides (the DS crossfades linearly), repeat, format, start.
	static std::pair<uint32_t, uint32_t> Control(const Channel &c)
	{
		const double env = std::pow(10.0, c.ampl / 128.0 / 200.0);
		const double l = Gain(c.vol, c.panL) * env, r = Gain(c.vol, c.panR) * env;
		const double a = std::min(1.0, l + r);
		const int pan = l + r > 0 ? std::clamp(static_cast<int>(std::lround(128 * r / (l + r))), 0, 127) : 64;
		int div = 0;
		static const double scale[4] = {1, 2, 4, 16};
		while(div < 3 && a * scale[div] * 128 < 64) ++div;
		const int vol = std::clamp(static_cast<int>(std::lround(a * scale[div] * 127)), 0, 127);
		const uint32_t hi = static_cast<uint32_t>(pan) | (c.wave->loop ? 1u : 2u) << 11 | static_cast<uint32_t>(c.wave->format) << 13 | 0x8000;
		return {static_cast<uint32_t>(vol) | static_cast<uint32_t>(div) << 8, hi};
	}
	std::string sbnk, swar, area;
	std::vector<Wave> waves;
	std::array<Channel, 16> ch{};
	Writes pending;
	long envTicks = 0;
};

// ------------------------------------------------ N64 and GBA: virtual voices
class Virtual : public Backend
{
public:
	struct Wave
	{
		uint32_t offset = 0, points = 0, loopStart = 0, loopEnd = 0, format = 0, book = 0;
	};
	struct Sound
	{
		int wave = -1, key = 60, pan = 64, vol = 127;
		double rateAtKey = 0;  // Hz at `key`
		bool fixedPitch = false;
		// N64: ramp times (s) and levels (0-1); GBA: MP2k's a/d/s/r bytes.
		double attackTime = 0, decayTime = 0, releaseTime = 0, attackLevel = 1, decayLevel = 1;
		int a = 255, d = 0, s = 255, r = 0;
	};
	Virtual(bool gba, const std::vector<Output> &bank, unsigned outputRate) : gba(gba)
	{
		if(gba)
			ReadM4b(bank[0].bytes);
		else
			ReadCtl(bank[0].bytes, bank[1].bytes, outputRate);
	}
	const char *Magic() const override { return gba ? "GBASNDDUMPv1r1\0\0" : "N64AUDDUMPv1r1\0\0"; }
	int Voices() const override { return gba ? 12 : 24; }
	bool Tone(int p, int t, int &vol, int &pan) const override
	{
		const auto it = sounds.find({p, t});
		if(it == sounds.end() || it->second.wave < 0) return false;
		vol = it->second.vol;
		pan = it->second.pan;
		return true;
	}
	void NoteOn(int v, int p, int t, int note, int vol, int panL, int panR, int bend) override
	{
		auto &c = ch[v];
		c.sound = &sounds.at({p, t});
		c.note = note, c.bend = bend, c.vol = vol, c.panL = panL, c.panR = panR;
		c.start = true;
		c.phase = 0;
		c.env = 0;
		used = std::max(used, v + 1);
	}
	void Volume(int v, int vol, int panL, int panR) override
	{
		auto &c = ch[v];
		c.vol = vol, c.panL = panL, c.panR = panR;
		c.changed = true;
	}
	void Pitch(int v, int note, int bend) override
	{
		ch[v].note = note, ch[v].bend = bend;
		if(ch[v].phase < 4 && !ch[v].start) RateWrites(v, pending);
	}
	void NoteOff(int v) override
	{
		if(ch[v].phase < 3) ch[v].phase = 3, ch[v].phaseStart = -1, ch[v].changed = true;
	}
	void Tick(double seconds, Writes &w) override
	{
		w.insert(w.end(), pending.begin(), pending.end());
		pending.clear();
		for(int v = 0; v < Voices(); ++v)
		{
			auto &c = ch[v];
			if(c.phase >= 4) continue;
			if(c.start)
			{
				w.push_back(W(R(v, 0x0A), 0));
				w.push_back(W(R(v, 0x06), 0));
				w.push_back(W(R(v, 0x08), 0));
				w.push_back(W(R(v, 0x00), static_cast<uint32_t>(c.sound->wave)));
				RateWrites(v, w);
				w.push_back(W(R(v, 0x0C), 1));
				c.start = false;
				c.phaseStart = seconds;
				c.changed = true;
				if(gba) c.env = 0, c.frame = static_cast<long>(seconds * FrameRate);
			}
			if(gba)
				Frames(c, seconds);
			else
				Ramps(c, seconds);
			if(c.phase >= 4)
			{
				w.push_back(W(R(v, 0x0C), 0));
				continue;
			}
			if(!c.changed) continue;
			c.changed = false;
			// N64: ramp to the phase's level over what is left of it; GBA: steps a frame.
			double target = c.env / 255.0, ramp = 0;
			if(!gba)
			{
				const auto &s = *c.sound;
				const double end = c.phaseStart + (c.phase == 0 ? s.attackTime : c.phase == 1 ? s.decayTime : c.phase == 3 ? s.releaseTime : 0);
				target = c.phase == 0 ? s.attackLevel : c.phase == 3 ? 0 : s.decayLevel;
				ramp = std::max(0.0, end - seconds);
			}
			w.push_back(W(R(v, 0x0A), static_cast<uint32_t>(std::min(65535.0, std::round(ramp * 4000)))));
			w.push_back(W(R(v, 0x06), static_cast<uint32_t>(std::lround(std::min(1.0, Gain(c.vol, c.panL) * target) * 0x7FFF))));
			w.push_back(W(R(v, 0x08), static_cast<uint32_t>(std::lround(std::min(1.0, Gain(c.vol, c.panR) * target) * 0x7FFF))));
		}
	}
	void Prologue(Writes &w) override
	{
		for(int v = 0; v < Voices(); ++v) w.push_back(W(R(v, 0x0C), 0));
	}
	void Silence(Writes &w) override
	{
		for(int v = 0; v < Voices(); ++v)
			if(ch[v].phase < 4) ch[v].phase = 4, w.push_back(W(R(v, 0x0C), 0));
	}
	bool Sounding() const override
	{
		return std::any_of(ch.begin(), ch.end(), [](const Channel &c) { return c.phase < 4; });
	}
	std::vector<std::pair<uint32_t, std::string>> Samples() const override { return {{0, area}}; }
	std::vector<std::pair<int, Writes>> Packets() const override
	{
		Writes table{static_cast<uint32_t>(waves.size())};
		for(const auto &wv : waves) table.insert(table.end(), {wv.offset, wv.points, wv.loopStart, wv.loopEnd, wv.format, wv.book});
		return {{0x22, table}};
	}

private:
	static constexpr double FrameRate = 59.7275;
	struct Channel
	{
		const Sound *sound = nullptr;
		int note = 60, bend = 0, vol = 0, panL = 0, panR = 0, phase = 4;  // attack, decay, sustain, release, off
		bool start = false, changed = false;
		double phaseStart = 0, env = 0;
		long frame = 0;
	};
	static uint32_t R(int v, uint32_t reg) { return 0x8000 + uint32_t(v) * 0x20 + reg; }
	void RateWrites(int v, Writes &w) const
	{
		const auto &c = ch[v];
		const auto &s = *c.sound;
		const double hz = s.rateAtKey * std::pow(2.0, ((s.fixedPitch ? s.key : c.note) - s.key) / 12.0 + c.bend / 1200.0);
		const uint32_t rate = static_cast<uint32_t>(std::clamp(std::llround(hz * 256), 1LL, 0xFFFFFFFFLL));
		w.push_back(W(R(v, 0x02), rate & 0xFFFF));
		w.push_back(W(R(v, 0x04), rate >> 16));
	}
	// N64: attack, decay, sustain, release as linear ramps (libaudio's ALEnvelope).
	void Ramps(Channel &c, double t) const
	{
		const auto &s = *c.sound;
		if(c.phaseStart < 0) c.phaseStart = t;
		for(;;)
		{
			const double length = c.phase == 0 ? s.attackTime : c.phase == 1 ? s.decayTime : c.phase == 3 ? s.releaseTime : 1e300;
			if(c.phase == 2 || t < c.phaseStart + length) break;
			c.phaseStart += length;
			c.phase = c.phase == 3 ? 4 : c.phase + 1;
			c.changed = true;
			if(c.phase == 4) break;
		}
	}
	// GBA: MP2k's envelope a frame.
	void Frames(Channel &c, double t) const
	{
		const auto &s = *c.sound;
		const long frame = static_cast<long>(t * FrameRate);
		for(; c.frame < frame && c.phase < 4; ++c.frame)
		{
			const double before = c.env;
			if(c.phase == 0)
			{
				c.env = std::min(255.0, c.env + s.a);
				if(c.env >= 255) c.phase = 1;
			} else if(c.phase == 1)
			{
				c.env = c.env * s.d / 256;
				if(c.env <= s.s) c.env = s.s, c.phase = 2;
			} else if(c.phase == 3)
			{
				c.env = c.env * s.r / 256;
				if(c.env < 1) c.phase = 4;
			}
			c.changed = c.changed || before != c.env;
		}
		if(c.phase == 3 && c.phaseStart < 0) c.phaseStart = t;
	}
	void ReadCtl(const std::string &ctl, const std::string &tbl, unsigned outputRate)
	{
		area = tbl;
		const uint32_t bank = Be(ctl, 4, 4);
		const double sampleRate = Be(ctl, bank + 4, 4);
		(void)outputRate;  // the player scales by sampleRate / its rate
		std::map<uint32_t, int> waveOf;
		for(uint32_t p = 0; p < Be(ctl, bank, 2); ++p)
		{
			const uint32_t ins = Be(ctl, bank + 12 + 4 * p, 4);
			if(!ins) continue;
			for(uint32_t i = 0; i < Be(ctl, ins + 14, 2); ++i)
			{
				const uint32_t snd = Be(ctl, ins + 16 + 4 * i, 4), env = Be(ctl, snd, 4), map = Be(ctl, snd + 4, 4), wt = Be(ctl, snd + 8, 4);
				Sound s;
				s.key = 60;
				s.rateAtKey = sampleRate * std::pow(2.0, (60 - static_cast<int>(Be(ctl, map + 4, 1))) / 12.0 + static_cast<int8_t>(Be(ctl, map + 5, 1)) / 1200.0);
				s.pan = Be(ctl, snd + 12, 1);
				s.vol = static_cast<int>(Be(ctl, snd + 13, 1) * Be(ctl, ins, 1) / 127);
				s.attackTime = Be(ctl, env, 4) / 1e6;
				s.decayTime = Be(ctl, env + 4, 4) / 1e6;
				s.releaseTime = Be(ctl, env + 8, 4) / 1e6;
				s.attackLevel = Be(ctl, env + 12, 1) / 127.0;
				s.decayLevel = Be(ctl, env + 13, 1) / 127.0;
				auto [it, added] = waveOf.try_emplace(wt, static_cast<int>(waves.size()));
				if(added)
				{
					Wave wv;
					const bool adpcm = Be(ctl, wt + 8, 1) == 0;
					const uint32_t len = Be(ctl, wt + 4, 4), loop = Be(ctl, wt + 12, 4);
					wv.offset = Be(ctl, wt, 4);
					wv.points = adpcm ? len / 9 * 16 : len / 2;
					wv.format = adpcm ? 0 : 2;
					if(loop) wv.loopStart = Be(ctl, loop, 4), wv.loopEnd = Be(ctl, loop + 4, 4);
					if(adpcm)
					{
						// The book and loop state, after the wave table (8-byte aligned).
						while(area.size() % 8) area.push_back('\0');
						wv.book = static_cast<uint32_t>(area.size());
						const uint32_t book = Be(ctl, wt + 16, 4), order = Be(ctl, book, 4), predictors = Be(ctl, book + 4, 4);
						area.push_back(static_cast<char>(order >> 8)), area.push_back(static_cast<char>(order));
						area.push_back(static_cast<char>(predictors >> 8)), area.push_back(static_cast<char>(predictors));
						area += ctl.substr(book + 8, 2 * size_t(order) * predictors * 8);
						area += loop ? ctl.substr(loop + 12, 32) : std::string(32, '\0');
					}
					waves.push_back(wv);
				}
				s.wave = it->second;
				sounds[{static_cast<int>(p), static_cast<int>(i)}] = s;
			}
		}
	}
	void ReadM4b(const std::string &m4b)
	{
		area = m4b;
		std::map<uint32_t, int> waveOf;
		auto sound = [&](size_t td, bool rhythm) {
			Sound s;
			const uint32_t wave = Le(m4b, td + 4, 4);
			if((Le(m4b, td, 1) & 0x07) != 0 || !wave) return s;  // DirectSound only
			auto [it, added] = waveOf.try_emplace(wave, static_cast<int>(waves.size()));
			if(added)
			{
				Wave wv;
				wv.offset = wave + 16;
				wv.points = Le(m4b, wave + 12, 4);
				wv.loopStart = Le(m4b, wave + 8, 4);
				wv.loopEnd = (Le(m4b, wave, 4) & 0x40000000) ? wv.points : 0;
				wv.format = 1;
				waves.push_back(wv);
			}
			s.wave = it->second;
			s.key = rhythm ? static_cast<int>(Le(m4b, td + 1, 1)) : 60;
			s.fixedPitch = rhythm;
			s.rateAtKey = Le(m4b, wave + 4, 4) / 1024.0 * (rhythm ? std::pow(2.0, (s.key - 60) / 12.0) : 1.0);
			const int pan = Le(m4b, td + 3, 1);
			s.pan = pan & 0x80 ? std::clamp((pan & 0x7F), 0, 127) : 64;
			s.vol = 127;
			s.a = Le(m4b, td + 8, 1), s.d = Le(m4b, td + 9, 1), s.s = Le(m4b, td + 10, 1), s.r = Le(m4b, td + 11, 1);
			return s;
		};
		for(int p = 0; p < 128; ++p)
		{
			const size_t at = 16 + 12 * size_t(p);
			const int type = Le(m4b, at, 1);
			if(type == 0x40)
			{
				const uint32_t sub = Le(m4b, at + 4, 4), keys = Le(m4b, at + 8, 4);
				int count = 0;
				for(int k = 0; k < 128; ++k) count = std::max(count, static_cast<int>(Le(m4b, keys + k, 1)) + 1);
				for(int i = 0; i < count; ++i) sounds[{p, i}] = sound(sub + 12 * size_t(i), false);
			} else if(type == 0x80)
			{
				const uint32_t sub = Le(m4b, at + 4, 4);
				for(int k = 0; k < 128; ++k) sounds[{p, k}] = sound(sub + 12 * size_t(k), true);
			} else
				sounds[{p, 0}] = sound(at, false);
		}
	}
	bool gba;
	std::string area;
	std::vector<Wave> waves;
	std::map<std::pair<int, int>, Sound> sounds;
	std::array<Channel, 24> ch{};
	Writes pending;
};

// ------------------------------------------------ the PSM player (psmplayer's rules)
class Player
{
public:
	explicit Player(Backend &be) : be(be), voices(static_cast<size_t>(be.Voices())) { }
	void Event(uint8_t type, int c, uint32_t data)
	{
		auto &chn = ch[c & 15];
		switch(type)
		{
		case 0x00:
		{
			const int note = data & 0xFF, velocity = data >> 8 & 0xFF, program = data >> 16 & 0xFF, tone = data >> 24 & 0xFF;
			int tv = 0, tp = 64;
			if(!be.Tone(program, tone, tv, tp)) break;
			const int v = Allocate();
			voices[v] = {true, false, c & 15, note, velocity, program, tone, tick};
			int vol, l, r;
			Gain(voices[v], vol, l, r);
			be.NoteOn(v, program, tone, note, vol, l, r, Bend(chn));
			break;
		}
		case 0x01:
			for(size_t v = 0; v < voices.size(); ++v)
				if(voices[v].active && voices[v].channel == (c & 15) && voices[v].note == static_cast<int>(data & 0xFF))
				{
					if(chn.sustain >= 64)
						voices[v].held = true;
					else
						voices[v].active = false, be.NoteOff(static_cast<int>(v));
				}
			break;
		case 0x02:
			chn.bend = static_cast<int16_t>(data & 0xFFFF);
			for(size_t v = 0; v < voices.size(); ++v)
				if(voices[v].active && voices[v].channel == (c & 15)) be.Pitch(static_cast<int>(v), voices[v].note, Bend(chn));
			break;
		case 0x03: chn.volume = data & 0x7F, Volumes(c & 15); break;
		case 0x04: chn.pan = data & 0x7F, Volumes(c & 15); break;
		case 0x05: chn.expression = data & 0x7F, Volumes(c & 15); break;
		case 0x06:
			chn.sustain = data & 0x7F;
			if(chn.sustain < 64)
				for(size_t v = 0; v < voices.size(); ++v)
					if(voices[v].active && voices[v].held && voices[v].channel == (c & 15)) voices[v].active = voices[v].held = false, be.NoteOff(static_cast<int>(v));
			break;
		default: break;
		}
	}
	void Advance() { ++tick; }
	void Release()
	{
		for(size_t v = 0; v < voices.size(); ++v)
			if(voices[v].active) voices[v].active = voices[v].held = false, be.NoteOff(static_cast<int>(v));
	}

private:
	struct Voice
	{
		bool active = false, held = false;
		int channel = 0, note = 0, velocity = 0, program = 0, tone = 0;
		uint32_t start = 0;
	};
	struct Channel
	{
		int volume = 100, pan = 64, expression = 127, sustain = 0, bend = 0;
	};
	int Allocate() const
	{
		for(size_t v = 0; v < voices.size(); ++v)
			if(!voices[v].active) return static_cast<int>(v);
		int best = 0, bestScore = -1;
		for(size_t v = 0; v < voices.size(); ++v)
		{
			const int score = (voices[v].held ? 10000 : 0) + (127 - voices[v].velocity) * 10 + static_cast<int>(tick - voices[v].start);
			if(score > bestScore) bestScore = score, best = static_cast<int>(v);
		}
		return best;
	}
	static int Bend(const Channel &c) { return static_cast<int16_t>(c.bend * 200 / 8192); }
	void Gain(const Voice &v, int &vol, int &l, int &r) const
	{
		int tv = 0, tp = 64;
		be.Tone(v.program, v.tone, tv, tp);
		const auto &c = ch[v.channel];
		const int vel = (v.velocity * v.velocity + 63) / 127;
		vol = vel * c.volume * c.expression * tv / (127 * 127 * 127);
		const int pan = std::clamp(64 + (c.pan - 64) + (tp - 64), 0, 127);
		l = std::min(127, pan <= 64 ? 127 : (127 - pan) * 2);
		r = std::min(127, pan >= 64 ? 127 : pan * 2);
	}
	void Volumes(int c)
	{
		for(size_t v = 0; v < voices.size(); ++v)
			if(voices[v].active && voices[v].channel == c)
			{
				int vol, l, r;
				Gain(voices[v], vol, l, r);
				be.Volume(static_cast<int>(v), vol, l, r);
			}
	}
	Backend &be;
	std::vector<Voice> voices;
	std::array<Channel, 16> ch{};
	uint32_t tick = 0;
};

void Packet(std::string &out, int type, const Writes &payload)
{
	PutLe(out, static_cast<uint32_t>(payload.size()) | static_cast<uint32_t>(type) << 24, 4);
	for(uint32_t w : payload) PutLe(out, w, 4);
}
void StringPacket(std::string &out, int type, std::string text)
{
	text.push_back('\0');
	while(text.size() % 4) text.push_back('\0');
	Writes words;
	for(size_t i = 0; i < text.size(); i += 4) words.push_back(Le(text, i, 4));
	Packet(out, type, words);
}
}  // namespace

std::vector<Output> WriteSpd(const std::string &midi, const std::string &bank, const std::filesystem::path &output, const SeqOptions &options)
{
	if(!(options.tickRate >= 1 && options.tickRate <= 15734)) throw std::invalid_argument("--tick-rate must be between 1 and 15734 Hz for .spd output.");
	auto set = BuildPsmSet(midi, bank, output, options);
	const auto &c = options.console;
	std::unique_ptr<Backend> be;
	if(c == "ps1" || c == "ps2")
	{
		// A PS2 song whose samples fit the PS1's SPU RAM is a PS1 dump, which
		// both consoles play.
		size_t body = 0;
		for(size_t i = 1; i < set.bank.size(); ++i) body += set.bank[i].bytes.size();
		if(set.bank.size() == 1) body = set.bank[0].bytes.size();
		be = std::make_unique<Spu>(set.bank, c == "ps2" && body > 512 * 1024 - 0x1010);
	} else if(c == "dc")
		be = std::make_unique<Aica>(set.bank);
	else if(c == "ds")
		be = std::make_unique<Nds>(set.bank);
	else
		be = std::make_unique<Virtual>(c == "gba", set.bank, options.outputRate);

	// Play the PSM: its events at their times, the dump's ticks between them.
	const std::string &psm = set.psm;
	const double dumpRate = options.tickRate;
	const uint32_t rateFp = static_cast<uint32_t>(std::lround(dumpRate * 65536));
	Player player(*be);
	struct Group
	{
		uint32_t tick;
		Writes writes;
		bool loop;
	};
	std::vector<Group> groups;
	Writes prologue;
	be->Prologue(prologue);
	double psmRate = Le(psm, 8, 4) / 65536.0, eventTime = 0;
	const uint32_t count = Le(psm, 12, 4);
	uint32_t i = 0, tick = 0, endTick = 0;
	bool ended = false;
	// After the end of a song that does not loop, its notes release for up
	// to 2 s (software envelopes until they are silent), at most 30 s.
	const uint32_t tail = static_cast<uint32_t>(2 * dumpRate), longest = static_cast<uint32_t>(30 * dumpRate);
	double playerTime = 0;  // the PSM player's own ticks, for its voice ages
	for(;;)
	{
		const double tickEnd = (tick + 1) / dumpRate;
		Group g{tick, {}, false};
		while(!ended && i < count)
		{
			const size_t at = 16 + 8 * size_t(i);
			const double t = eventTime + Le(psm, at, 2) / psmRate;
			if(t >= tickEnd) break;
			eventTime = t;
			while(playerTime + 1 / psmRate <= t) playerTime += 1 / psmRate, player.Advance();
			const uint8_t type = static_cast<uint8_t>(Le(psm, at + 2, 1)), channel = static_cast<uint8_t>(Le(psm, at + 3, 1));
			const uint32_t data = Le(psm, at + 4, 4);
			++i;
			if(type == 0x0A)
				psmRate = std::max(1u, data) / 65536.0;
			else if(type == 0xFF)
				eventTime += data / psmRate;
			else if(type == 0x0B)
				g.loop = true;
			else if(type == 0x0C)
				ended = true;
			else
				player.Event(type, channel, data);
		}
		if(i >= count) ended = true;
		if(ended && !endTick)
		{
			endTick = tick + 1;
			player.Release();
		}
		be->Tick(tickEnd, g.writes);
		if(!g.writes.empty() || g.loop) groups.push_back(std::move(g));
		++tick;
		if(ended && (set.loops || (tick >= endTick + tail && !be->Sounding()) || tick >= endTick + longest)) break;
	}	Writes silence;
	be->Silence(silence);

	std::string out(be->Magic(), 16);
	StringPacket(out, 0x40, output.stem().string());
	StringPacket(out, 0x43, "openmpt-conv: " + c + " PSM player simulation");
	Packet(out, 0x30, {rateFp});
	Packet(out, 0x45, {static_cast<uint32_t>(std::max(1, be->used))});
	for(const auto &[address, data] : be->Samples())
	{
		Writes words{address};
		std::string padded = data;
		while(padded.size() % 64) padded.push_back('\0');
		for(size_t k = 0; k < padded.size(); k += 4) words.push_back(Le(padded, k, 4));
		Packet(out, 0x21, words);
	}
	for(const auto &[type, payload] : be->Packets()) Packet(out, type, payload);
	const bool loop = set.loops;
	Packet(out, 0x10, {loop ? 1u : 0u, 0u, 0u});
	Packet(out, 0x11, {static_cast<uint32_t>(out.size() + 8)});
	Packet(out, 0x00, prologue);
	Packet(out, 0x04, {});
	if(!groups.empty() && groups.front().tick > 0) Packet(out, 0x01, {groups.front().tick});
	for(size_t g = 0; g < groups.size(); ++g)
	{
		if(groups[g].loop && loop) Packet(out, 0x03, {});
		Writes words = groups[g].writes;
		uint32_t wait = (g + 1 < groups.size() ? groups[g + 1].tick : tick) - groups[g].tick;
		while(wait)
		{
			const uint32_t n = std::min<uint32_t>(wait, 0xFFFF);
			words.push_back(W(0xEFFF, n));
			wait -= n;
		}
		Packet(out, 0x00, words);
	}
	if(!loop) Packet(out, 0x00, silence);
	Packet(out, 0x02, {});
	std::cerr << "SPD: " << be->Magic() << ", " << be->used << " voices, " << tick << " ticks at " << dumpRate << " Hz, " << out.size() << " bytes.\n";
	return {{output, out}};
}
}  // namespace conv
