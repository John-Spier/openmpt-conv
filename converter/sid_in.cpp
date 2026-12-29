// SID input. libsidplayfp (GPL-2.0-or-later) runs the PSID or RSID tune on its
// C64 emulation with the bundled SIDLite engine; every SID register write is
// recorded with its CPU cycle (hook in sidplayfp.cmake). The writes are then
// decoded like a VGM chip into a Furnace song with one C64 system per SID:
// notes from the gate bit and frequency, an instrument per waveform, envelope
// and filter routing at gate-on, and waveform, envelope, pulse width and filter
// changes as effects.
#include "timeline.h"
#include "vgm_chip.h"

#include "sidlite.h"
#include "sidplayfp/SidConfig.h"
#include "sidplayfp/SidInfo.h"
#include "sidplayfp/SidTune.h"
#include "sidplayfp/SidTuneInfo.h"
#include "sidplayfp/sidplayfp.h"

#include "furnace/src/engine/platform/sound/c64/sid.h"

#include <cstring>
#include <iostream>
#include <map>
#include <stdexcept>

namespace conv
{
namespace sid
{
using namespace vgm;

struct Write
{
	double time;
	int chip;
	uint8_t addr, data;
};

struct Recorder
{
	double cpu = 985248;
	std::vector<const void *> emus;  // SID emulations in order of their first write
	std::vector<Write> writes;
	void On(const void *emu, long long cycles, int addr, int data)
	{
		int chip = 0;
		while(chip < static_cast<int>(emus.size()) && emus[chip] != emu) ++chip;
		if(chip == static_cast<int>(emus.size())) emus.push_back(emu);
		writes.push_back({cycles / cpu, chip, uint8_t(addr & 31), uint8_t(data)});
	}
};

Recorder *recorder = nullptr;

void Write(const void *emu, long long cycles, int addr, int data)
{
	if(recorder) recorder->On(emu, cycles, addr, data);
}

// One SID as a Furnace C64 system: three voices and the shared filter.
struct Sid final : Chip
{
	uint8_t r[32]{};
	bool edge[3]{};
	bool ntsc = false;
	double releaseEnd[3]{};  // a released voice sounds until then
	int lastIns[3]{-1, -1, -1};
	void Flags(DivConfig &flags) const override
	{
		flags.set("clockSel", ntsc ? 0 : 1);
		// No automatic hard reset before notes and no reordering of channel
		// writes: the recorded player does its own.
		flags.set("initResetTime", 0);
		flags.set("keyPriority", false);
	}
	void Write(int, int reg, int value) override
	{
		reg &= 31;
		if(reg == 4 || reg == 11 || reg == 18)
		{
			const int v = reg / 7;
			if((value & 1) && !(r[reg] & 1)) edge[v] = true;
			if(!(value & 1) && (r[reg] & 1))
			{
				// Release from the sustain level at the R rate (datasheet times
				// for the full range).
				static constexpr double release[16] = {0.006, 0.024, 0.048, 0.072, 0.114, 0.168, 0.204, 0.24, 0.3, 0.75, 1.5, 2.4, 3, 9, 15, 24};
				releaseEnd[v] = time + release[r[reg + 2] & 15];
			}
		}
		r[reg] = uint8_t(value);
	}
	void Snapshot(std::vector<ChanTick> &out, Instruments &ins) override
	{
		// Debugging aid: CONV_SID_VOICES=mask keeps only those voices.
		static const int keep = std::getenv("CONV_SID_VOICES") ? std::strtol(std::getenv("CONV_SID_VOICES"), nullptr, 0) : 7;
		const int cutoff = (r[0x16] << 3) | (r[0x15] & 7);
		for(int v = 0; v < 3; ++v)
		{
			const uint8_t *p = r + v * 7;
			auto &t = out[first + v];
			const bool wasOn = t.on;
			t = ChanTick{};
			const bool test = p[4] & 8;
			const int wave = test ? 0 : p[4] >> 4;
			const bool ring = p[4] & 4, sync = p[4] & 2;
			const bool filter = r[0x17] & (1 << v);
			t.on = (p[4] & 1) != 0 && ((keep >> v) & 1);
			t.trigger = t.on && edge[v];
			// A gate turned off and on again within one tick: end the previous
			// note a tick early so Furnace's SID restarts the envelope.
			if(t.trigger && wasOn && frames && !frames->empty()) (*frames).back()[first + v].on = false;
			edge[v] = false;
			t.hz = ((p[1] << 8) | p[0]) * clock / 16777216.0;
			t.vol = r[0x18] & 15;
			t.fm = true;
			const std::string key = "sid" + std::to_string(wave) + ',' + std::to_string(p[5]) + ',' + std::to_string(p[6]) + ',' + std::to_string(ring) + std::to_string(sync) + std::to_string(filter);
			t.ringing = !t.on && time < releaseEnd[v] && lastIns[v] >= 0;
			t.ins = lastIns[v];
			if(t.on) t.ins = lastIns[v] = ins.Get(key, [&] {
				auto *x = new DivInstrument;
				x->type = DIV_INS_C64;
				x->name = "SID";
				auto &c = x->c64;
				c.triOn = wave & 1;
				c.sawOn = wave & 2;
				c.pulseOn = wave & 4;
				c.noiseOn = wave & 8;
				c.a = p[5] >> 4;
				c.d = p[5] & 15;
				c.s = p[6] >> 4;
				c.r = p[6] & 15;
				c.ringMod = ring;
				c.oscSync = sync;
				c.toFilter = filter;
				c.initFilter = false;
				c.resetDuty = false;
				c.dutyIsAbs = true;
				c.filterIsAbs = true;
				c.noTest = true;
				return x;
			});
			// The channel's registers, written as they change, also between notes.
			// Keys above 0xFF hold the slot in their high byte; values above 0xFF
			// are 3xxx/4xxx effects.
			t.control.push_back({0x10, wave});
			t.control.push_back({0x20, p[5]});
			t.control.push_back({0x21, p[6]});
			t.control.push_back({0x30, ((p[3] & 15) << 8) | p[2]});
			t.control.push_back({0x41E, 0x40 | ring});
			t.control.push_back({0x51E, 0x50 | sync});
			if(v == 0)
			{
				t.control.push_back({0x40, cutoff});
				t.control.push_back({0x13, r[0x17] >> 4});
				t.control.push_back({0x14, (r[0x18] >> 4) & 7});
				t.control.push_back({0x61E, 0x60 | (r[0x18] >> 7)});
			}
		}
	}
};
}  // namespace sid

bool IsSidFile(const std::string &data)
{
	return data.size() >= 0x7C && (data.compare(0, 4, "PSID") == 0 || data.compare(0, 4, "RSID") == 0);
}

std::string SidToFurnace(const std::string &data, int track, int seconds, double tickRate)
{
	using namespace sid;
	SidTune tune(reinterpret_cast<const uint_least8_t *>(data.data()), static_cast<uint_least32_t>(data.size()));
	if(!tune.getStatus()) throw std::runtime_error(std::string("Not a valid SID file: ") + tune.statusString());
	const unsigned songs = tune.getInfo()->songs();
	if(track < 0 || track > static_cast<int>(songs))
		throw std::invalid_argument("The tune has " + std::to_string(songs) + " songs. Choose one with --track 1 to " + std::to_string(songs) + ".");
	tune.selectSong(static_cast<unsigned>(track));  // 0: the tune's start song
	const SidTuneInfo &info = *tune.getInfo();

	Recorder rec;
	const bool ntsc = info.clockSpeed() == SidTuneInfo::CLOCK_NTSC;
	rec.cpu = ntsc ? 14318180.0 / 14 : 17734475.0 / 18;
	SIDLiteBuilder engine("SIDLite");
	sidplayfp player;
	SidConfig cfg;
	cfg.frequency = 32000;
	cfg.sidEmulation = &engine;
	cfg.defaultC64Model = ntsc ? SidConfig::NTSC : SidConfig::PAL;
	cfg.powerOnDelay = 0;  // the default is random; keep conversions repeatable
	if(!player.config(cfg)) throw std::runtime_error(std::string("libsidplayfp: ") + player.error());
	recorder = &rec;
	struct Detach
	{
		~Detach() { recorder = nullptr; }
	} detach;
	if(!player.load(&tune)) throw std::runtime_error(std::string("libsidplayfp: ") + player.error());
	player.initMixer(false);

	double length = seconds > 0 ? seconds : info.songLength(info.currentSong()) / 1000.0;
	if(length <= 0) length = 120;
	constexpr unsigned chunk = 20000;  // CPU cycles per play() call
	// getBufSize gives bytes; play() may run a little past the request.
	std::vector<short> buffer(2 * std::max(1024, player.getBufSize(chunk)) / sizeof(short) + 1024);
	const double cycles = length * rec.cpu;
	for(double done = 0; done < cycles; done += chunk)
	{
		const int n = player.play(chunk);
		if(n < 0) throw std::runtime_error(std::string("libsidplayfp: ") + player.error());
		if(n > 0) player.mix(buffer.data(), static_cast<unsigned>(n));
	}
	recorder = nullptr;
	if(rec.writes.empty()) throw std::runtime_error("The tune never writes to the SID.");
	if(const char *log = std::getenv("CONV_SID_LOG"))
	{
		// Debugging aid: the recorded SID writes as text.
		if(FILE *f = std::fopen(log, "w"))
		{
			for(const auto &w : rec.writes) std::fprintf(f, "%.6f %d %02X %02X\n", w.time, w.chip, w.addr, w.data);
			std::fclose(f);
		}
	}

	if(const char *direct = std::getenv("CONV_SID_DIRECT"))
	{
		// Debugging aid: the recorded writes of the first SID played straight
		// through Furnace's reSID, to tell conversion errors from emulator ones.
		SID chip;
		chip.set_chip_model(info.sidModel(0) == SidTuneInfo::SIDMODEL_8580 ? MOS8580 : MOS6581);
		chip.set_sampling_parameters(rec.cpu, SAMPLE_INTERPOLATE, 44100);
		if(const char *keep = std::getenv("CONV_SID_VOICES"))
			for(int v = 0; v < 3; ++v) chip.set_is_muted(v, !((std::strtol(keep, nullptr, 0) >> v) & 1));
		std::vector<short> pcm(static_cast<size_t>(length * 44100) + 44100);
		size_t got = 0;
		double now = 0;
		auto run = [&](double until) {
			cycle_count delta = static_cast<cycle_count>((until - now) * rec.cpu);
			now += delta / rec.cpu;
			while(delta > 0 && got < pcm.size()) got += chip.clock(delta, pcm.data() + got, static_cast<int>(pcm.size() - got));
		};
		for(const auto &w : rec.writes)
			if(w.chip == 0)
			{
				run(w.time);
				chip.write(w.addr, w.data);
			}
		run(length);
		if(FILE *f = std::fopen(direct, "wb"))
		{
			auto u32 = [&](unsigned v) { std::fwrite(&v, 4, 1, f); };
			auto u16 = [&](unsigned short v) { std::fwrite(&v, 2, 1, f); };
			std::fwrite("RIFF", 1, 4, f);
			u32(36 + static_cast<unsigned>(got * 2));
			std::fwrite("WAVEfmt ", 1, 8, f);
			u32(16), u16(1), u16(1), u32(44100), u32(88200), u16(2), u16(16);
			std::fwrite("data", 1, 4, f);
			u32(static_cast<unsigned>(got * 2));
			std::fwrite(pcm.data(), 2, got, f);
			std::fclose(f);
		}
	}
	// Samples played through the volume register (digis) need writes far
	// faster than any player tick.
	int volumeWrites = 0;
	for(const auto &w : rec.writes) volumeWrites += w.addr == 0x18;
	if(volumeWrites > length * 1000) std::cerr << "Warning: samples played through the SID's volume register are not converted.\n";

	if(tickRate <= 0)
	{
		std::vector<double> times;
		for(const auto &w : rec.writes) times.push_back(w.time);
		tickRate = PickTickRate(times);
	}
	SongBuilder builder;
	{
		std::vector<double> times;
		for(const auto &w : rec.writes) times.push_back(w.time);
		// Tick j samples at j / tickRate plus the phase, so it holds the writes
		// of the half tick around its play time.
		builder.tickPhase = PickTickPhase(times, tickRate) - 1 / tickRate;
	}
	std::vector<Sid *> chips;
	for(size_t i = 0; i < rec.emus.size(); ++i)
	{
		auto chip = std::make_unique<Sid>();
		chip->ntsc = ntsc;
		chips.push_back(chip.get());
		const bool is8580 = info.sidModel(static_cast<unsigned>(i)) == SidTuneInfo::SIDMODEL_8580;
		builder.Add(std::move(chip), is8580 ? DIV_SYSTEM_C64_8580 : DIV_SYSTEM_C64_6581, rec.cpu);
	}
	for(const auto &w : rec.writes)
	{
		builder.TickUntil(w.time, tickRate);
		chips[w.chip]->time = w.time;
		chips[w.chip]->Write(0, w.addr, w.data);
	}
	builder.TickUntil(length, tickRate);
	builder.FinishChips();
	if(info.numberOfInfoStrings() > 0) builder.song.name = info.infoString(0);
	if(info.numberOfInfoStrings() > 1) builder.song.author = info.infoString(1);
	if(info.numberOfInfoStrings() > 2) builder.song.copyright = info.infoString(2);
	return builder.Finish("SID", tickRate);
}
}  // namespace conv
