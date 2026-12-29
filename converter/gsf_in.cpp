// GSF input: in_xsf's VBA-M core plays the ROM (ARM7TDMI with a high-level
// BIOS). The GBA has 4 Game Boy channels and 2 Direct Sound FIFOs; games mix
// their sampled voices in software into the FIFOs (Sappy/MP2k and most other
// drivers), so only the Game Boy channels are hardware voices:
// - Game Boy channels: a trigger write (NRx4 bit 7) starts a note; the APU's
//   oscillators are read every 2.5 ms (frequency, envelope volume, routing).
//   Squares become 32-point duty loops, the wave channel its 32 or 64
//   nibbles, noise the 15- or 7-bit LFSR sequence.
// - Each FIFO becomes one long sample of what it played, resampled (sample
//   and hold) to its own timer rate, started when it first outputs.
// VGMTrans reads MP2k songs as sequences instead (main.cpp tries it first).
#include "voice_log.h"

#include "psflib.h"
#include "gsf_hook.h"
#include "vbam/apu/Gb_Apu.h"
#include "vbam/apu/Gb_Oscs.h"
#include "vbam/common/SoundDriver.h"
#include "vbam/gba/GBA.h"
#include "vbam/gba/Globals.h"
#include "vbam/gba/Sound.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

// Friend of Gb_Apu and Gb_Wave (gsf.cmake).
struct ConvGsfAccess
{
	static Gb_Osc &Osc(Gb_Apu &apu, int i)
	{
		switch(i)
		{
		case 0: return apu.square1;
		case 1: return apu.square2;
		case 2: return apu.wave;
		default: return apu.noise;
		}
	}
	static int Volume(Gb_Apu &apu, int i) { return i == 0 ? apu.square1.volume : i == 1 ? apu.square2.volume : i == 3 ? apu.noise.volume : 0; }
	static const uint8_t *Regs(Gb_Apu &apu) { return apu.regs; }
	static const uint8_t *WaveRam(Gb_Apu &apu) { return apu.wave.wave_ram; }
	static int AgbMask(Gb_Apu &apu) { return apu.wave.agb_mask; }
};

namespace
{
// The host side of VBA-M: the ROM image and an audio sink.
std::vector<uint8_t> gsfRom;
std::vector<int16_t> *gsfWav = nullptr;
}  // namespace

int mapgsf(uint8_t *d, int l, int &s)
{
	if(static_cast<size_t>(l) > gsfRom.size()) l = static_cast<int>(gsfRom.size());
	if(l > 0) std::copy_n(gsfRom.data(), l, d);
	s = l;
	return l;
}

namespace
{
class ConvSoundDriver final : public SoundDriver
{
public:
	bool init(long) override { return true; }
	void pause() override {}
	void reset() override {}
	void resume() override {}
	void write(uint16_t *finalWave, int length) override
	{
		if(!gsfWav) return;
		const auto *s = reinterpret_cast<const int16_t *>(finalWave);
		gsfWav->insert(gsfWav->end(), s, s + length / 2);
	}
};
}  // namespace

SoundDriver *systemSoundInit()
{
	return new ConvSoundDriver();
}

namespace conv
{
namespace
{
constexpr double clock = 16777216.0;  // GBA CPU clock
constexpr double snapshot = 1.0 / 400;
constexpr int outRate = 44100;

void *FileOpen(void *, const char *uri)
{
#ifdef _WIN32
	const auto path = std::filesystem::u8path(uri);
	return _wfopen(path.c_str(), L"rb");
#else
	return std::fopen(uri, "rb");
#endif
}
size_t FileRead(void *buffer, size_t size, size_t count, void *handle) { return std::fread(buffer, size, count, static_cast<FILE *>(handle)); }
int FileSeek(void *handle, int64_t offset, int whence) { return std::fseek(static_cast<FILE *>(handle), static_cast<long>(offset), whence); }
int FileClose(void *handle) { return std::fclose(static_cast<FILE *>(handle)); }
long FileTell(void *handle) { return std::ftell(static_cast<FILE *>(handle)); }

struct Loader
{
	std::vector<uint8_t> rom;
	uint32_t entry = 0;
};

// in_gsf's MapGSFSection: entry, offset, size, data.
int LoadSection(void *context, const uint8_t *exe, size_t size, const uint8_t *, size_t)
{
	auto &loader = *static_cast<Loader *>(context);
	if(size < 12) return 0;
	auto le32 = [&](size_t at) { return exe[at] | exe[at + 1] << 8 | exe[at + 2] << 16 | uint32_t(exe[at + 3]) << 24; };
	const uint32_t entry = le32(0), offset = le32(4) & 0x1FFFFFF;
	const uint32_t length = std::min<uint32_t>(le32(8), static_cast<uint32_t>(size - 12));
	if(!loader.entry) loader.entry = entry;
	if(uint64_t(offset) + length > 0x2000000) return -1;
	if(loader.rom.size() < offset + length) loader.rom.resize(offset + length, 0);
	std::copy_n(exe + 12, length, loader.rom.begin() + offset);
	return 0;
}

void Status(void *context, const char *message)
{
	*static_cast<std::string *>(context) += message;
}

// The recording, filled by the hooks.
// A FIFO's output: one sample a timer overflow, in runs of one timer rate.
// The sample holds the whole recording at the rate most of it used; runs at
// other rates (a driver's start-up, another song's mixing rate) are
// resampled to it.
struct Fifo
{
	struct Run
	{
		double rate;
		std::vector<int8_t> pcm;
	};
	std::vector<Run> runs;
	std::vector<int8_t> pcm;
	double start = -1, rate = 0;

	void Add(double t, int8_t v, double timerRate)
	{
		if(start < 0) start = t;
		if(runs.empty() || runs.back().rate != timerRate) runs.push_back({timerRate, {}});
		runs.back().pcm.push_back(v);
	}
	void Finish(FILE *text = nullptr, char name = 'A')
	{
		std::map<double, size_t> count;
		for(const auto &r : runs) count[r.rate] += r.pcm.size();
		if(text)
			for(const auto &[r, n] : count) std::fprintf(text, "fifo %c: %zu samples at %.2f Hz (%zu runs)\n", name, n, r, runs.size());
		size_t most = 0;
		for(const auto &[r, n] : count)
			if(n > most) most = n, rate = r;
		for(const auto &r : runs)
		{
			if(r.rate == rate)
			{
				pcm.insert(pcm.end(), r.pcm.begin(), r.pcm.end());
				continue;
			}
			const auto n = static_cast<size_t>(r.pcm.size() * rate / r.rate);
			for(size_t k = 0; k < n; ++k) pcm.push_back(r.pcm[std::min(r.pcm.size() - 1, static_cast<size_t>(k * r.rate / rate))]);
		}
		runs.clear();
	}
};

struct Recorder
{
	uint64_t frames = 0;  // completed sound frames
	VoiceLog log;
	Fifo fifo[2];
	double pending[4] = {-1, -1, -1, -1};  // trigger time per Game Boy channel
	FILE *text = nullptr;

	double Now() const { return (static_cast<double>(frames) * SOUND_CLOCK_TICKS + conv_gsf_blip_time()) / clock; }
};
Recorder *recorder = nullptr;

void OnPsg(uint32_t address, uint8_t data)
{
	auto &rec = *recorder;
	const double t = rec.Now();
	rec.log.writes.push_back(t);
	// NR14, NR24, NR34, NR44: bit 7 triggers the channel.
	static constexpr uint32_t trig[4] = {0x65, 0x6D, 0x75, 0x7D};
	for(int i = 0; i < 4; ++i)
		if(address == trig[i] && (data & 0x80)) rec.pending[i] = t;
}

void OnPcm(int which, int sample)
{
	// The FIFO's timer: SOUNDCNT_H bit 10 (A) or 14 (B).
	const uint16_t sgcnt = ioMem[0x82] | ioMem[0x83] << 8;
	const int timer = (sgcnt >> (10 + 4 * (which & 1))) & 1;
	const double period = conv_gsf_timer_period(timer);
	recorder->fifo[which & 1].Add(recorder->Now(), static_cast<int8_t>(sample), period > 0 ? clock / period : 0);
}

void OnFrame()
{
	++recorder->frames;
}

// A Game Boy channel's sample: what changes it starts a new note.
struct Wave
{
	int type = 0;      // 0 square, 2 wave, 3 noise
	int duty = 0;      // square duty code, noise width (1 = 7-bit)
	std::vector<uint8_t> nibbles;  // wave channel
	bool operator<(const Wave &o) const { return std::tie(type, duty, nibbles) < std::tie(o.type, o.duty, o.nibbles); }
	bool operator==(const Wave &o) const { return type == o.type && duty == o.duty && nibbles == o.nibbles; }
};

Wave ReadWave(Gb_Apu &apu, int ch)
{
	Wave w;
	auto &osc = ConvGsfAccess::Osc(apu, ch);
	w.type = ch < 2 ? 0 : ch;
	if(ch < 2)
		w.duty = osc.regs[1] >> 6;
	else if(ch == 3)
		w.duty = (osc.regs[3] >> 3) & 1;
	else
	{
		// Gb_Wave::run: 32 nibbles of the bank NR30 bit 6 selects, or all 64.
		const uint8_t *ram = ConvGsfAccess::WaveRam(apu);
		const int flags = osc.regs[0] & ConvGsfAccess::AgbMask(apu);
		const int count = (flags & 0x20) ? 64 : 32;
		if(flags & 0x40) ram += 16 - ((flags & 0x20) >> 1);
		for(int i = 0; i < count; ++i) w.nibbles.push_back(static_cast<uint8_t>((ram[i >> 1] >> ((i & 1) ? 0 : 4)) & 0x0F));
	}
	return w;
}

constexpr int squarePoints = 32;

Sample MakeSample(const Wave &w)
{
	Sample s;
	char name[32];
	if(w.type == 0)
	{
		// Gb_Square::run: duty 1, 2, 4 or 6 of 8 steps high.
		static constexpr int duties[4] = {1, 2, 4, 6};
		for(int i = 0; i < squarePoints; ++i) s.pcm.push_back(i * 8 / squarePoints < duties[w.duty] ? 24000 : -24000);
		s.rate = squarePoints * 261.63;
		std::snprintf(name, sizeof(name), "Square %d/8", duties[w.duty]);
	} else if(w.type == 2)
	{
		for(uint8_t n : w.nibbles) s.pcm.push_back(static_cast<int16_t>((n * 2 - 15) * 1600));
		s.rate = static_cast<double>(w.nibbles.size()) * 261.63;
		std::snprintf(name, sizeof(name), "Wave %zu", w.nibbles.size());
	} else
	{
		// The 15- or 7-bit LFSR, one output per clock.
		unsigned lfsr = 0x7FFF;
		const size_t period = w.duty ? 127 : 32767;
		for(size_t i = 0; i < period; ++i)
		{
			const unsigned x = (lfsr ^ (lfsr >> 1)) & 1;
			lfsr = (lfsr >> 1) | (x << 14);
			if(w.duty) lfsr = (lfsr & ~0x40u) | (x << 6);
			s.pcm.push_back((lfsr & 1) ? -24000 : 24000);
		}
		s.rate = 32768;
		std::snprintf(name, sizeof(name), "Noise %s", w.duty ? "7-bit" : "15-bit");
	}
	s.name = name;
	s.loopStart = 0;
	s.loopEnd = static_cast<int>(s.pcm.size());
	return s;
}

// Playback rate of a channel's sample, in sample points per second.
double PointRate(const Wave &w, const uint8_t *regs)
{
	const int f = (regs[4] & 7) << 8 | regs[3];
	if(w.type == 0) return squarePoints * 131072.0 / (2048 - f);
	if(w.type == 2) return 2097152.0 / (2048 - f);  // one nibble a step, 32 or 64 a period
	const int r = regs[3] & 7, s = regs[3] >> 4;
	return 524288.0 / (r ? r : 0.5) / (1 << (s + 1));
}
}  // namespace

bool IsGsfFile(const std::string &data)
{
	return data.size() >= 16 && data.compare(0, 3, "PSF") == 0 && data[3] == 0x22;
}

Timeline CaptureGsf(const std::string &data, const std::filesystem::path &input, int seconds, double tickRate)
{
	const auto tags = PsfTags(data);
	auto tag = [&](const char *name) -> std::string {
		auto it = tags.find(name);
		return it == tags.end() ? std::string() : it->second;
	};
	double length = 0, fade = 0;
	PsfLength(tags, seconds, length, fade);
	const double total = length + fade;
	if(recorder) throw std::runtime_error("The GSF core plays one file at a time.");

	Loader loader;
	std::string status;
	const psf_file_callbacks files = {"\\/:|", nullptr, FileOpen, FileRead, FileSeek, FileClose, FileTell};
	const auto uri = input.u8string();
	if(psf_load(reinterpret_cast<const char *>(uri.c_str()), &files, 0x22, LoadSection, &loader, nullptr, nullptr, 0, Status, &status) < 0 || loader.rom.empty())
		throw std::runtime_error("Cannot load the GSF (missing _lib file?)" + (status.empty() ? std::string() : ": " + status));
	// in_gsf rounds the image up to a power of two (ROM mirroring).
	size_t size = 1;
	while(size < loader.rom.size()) size <<= 1;
	loader.rom.resize(size + 10, 0);

	Recorder rec;
	rec.log.voices = 6;
	rec.log.frameLength = snapshot;
	// Debugging aids: CONV_GSF_LOG (notes), CONV_GSF_VOICES (mask: Game Boy
	// channels 0-3, FIFO A 4, B 5; also for the WAV), CONV_GSF_WAV (the
	// core's render), CONV_GSF_SAMPLES.
	if(const char *path = std::getenv("CONV_GSF_LOG")) rec.text = std::fopen(path, "w");
	if(const char *mask = std::getenv("CONV_GSF_VOICES")) rec.log.keep = std::strtoull(mask, nullptr, 0);
	const char *wavPath = std::getenv("CONV_GSF_WAV");
	std::vector<int16_t> wav;

	gsfRom = std::move(loader.rom);
	cpuIsMultiBoot = (loader.entry >> 24) == 2;
	recorder = &rec;
	gsfWav = wavPath ? &wav : nullptr;
	struct Shutdown
	{
		Recorder &r;
		~Shutdown()
		{
			conv_gsf_psg_hook = nullptr;
			conv_gsf_pcm_hook = nullptr;
			conv_gsf_frame_hook = nullptr;
			soundShutdown();
			gsfRom.clear();
			gsfWav = nullptr;
			recorder = nullptr;
			if(r.text) std::fclose(r.text);
		}
	} shutdown{rec};
	if(!CPULoadRom()) throw std::runtime_error("The GBA emulation cannot load the ROM.");
	soundSetSampleRate(outRate);
	soundInit();
	soundReset();
	const auto keep = rec.log.keep;
	soundSetEnable(static_cast<int>((keep & 0x0F) | (keep & 0x10 ? 0x100 : 0) | (keep & 0x20 ? 0x200 : 0)));
	CPUInit();
	CPUReset();
	conv_gsf_psg_hook = OnPsg;
	conv_gsf_pcm_hook = OnPcm;
	conv_gsf_frame_hook = OnFrame;

	std::vector<Wave> waves;
	std::map<Wave, int> waveIndex;
	std::vector<int> waveOfNote;
	uint32_t current[4] = {};
	Wave currentWave[4];
	int dsNote[2] = {-1, -1};
	static const float waveVolumes[8] = {0, 1, 0.5f, 0.25f, 0.75f, 0.75f, 0.75f, 0.75f};
	static const float apuVolumes[4] = {0.25f, 0.5f, 1, 0.25f};
	// VBA-M: Direct Sound at 100 % peaks at 0.66 * 128 / 256; a Game Boy
	// channel at volume 15, NR50 7 and 100 % swings 15 * 0.6 / 4 / 15 / 8 * 8.
	constexpr float psgScale = 0.075f / 0.33f * 32767 / 24000;

	const int sliceTicks = static_cast<int>(clock * snapshot);
	while(rec.log.frameStart.size() * snapshot < total)
	{
		CPULoop(sliceTicks);
		const double now = rec.Now();
		Gb_Apu *apu = conv_gsf_apu();
		if(!apu) throw std::runtime_error("The GBA sound emulation did not start.");
		const uint8_t *regs = ConvGsfAccess::Regs(*apu);
		const uint8_t nr50 = regs[0x24 - 0x10], nr51 = regs[0x25 - 0x10], nr52 = regs[0x26 - 0x10];
		const uint16_t sgcnt = ioMem[0x82] | ioMem[0x83] << 8;
		while(rec.log.frameStart.size() * snapshot < now && rec.log.frameStart.size() * snapshot < total)
		{
			const double frameTime = rec.log.frameStart.size() * snapshot;
			rec.log.BeginFrame();
			// Game Boy channels.
			for(int ch = 0; ch < 4; ++ch)
			{
				auto &osc = ConvGsfAccess::Osc(*apu, ch);
				const bool dac = ch == 2 ? (osc.regs[0] & 0x80) != 0 : (osc.regs[2] & 0xF8) != 0;
				const bool on = (nr52 & 0x80) && osc.enabled && dac;
				if(!on)
				{
					if(rec.pending[ch] < 0) current[ch] = 0;
					continue;
				}
				const Wave w = ReadWave(*apu, ch);
				if(rec.pending[ch] >= 0 || !current[ch] || !(w == currentWave[ch]))
				{
					auto [it, added] = waveIndex.try_emplace(w, static_cast<int>(waves.size()));
					if(added) waves.push_back(w);
					const double t = rec.pending[ch] >= 0 ? std::min(rec.pending[ch], frameTime) : frameTime;
					rec.log.notes.push_back({ch, t, -1});
					waveOfNote.push_back(it->second);
					current[ch] = static_cast<uint32_t>(rec.log.notes.size());
					currentWave[ch] = w;
					rec.pending[ch] = -1;
					if(rec.text) std::fprintf(rec.text, "%.4f kon %d type %d duty %d regs %02X %02X %02X %02X %02X wave %d\n", t, ch, w.type, w.duty, osc.regs[0], osc.regs[1], osc.regs[2], osc.regs[3], osc.regs[4], it->second);
				}
				if(!(rec.log.keep >> ch & 1)) continue;
				LoggedState s;
				s.note = current[ch];
				s.voice = static_cast<uint16_t>(ch);
				s.pitch = static_cast<float>(PointRate(w, osc.regs));
				float gain = psgScale * apuVolumes[sgcnt & 3] * ((std::max(nr50 & 7, (nr50 >> 4) & 7) + 1) / 8.0f);
				gain *= ch == 2 ? waveVolumes[(osc.regs[2] >> 5) & (ConvGsfAccess::AgbMask(*apu) | 3)] : ConvGsfAccess::Volume(*apu, ch) / 15.0f;
				s.right = (nr51 >> ch & 1) ? gain : 0;
				s.left = (nr51 >> (ch + 4) & 1) ? gain : 0;
				rec.log.states.push_back(s);
			}
			// Direct Sound: one note a FIFO from its first sample.
			for(int f = 0; f < 2; ++f)
			{
				auto &fifo = rec.fifo[f];
				if(fifo.start < 0 || fifo.start > frameTime + snapshot) continue;
				if(dsNote[f] < 0)
				{
					rec.log.notes.push_back({4 + f, fifo.start, -1});
					waveOfNote.push_back(-1 - f);
					dsNote[f] = static_cast<int>(rec.log.notes.size());
					if(rec.text) std::fprintf(rec.text, "%.4f fifo %c starts\n", fifo.start, 'A' + f);
				}
				if(!(rec.log.keep >> (4 + f) & 1) || !(nr52 & 0x80)) continue;
				LoggedState s;
				s.note = static_cast<uint32_t>(dsNote[f]);
				s.voice = static_cast<uint16_t>(4 + f);
				s.pitch = static_cast<float>(fifo.rate > 0 ? fifo.rate : 13379);
				const float gain = (sgcnt >> (2 + f) & 1) ? 1.0f : 0.5f;
				s.right = (sgcnt >> (8 + 4 * f) & 1) ? gain : 0;
				s.left = (sgcnt >> (9 + 4 * f) & 1) ? gain : 0;
				rec.log.states.push_back(s);
			}
		}
	}
	rec.log.BeginFrame();
	rec.fifo[0].Finish(rec.text, 'A');
	rec.fifo[1].Finish(rec.text, 'B');
	// The streams' rates are known now.
	for(auto &s : rec.log.states)
		if(s.voice >= 4) s.pitch = static_cast<float>(rec.fifo[s.voice - 4].rate);
	if(rec.text)
		for(int f = 0; f < 2; ++f)
			std::fprintf(rec.text, "fifo %c: start %.4f rate %.2f, %zu samples (%.3f s)\n", 'A' + f, rec.fifo[f].start, rec.fifo[f].rate, rec.fifo[f].pcm.size(), rec.fifo[f].rate > 0 ? rec.fifo[f].pcm.size() / rec.fifo[f].rate : 0.0);
	if(wavPath) WriteStereoWav(wavPath, wav, outRate);
	if(rec.log.notes.empty()) throw std::runtime_error("The GSF plays nothing within " + std::to_string(static_cast<int>(total)) + " seconds.");

	std::vector<Sample> samples;
	std::vector<int> sampleOfWave(waves.size(), -1);
	int sampleOfFifo[2] = {-1, -1};
	const auto audible = rec.log.Audible(rec.log.notes.size());
	for(size_t i = 0; i < rec.log.notes.size(); ++i)
	{
		if(!audible[i]) continue;
		const int w = waveOfNote[i];
		if(w >= 0)
		{
			if(sampleOfWave[w] < 0)
			{
				sampleOfWave[w] = static_cast<int>(samples.size());
				samples.push_back(MakeSample(waves[w]));
			}
			rec.log.notes[i].sample = sampleOfWave[w];
		} else
		{
			const int f = -1 - w;
			auto &fifo = rec.fifo[f];
			if(fifo.pcm.empty()) continue;
			if(sampleOfFifo[f] < 0)
			{
				Sample s;
				s.name = f ? "Direct Sound B" : "Direct Sound A";
				const size_t end = std::min(fifo.pcm.size(), static_cast<size_t>(std::ceil((total - fifo.start) * fifo.rate)) + 1);
				s.pcm.reserve(end);
				for(size_t k = 0; k < end; ++k) s.pcm.push_back(static_cast<int16_t>(fifo.pcm[k] * 256));
				s.rate = fifo.rate;
				sampleOfFifo[f] = static_cast<int>(samples.size());
				samples.push_back(std::move(s));
			}
			rec.log.notes[i].sample = sampleOfFifo[f];
		}
	}
	if(const char *dir = std::getenv("CONV_GSF_SAMPLES")) DumpSamples(samples, dir);
	Timeline tl = BuildVoiceTimeline(rec.log, std::move(samples), length, fade, tickRate);
	tl.title = tag("title");
	tl.author = tag("artist");
	if(tl.title.empty()) tl.title = tag("game");
	return tl;
}
}  // namespace conv
