// 2SF input: in_xsf's DeSmuME core plays the file (ARM9, ARM7, HLE BIOS,
// SPU); psflib loads it and its _lib files into the ROM image. A copy of
// SPU.cpp reports channel key-ons, register stores and each scanline's
// samples (ds_spu_hook.h); the 16 channels are read every 32 samples. Each
// key-on decodes the channel's PCM8, PCM16 or IMA-ADPCM data from memory, or
// builds a PSG square or noise sample. The result is a Timeline, one pattern
// channel per SPU channel.
#include "voice_log.h"
#include "ds_spu_hook.h"

#include "psflib.h"
#include "desmume/NDSSystem.h"
#include "desmume/MMU.h"
#include "desmume/armcpu.h"
#include "desmume/SPU.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

// The DeSmuME core expects the player to define these.
volatile bool execute = false;

namespace
{
std::vector<int16_t> *wavSink = nullptr;
int SndInit(int) { return 0; }
void SndDeInit() {}
void SndUpdate(s16 *buffer, u32 samples)
{
	if(wavSink) wavSink->insert(wavSink->end(), buffer, buffer + 2 * samples);
}
u32 SndSpace() { return 1 << 20; }
void SndMute() {}
void SndUnMute() {}
void SndVolume(int) {}
SoundInterface_struct convSound = {1, "openmpt-conv", SndInit, SndDeInit, SndUpdate, SndSpace, SndMute, SndUnMute, SndVolume, nullptr, nullptr, nullptr};
}  // namespace

SoundInterface_struct *SNDCoreList[] = {&convSound, &SNDDummy, nullptr};

namespace conv
{
namespace
{
// DeSmuME mixes at the DS's own rate (DESMUME_SAMPLE_RATE, 32728.5 Hz).
constexpr uint32_t fineFrames = 32;
constexpr double timerClock = 33513982.0 / 2;  // SPU timers count at half the ARM7 clock

struct Cut
{
	std::vector<int16_t> pcm;
	int loopStart = -1;  // -1: one-shot
	uint32_t address = 0;
	int format = 0;
};

struct Recorder
{
	VoiceLog log;
	std::vector<int> cutOf;  // per note
	std::vector<Cut> cuts;
	std::map<std::tuple<std::vector<int16_t>, int, int>, int> cutIndex;
	std::vector<uint32_t> current = std::vector<uint32_t>(16);
	uint64_t samples = 0, nextFrame = fineFrames;
	FILE *text = nullptr;

	static int16_t Read8(uint32_t a) { return static_cast<int16_t>(static_cast<int8_t>(_MMU_read08<ARMCPU_ARM7, MMU_AT_DEBUG>(a)) * 256); }

	// The channel's data as SampleData decodes it (spu/sampledata.cpp), or a
	// PSG period.
	Cut Decode(int ch) const
	{
		const auto &c = SPU_core->channels[ch];
		Cut cut;
		cut.address = c.addr;
		cut.format = c.format;
		const bool loop = c.repeat == 1;
		const uint32_t loopBytes = uint32_t(c.loopstart) * 4, totalBytes = (uint32_t(c.loopstart) + c.length) * 4;
		switch(c.format)
		{
		case 0:
			for(uint32_t i = 0; i < totalBytes; ++i) cut.pcm.push_back(Read8(c.addr + i));
			if(loop) cut.loopStart = static_cast<int>(loopBytes);
			break;
		case 1:
			for(uint32_t i = 0; i < totalBytes; i += 2) cut.pcm.push_back(static_cast<int16_t>(_MMU_read16<ARMCPU_ARM7, MMU_AT_DEBUG>(c.addr + i)));
			if(loop) cut.loopStart = static_cast<int>(loopBytes / 2);
			break;
		case 2:
		{
			// IMA ADPCM: a header word (initial sample, step index), then nibbles,
			// low first. The loop restarts with the state at the loop start, so
			// one linear pass decodes it.
			static const int steps[89] = {7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
			static const int indexTable[8] = {-1, -1, -1, -1, 2, 4, 6, 8};
			int pred = static_cast<int16_t>(_MMU_read16<ARMCPU_ARM7, MMU_AT_DEBUG>(c.addr));
			int index = std::clamp<int>(_MMU_read16<ARMCPU_ARM7, MMU_AT_DEBUG>(c.addr + 2) & 0x7F, 0, 88);
			for(uint32_t i = 4; i < totalBytes; ++i)
			{
				const uint8_t data = _MMU_read08<ARMCPU_ARM7, MMU_AT_DEBUG>(c.addr + i);
				for(int n : {data & 15, data >> 4})
				{
					const int step = steps[index];
					int diff = step >> 3;
					if(n & 1) diff += step >> 2;
					if(n & 2) diff += step >> 1;
					if(n & 4) diff += step;
					pred = std::clamp(n & 8 ? pred - diff : pred + diff, -0x7FFF, 0x7FFF);
					index = std::clamp(index + indexTable[n & 7], 0, 88);
					cut.pcm.push_back(static_cast<int16_t>(pred));
				}
			}
			if(loop && loopBytes >= 4) cut.loopStart = static_cast<int>((loopBytes - 4) * 2);
			break;
		}
		default:
			if(ch < 8)
				break;  // PSG only exists on channels 8-15
			if(ch >= 14)
			{
				// Noise: the 15-bit LFSR of FetchPSGData, one output a timer step.
				uint32_t x = 0x7FFF;
				for(int i = 0; i < 32767; ++i)
				{
					const bool bit = x & 1;
					x >>= 1;
					if(bit) x ^= 0x6000;
					cut.pcm.push_back(bit ? -0x7FFF : 0x7FFF);
				}
			} else
			{
				// Square: duty (n + 1) / 8 of an 8-step period (wavedutytbl; 7 is low).
				const int duty = c.waveduty & 7;
				for(int i = 0; i < 8; ++i) cut.pcm.push_back(duty < 7 && i > 6 - duty ? 0x7FFF : -0x7FFF);
			}
			cut.loopStart = 0;
			break;
		}
		return cut;
	}

	void KeyOn(int ch)
	{
		const double time = double(samples) / DESMUME_SAMPLE_RATE;
		Cut cut = Decode(ch);
		int index = -1;
		if(!cut.pcm.empty())
		{
			auto key = std::make_tuple(cut.pcm, cut.loopStart, cut.format);
			auto [it, added] = cutIndex.try_emplace(std::move(key), static_cast<int>(cuts.size()));
			if(added) cuts.push_back(std::move(cut));
			index = it->second;
		}
		const auto &c = SPU_core->channels[ch];
		if(text) std::fprintf(text, "%.4f kon %2d addr %07X fmt %d rep %d loop %u len %u timer %04X vol %u/%u pan %u cut %d\n", time, ch, c.addr, c.format, c.repeat, c.loopstart, c.length, c.timer, c.vol, c.volumeDiv, c.pan, index);
		log.notes.push_back({ch, time, -1});
		cutOf.push_back(index);
		current[ch] = static_cast<uint32_t>(log.notes.size());
	}

	void Snapshot()
	{
		// MixL, MixR, MixLR: spumuldiv7 scales by n / 128, except 127 is 1.
		static constexpr int shift[4] = {0, 1, 2, 4};
		auto mul7 = [](int n) { return n >= 127 ? 1.0 : n / 128.0; };
		const double master = mul7(SPU_core->regs.mastervol);
		for(int ch = 0; ch < 16; ++ch)
		{
			const auto &c = SPU_core->channels[ch];
			if(!current[ch] || c.status != CHANSTAT_PLAY) continue;
			LoggedState f;
			f.note = current[ch];
			f.voice = static_cast<uint16_t>(ch);
			// Rate of the timer; a PSG sample holds one 8-step period (noise:
			// one step a sample).
			f.pitch = static_cast<float>(c.timer < 0xFFFF ? timerClock / (0x10000 - c.timer) : 0);
			const double v = mul7(c.vol) / (1 << shift[c.volumeDiv & 3]) * master;
			const int pan = c.pan & 127;
			f.left = static_cast<float>(v * (pan == 0 ? 1.0 : pan == 127 ? 0.0 : mul7(127 - pan)));
			f.right = static_cast<float>(v * (pan == 127 ? 1.0 : pan == 0 ? 0.0 : mul7(pan)));
			log.states.push_back(f);
		}
	}

	void Core(int produced)
	{
		samples += produced;
		while(samples >= nextFrame)
		{
			log.BeginFrame();
			Snapshot();
			nextFrame += fineFrames;
		}
	}
};

Recorder *recorder = nullptr;

void OnKeyOn(int ch)
{
	if(recorder) recorder->KeyOn(ch);
}
void OnStore(unsigned address)
{
	// Channel registers only (0x400-0x4FF); the rest is capture and control.
	if(recorder && (address & 0xF00) == 0x400) recorder->log.writes.push_back(double(recorder->samples) / DESMUME_SAMPLE_RATE);
}
void OnCore(int samples)
{
	if(recorder) recorder->Core(samples);
}

// psflib file access with UTF-8 paths.
void *FileOpen(void *, const char *path)
{
#ifdef _WIN32
	const int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
	std::wstring w(n > 0 ? n - 1 : 0, L'\0');
	if(n > 0) MultiByteToWideChar(CP_UTF8, 0, path, -1, w.data(), n);
	return _wfopen(w.c_str(), L"rb");
#else
	return std::fopen(path, "rb");
#endif
}
size_t FileRead(void *buffer, size_t size, size_t count, void *handle)
{
	return std::fread(buffer, size, count, static_cast<FILE *>(handle));
}
int FileSeek(void *handle, int64_t offset, int whence)
{
#ifdef _WIN32
	return _fseeki64(static_cast<FILE *>(handle), offset, whence);
#else
	return fseeko(static_cast<FILE *>(handle), offset, whence);
#endif
}
int FileClose(void *handle)
{
	return std::fclose(static_cast<FILE *>(handle));
}
long FileTell(void *handle)
{
	return std::ftell(static_cast<FILE *>(handle));
}

// XSFPlayer_2SF::Map2SFSection: (offset, size, data) into a ROM image of a
// power-of-two size plus 10 bytes.
int MapSection(void *context, const uint8_t *exe, size_t size, const uint8_t *, size_t)
{
	auto &rom = *static_cast<std::vector<uint8_t> *>(context);
	if(size < 8) return 0;
	const uint32_t offset = exe[0] | exe[1] << 8 | exe[2] << 16 | uint32_t(exe[3]) << 24;
	const uint32_t length = std::min<uint32_t>(exe[4] | exe[5] << 8 | exe[6] << 16 | uint32_t(exe[7]) << 24, static_cast<uint32_t>(size - 8));
	if(uint64_t(offset) + length > 0x10000000) return -1;
	uint32_t end = 1;
	while(end < offset + length) end <<= 1;
	if(rom.empty())
		rom.resize(end + 10, 0);
	else if(rom.size() < offset + length)
		rom.resize(offset + end + 10, 0);
	std::copy_n(exe + 8, length, rom.begin() + offset);
	return 0;
}

void Status(void *context, const char *message)
{
	*static_cast<std::string *>(context) += message;
}
}  // namespace

bool Is2sfFile(const std::string &data)
{
	return data.size() >= 16 && data.compare(0, 3, "PSF") == 0 && data[3] == 0x24;
}

Timeline Capture2sf(const std::string &data, const std::filesystem::path &input, int seconds, double tickRate)
{
	const auto tags = PsfTags(data);
	auto tag = [&](const char *name) -> std::string {
		auto it = tags.find(name);
		return it == tags.end() ? std::string() : it->second;
	};
	double length = 0, fade = 0;
	PsfLength(tags, seconds, length, fade);
	const double total = length + fade;
	if(recorder) throw std::runtime_error("The 2SF core plays one file at a time.");

	std::vector<uint8_t> rom;
	std::string status;
	const psf_file_callbacks files = {"\\/:|", nullptr, FileOpen, FileRead, FileSeek, FileClose, FileTell};
	const auto uri = input.u8string();
	if(psf_load(reinterpret_cast<const char *>(uri.c_str()), &files, 0x24, MapSection, &rom, nullptr, nullptr, 0, Status, &status) < 0 || rom.empty())
		throw std::runtime_error("Cannot load the 2SF (missing _lib file?)" + (status.empty() ? std::string() : ": " + status));

	Recorder rec;
	rec.log.voices = 16;
	rec.log.frameLength = fineFrames / DESMUME_SAMPLE_RATE;
	// Debugging aids: CONV_2SF_LOG (key-ons), CONV_2SF_VOICES (channel mask),
	// CONV_2SF_WAV (the core's render, all channels), CONV_2SF_SAMPLES.
	if(const char *path = std::getenv("CONV_2SF_LOG")) rec.text = std::fopen(path, "w");
	if(const char *mask = std::getenv("CONV_2SF_VOICES")) rec.log.keep = std::strtoull(mask, nullptr, 0);
	const char *wavPath = std::getenv("CONV_2SF_WAV");
	std::vector<int16_t> wav;

	if(NDS_Init()) throw std::runtime_error("The DS emulation failed to start.");
	struct Shutdown
	{
		Recorder &r;
		~Shutdown()
		{
			recorder = nullptr;
			conv_ds_keyon_hook = nullptr;
			conv_ds_store_hook = nullptr;
			conv_ds_core_hook = nullptr;
			wavSink = nullptr;
			MMU_unsetRom();
			NDS_DeInit();
			execute = false;
			if(r.text) std::fclose(r.text);
		}
	} shutdown{rec};
	SPU_ChangeSoundCore(1, static_cast<int>(DESMUME_SAMPLE_RATE / 59.837));
	execute = false;
	MMU_unsetRom();
	NDS_SetROM(rom.data(), static_cast<uint32_t>(rom.size() - 1));
	gameInfo.loadData(reinterpret_cast<char *>(rom.data()), static_cast<int>(rom.size() - 1));
	NDS_Reset();
	execute = true;
	const char *framesTag = std::getenv("CONV_2SF_FRAMES");
	const int frames = std::atoi(framesTag ? framesTag : tag("_frames").c_str());
	for(int i = 0; i < frames && NDS_ARM7.CPSR.bits.mode != 0; ++i) NDS_exec<false>();
	CommonSettings.rigorous_timing = true;
	CommonSettings.spu_advanced = true;
	CommonSettings.advanced_timing = true;

	recorder = &rec;
	wavSink = wavPath ? &wav : nullptr;
	conv_ds_keyon_hook = OnKeyOn;
	conv_ds_store_hook = OnStore;
	conv_ds_core_hook = OnCore;
	const uint64_t want = static_cast<uint64_t>(std::ceil(total * DESMUME_SAMPLE_RATE / fineFrames)) * fineFrames;
	for(uint64_t frame = 0; rec.samples < want && execute; ++frame)
	{
		// One frame makes about 547 samples (32728.5 Hz at 59.83 Hz); stop if the
		// SPU stalls.
		if(frame > want / 400 + 600) throw std::runtime_error("The DS emulation stopped producing sound.");
		NDS_exec<false>();
		SPU_Emulate_user();
		// Some sets corrupt a CPU's mode bits in this core (see WORKLOG).
		auto valid = [](const armcpu_t &cpu) {
			const uint32_t m = cpu.CPSR.bits.mode;
			return m == USR || m == FIQ || m == IRQ || m == SVC || m == ABT || m == UND || m == SYS;
		};
		if(!valid(NDS_ARM9) || !valid(NDS_ARM7)) throw std::runtime_error("The DS emulation crashed (invalid CPU mode).");
	}
	conv_ds_core_hook = nullptr;
	rec.log.BeginFrame();
	if(wavPath)
	{
		wav.resize(std::min<size_t>(wav.size(), want * 2));
		WriteStereoWav(wavPath, wav, static_cast<int>(std::lround(DESMUME_SAMPLE_RATE)));
	}
	if(rec.log.notes.empty()) throw std::runtime_error("The 2SF plays no SPU channels within " + std::to_string(static_cast<int>(total)) + " seconds.");

	std::vector<Sample> samples;
	std::vector<int> sampleOfCut(rec.cuts.size(), -1);
	const auto audible = rec.log.Audible(rec.log.notes.size());
	for(size_t i = 0; i < rec.log.notes.size(); ++i)
	{
		const int c = rec.cutOf[i];
		if(!audible[i] || c < 0) continue;
		if(sampleOfCut[c] < 0)
		{
			const auto &cut = rec.cuts[c];
			Sample s;
			s.pcm = cut.pcm;
			// Timeline pitch is the timer rate; PSG squares play 8 steps a
			// period, so their sample rate is the timer rate as well.
			s.rate = timerClock / 512;  // timer 0xFE00, about 32.7 kHz
			if(cut.loopStart >= 0 && cut.loopStart < static_cast<int>(cut.pcm.size()))
			{
				s.loopStart = cut.loopStart;
				s.loopEnd = static_cast<int>(cut.pcm.size());
			}
			char name[32];
			static const char *formats[] = {"PCM8", "PCM16", "ADPCM", "PSG"};
			snprintf(name, sizeof(name), "%s %07X", formats[cut.format & 3], cut.address);
			s.name = name;
			sampleOfCut[c] = static_cast<int>(samples.size());
			samples.push_back(std::move(s));
		}
		rec.log.notes[i].sample = sampleOfCut[c];
	}
	if(const char *dir = std::getenv("CONV_2SF_SAMPLES")) DumpSamples(samples, dir);
	Timeline tl = BuildVoiceTimeline(rec.log, std::move(samples), length, fade, tickRate);
	tl.title = tag("title");
	tl.author = tag("artist");
	if(tl.title.empty()) tl.title = tag("game");
	return tl;
}
}  // namespace conv
