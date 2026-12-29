// SPC input. blargg's SPC-700 and S-DSP emulation from game-music-emu
// (LGPL-2.1) plays the APU snapshot; every DSP register write is recorded
// with its time, and BRR samples are cut from audio RAM when a voice keys on.
// The writes are then decoded like a VGM chip into a Furnace song on its SNES
// chip: one instrument per sample and key-on envelope, the DSP's ADSR and gain
// changes, volumes, echo, noise and pitch modulation as effects.
#include "timeline.h"
#include "vgm_chip.h"

#include "Snes_Spc.h"
#include "voice_log.h"

#include <array>
#include <cstring>
#include <iostream>
#include <map>
#include <stdexcept>

namespace conv
{
namespace spc
{
using namespace vgm;

constexpr double clockRate = 1024000, sampleRate = 32000;

// One BRR sample: whole 9-byte blocks, ending with the block that has the end
// flag. A loop that jumps outside them is appended, so loopBlock always
// points into the data.
struct Brr
{
	std::string data;
	int loopBlock = -1;
};

struct Write
{
	double time;
	uint8_t addr, data;
	int kon;  // index into Recorder::konSamples for KON writes, else -1
};

struct Recorder
{
	Snes_Spc &spc;
	double base = 0;  // seconds at the start of the current play() call
	uint8_t regs[128]{};
	std::vector<Write> writes;
	std::vector<std::array<int, 8>> konSamples;  // sample per voice keyed on, or -1
	std::vector<Brr> samples;
	std::map<std::string, int> sampleIndex;
	explicit Recorder(Snes_Spc &spc) : spc(spc) {}

	// BRR blocks from start up to the end flag, and the loop the end block
	// jumps to.
	Brr Parse(uint16_t start, uint16_t loop) const
	{
		const uint8_t *ram = spc.smp_ram();
		Brr b;
		auto read = [&](uint16_t at, std::string &out) {
			for(int n = 0; n < 0x10000 / 9; ++n)
			{
				for(int k = 0; k < 9; ++k) out += static_cast<char>(ram[uint16_t(at + k)]);
				if(ram[at] & 1) return (ram[at] & 2) != 0;
				at = uint16_t(at + 9);
			}
			return false;
		};
		const bool loops = read(start, b.data);
		if(!loops) return b;
		const int blocks = static_cast<int>(b.data.size() / 9);
		const uint16_t offset = uint16_t(loop - start);
		if(offset % 9 == 0 && offset / 9 < blocks)
			b.loopBlock = offset / 9;
		else
		{
			b.loopBlock = blocks;
			std::string tail;
			read(loop, tail);
			b.data += tail;
		}
		return b;
	}
	int Capture(int voice)
	{
		const uint8_t *ram = spc.smp_ram();
		const uint16_t entry = uint16_t((regs[0x5D] << 8) + regs[voice * 16 + 4] * 4);
		const uint16_t start = uint16_t(ram[entry] | (ram[uint16_t(entry + 1)] << 8));
		const uint16_t loop = uint16_t(ram[uint16_t(entry + 2)] | (ram[uint16_t(entry + 3)] << 8));
		Brr b = Parse(start, loop);
		const std::string key = std::to_string(b.loopBlock) + ':' + b.data;
		auto [it, fresh] = sampleIndex.try_emplace(key, static_cast<int>(samples.size()));
		if(fresh) samples.push_back(std::move(b));
		return it->second;
	}
	void OnWrite(int time, int addr, int data)
	{
		if(addr < 0 || addr > 0x7F) return;
		Write w{base + time / clockRate, uint8_t(addr), uint8_t(data), -1};
		if(addr == 0x4C && data)
		{
			std::array<int, 8> ids;
			for(int v = 0; v < 8; ++v) ids[v] = (data >> v) & 1 ? Capture(v) : -1;
			w.kon = static_cast<int>(konSamples.size());
			konSamples.push_back(ids);
		}
		regs[addr] = uint8_t(data);
		writes.push_back(w);
	}
};

Recorder *recorder = nullptr;

void DspWrite(int time, int addr, int data)
{
	if(recorder) recorder->OnWrite(time, addr, data);
}

// The S-DSP's eight voices as Furnace SNES channels.
struct Dsp final : Chip
{
	const Recorder &rec;
	uint8_t r[128]{};
	PcmVoice voice[8];
	bool keyed[8]{}, edge[8]{};
	double heldSince[8];  // KON while KOFF is set: released unless KOFF clears at once
	bool seen[8][4]{};    // noise, echo, pitch modulation, inversion were used
	std::map<int, int> furSample;  // recorded sample -> song sample
	explicit Dsp(const Recorder &rec, const uint8_t *initial) : rec(rec)
	{
		std::memcpy(r, initial, sizeof(r));
		std::fill(std::begin(heldSince), std::end(heldSince), -1.0);
	}
	void Flags(DivConfig &flags) const override
	{
		// Furnace fades voices before each key-on unless told otherwise; the
		// recorded driver does its own key-off.
		flags.set("antiClick", false);
	}
	double Rate(int v) const { return sampleRate * (((r[v * 16 + 3] & 0x3F) << 8) | r[v * 16 + 2]) / 4096.0; }
	void Advance(double t) override
	{
		for(int v = 0; v < 8; ++v)
		{
			if(heldSince[v] >= 0 && t - heldSince[v] > 64e-6)
			{
				heldSince[v] = -1;
				if(r[0x5C] & (1 << v)) keyed[v] = voice[v].on = false;
			}
			voice[v].rate = Rate(v);
			voice[v].Run(t);
		}
	}
	void Write(int, int reg, int value) override
	{
		Advance(time);
		r[reg & 0x7F] = uint8_t(value);
		if(reg == 0x5C)
			for(int v = 0; v < 8; ++v)
				if(value & (1 << v))
					keyed[v] = false;
				else if(heldSince[v] >= 0)
					heldSince[v] = -1;  // cleared in time: the note plays
	}
	void KeyOn(int mask, const std::array<int, 8> &ids, Instruments &ins)
	{
		Advance(time);
		r[0x4C] = uint8_t(mask);
		for(int v = 0; v < 8; ++v)
		{
			if(!((mask >> v) & 1) || ids[v] < 0) continue;
			const Brr &b = rec.samples[ids[v]];
			const int blocks = static_cast<int>(b.data.size() / 9);
			if(!blocks) continue;
			const double rate = Rate(v) > 0 ? Rate(v) : sampleRate;
			auto [it, fresh] = furSample.try_emplace(ids[v], -1);
			if(fresh)
			{
				auto *s = new DivSample;
				s->name = "BRR " + std::to_string(furSample.size());
				s->depth = DIV_SAMPLE_DEPTH_BRR;
				s->init(blocks * 16);
				std::memcpy(s->dataBRR, b.data.data(), b.data.size());
				s->centerRate = std::max(1, static_cast<int>(std::lround(rate)));
				if(b.loopBlock >= 0)
				{
					s->loop = true;
					s->loopStart = b.loopBlock * 16;
					s->loopEnd = blocks * 16;
					s->loopMode = DIV_SAMPLE_LOOP_FORWARD;
				}
				it->second = ins.Sample(s);
			}
			const int sample = it->second;
			const uint8_t *p = r + v * 16;
			const bool adsr = p[5] & 0x80;
			const std::string key = "snes" + std::to_string(sample) + (adsr ? ",a" + std::to_string(p[5]) + ',' + std::to_string(p[6]) : ",g" + std::to_string(p[7]));
			const int index = ins.Get(key, [&] {
				auto *x = new DivInstrument;
				x->type = DIV_INS_SNES;
				x->name = ins.Song().sample[sample]->name;
				x->amiga.initSample = static_cast<short>(sample);
				x->amiga.useSample = true;
				auto &e = x->snes;
				e.useEnv = adsr;
				e.sus = 0;
				e.a = p[5] & 15;
				e.d = (p[5] >> 4) & 7;
				e.s = p[6] >> 5;
				e.r = p[6] & 31;
				if(p[7] & 0x80)
				{
					e.gainMode = static_cast<DivInstrumentSNES::GainMode>((p[7] >> 5) & 7);
					e.gain = p[7] & 31;
				} else
				{
					e.gainMode = DivInstrumentSNES::GAIN_MODE_DIRECT;
					e.gain = p[7] & 127;
				}
				return x;
			});
			if(index < 0) continue;
			const double length = blocks * 16;
			voice[v].rate = Rate(v);
			voice[v].Start(time, length, b.loopBlock >= 0 ? b.loopBlock * 16.0 : -1.0, index);
			keyed[v] = true;
			edge[v] = true;
			heldSince[v] = (r[0x5C] & (1 << v)) ? time : -1;
		}
	}
	// Envelope state as Furnace effects: 15xx mode, 16xx gain, 20xx-23xx ADSR.
	void Envelope(int v, std::vector<std::pair<int, int>> &out) const
	{
		const uint8_t *p = r + v * 16;
		const int mode = (p[5] & 0x80) ? 0 : (p[7] & 0x80) ? ((p[7] >> 5) & 3) + 2 : 1;
		out.push_back({0x15, mode});
		out.push_back({0x16, (p[7] & 0x80) ? p[7] & 31 : p[7] & 127});
		out.push_back({0x20, p[5] & 15});
		out.push_back({0x21, (p[5] >> 4) & 7});
		out.push_back({0x22, p[6] >> 5});
		out.push_back({0x23, p[6] & 31});
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &) override
	{
		// Chip-wide settings, spread over the channels so that no row runs out
		// of effect columns.
		static constexpr int home[8][3] = {{0x18, 0x19, 0x1D}, {0x1A, 0x1B, -1}, {0x1C, -1, -1}, {0x1E, 0x1F, -1},
			{0x30, 0x31, -1}, {0x32, 0x33, -1}, {0x34, 0x35, -1}, {0x36, 0x37, -1}};
		auto control = [&](int code) {
			switch(code)
			{
				case 0x18: return (r[0x6C] & 0x20) ? 0 : 1;  // echo writes enabled
				case 0x19: return r[0x7D] & 15;
				case 0x1D: return r[0x6C] & 31;
				case 0x1A: return int(r[0x2C]);
				case 0x1B: return int(r[0x3C]);
				case 0x1C: return int(r[0x0D]);
				case 0x1E: return int(r[0x0C]);
				case 0x1F: return int(r[0x1C]);
				default: return int(r[0x0F + ((code - 0x30) << 4)]);  // FIR coefficients
			}
		};
		for(int v = 0; v < 8; ++v)
		{
			auto &t = out[first + v];
			auto &pv = voice[v];
			pv.on = pv.on && keyed[v];
			pv.edge = edge[v] && pv.on;
			edge[v] = false;
			pv.rate = Rate(v);
			const int left = int8_t(r[v * 16]), right = int8_t(r[v * 16 + 1]);
			pv.vol = std::min(127, std::max(std::abs(left), std::abs(right)));
			pv.pan = Pan(std::abs(left), std::abs(right));
			pv.release = true;
			pv.Tick(t);
			for(int code : home[v])
				if(code >= 0) t.control.push_back({code, control(code)});
			const int bit = 1 << v;
			const int flags[4] = {(r[0x3D] & bit) ? 1 : 0, (r[0x4D] & bit) ? 1 : 0, (r[0x2D] & bit) && v ? 1 : 0, (left < 0 ? 0x10 : 0) | (right < 0 ? 1 : 0)};
			static constexpr int codes[4] = {0x11, 0x12, 0x13, 0x14};
			for(int k = 0; k < 4; ++k)
			{
				seen[v][k] = seen[v][k] || flags[k];
				if(seen[v][k]) t.sticky.push_back({codes[k], flags[k]});
			}
			Envelope(v, t.sticky);
			Envelope(v, t.preset);
		}
	}
};

std::string Text(const std::string &d, size_t at, size_t n)
{
	std::string s = d.substr(at, n);
	s = s.substr(0, s.find('\0'));
	while(!s.empty() && (s.back() == ' ' || uint8_t(s.back()) < 32)) s.pop_back();
	return s;
}
}  // namespace spc

bool IsSpcFile(const std::string &data)
{
	return data.size() >= 0x10180 && data.compare(0, 27, "SNES-SPC700 Sound File Data") == 0;
}

std::string SpcToFurnace(const std::string &data, int seconds, double tickRate)
{
	using namespace spc;
	// ID666 tag, text or binary: title, game, artist and play length.
	std::string title, game, artist;
	double length = 0;
	if(uint8_t(data[0x23]) == 26)
	{
		title = Text(data, 0x2E, 32);
		game = Text(data, 0x4E, 32);
		bool text = true;
		for(size_t k = 0xA9; k < 0xB0; ++k)
			if(data[k] && (data[k] < '0' || data[k] > '9') && data[k] != '/' && data[k] != ' ') text = false;
		if(text)
		{
			const int secs = std::atoi(Text(data, 0xA9, 3).c_str()), fade = std::atoi(Text(data, 0xAC, 5).c_str());
			length = secs + fade / 1000.0;
			artist = Text(data, 0xB1, 32);
		} else
		{
			const int secs = uint8_t(data[0xA9]) | (uint8_t(data[0xAA]) << 8) | (uint8_t(data[0xAB]) << 16);
			const int fade = uint8_t(data[0xAC]) | (uint8_t(data[0xAD]) << 8) | (uint8_t(data[0xAE]) << 16) | (uint8_t(data[0xAF]) << 24);
			length = secs + fade / 1000.0;
			artist = Text(data, 0xB0, 32);
		}
	}
	if(seconds > 0) length = seconds;
	if(length <= 0 || length > 3600) length = 120;

	auto spcPtr = std::make_unique<Snes_Spc>();
	Snes_Spc &emu = *spcPtr;
	if(emu.init()) throw std::runtime_error("The SPC emulator could not start.");
	if(emu.load_spc(data.data(), static_cast<long>(data.size()))) throw std::runtime_error("Not a valid SPC file.");
	emu.clear_echo();
	Recorder rec(emu);
	const uint8_t *initial = reinterpret_cast<const uint8_t *>(data.data()) + 0x10100;
	std::memcpy(rec.regs, initial, sizeof(rec.regs));
	recorder = &rec;
	struct Detach
	{
		~Detach() { recorder = nullptr; }
	} detach;
	// Voices whose KON bit is set in the snapshot start with the song, as in
	// the DSP's load.
	if(initial[0x4C]) rec.OnWrite(0, 0x4C, initial[0x4C]);
	constexpr int chunk = 64;  // stereo samples per play() call, 2 ms
	short buffer[chunk * 2];
	const int64_t total = static_cast<int64_t>(std::ceil(length * sampleRate));
	// Debugging aid for scoring: CONV_SPC_WAV=file writes the emulator's own
	// output (32 kHz, echo cleared as above).
	const char *wavPath = std::getenv("CONV_SPC_WAV");
	std::vector<int16_t> wav;
	for(int64_t n = 0; n < total; n += chunk)
	{
		rec.base = n / sampleRate;
		if(emu.play(chunk * 2, buffer)) throw std::runtime_error("The SPC emulator stopped.");
		if(wavPath) wav.insert(wav.end(), buffer, buffer + chunk * 2);
	}
	if(wavPath) WriteStereoWav(wavPath, wav, static_cast<int>(sampleRate));
	recorder = nullptr;
	if(rec.writes.empty()) throw std::runtime_error("The SPC never writes to its DSP.");
	if(const char *log = std::getenv("CONV_SPC_LOG"))
	{
		// Debugging aid: the recorded DSP writes as text.
		if(FILE *f = std::fopen(log, "w"))
		{
			for(const auto &w : rec.writes) std::fprintf(f, "%.6f %02X %02X\n", w.time, w.addr, w.data);
			std::fclose(f);
		}
	}

	if(tickRate <= 0)
	{
		std::vector<double> times;
		for(const auto &w : rec.writes) times.push_back(w.time);
		tickRate = std::min(120.0, PickTickRate(times));
	}
	SongBuilder builder;
	auto dspPtr = std::make_unique<Dsp>(rec, initial);
	Dsp &dsp = *dspPtr;
	builder.Add(std::move(dspPtr), DIV_SYSTEM_SNES, clockRate);
	// Debugging aid: CONV_SPC_VOICES=mask keeps only those voices.
	const int voices = std::getenv("CONV_SPC_VOICES") ? std::strtol(std::getenv("CONV_SPC_VOICES"), nullptr, 0) : 0xFF;
	for(const auto &w : rec.writes)
	{
		builder.TickUntil(w.time, tickRate);
		dsp.time = w.time;
		if(w.kon >= 0)
			dsp.KeyOn(w.data & voices, rec.konSamples[w.kon], builder.instruments);
		else
			dsp.Write(0, w.addr, w.data);
	}
	builder.TickUntil(length, tickRate);
	builder.FinishChips();
	size_t brr = 0;
	for(const auto *s : builder.song.sample) brr += s->lengthBRR;
	if(brr > 0xF800 - 0x8A0 - (dsp.r[0x7D] & 15) * 2048u)
		std::cerr << "Warning: the SPC's samples (" << brr << " bytes) and echo buffer do not fit in Furnace's SNES memory.\n";
	builder.song.name = !title.empty() ? title : game;
	builder.song.author = artist;
	builder.song.category = game;
	return builder.Finish("SPC", tickRate);
}
}  // namespace conv
