// SSF (Saturn) and DSF (Dreamcast) input: Highly Theoretical plays the file
// (Musashi 68000 or its ARM7 with the "yam" SCSP/AICA emulation); psflib
// loads it and its _lib files. A copy of yam.c reports key-ons and slot
// register stores (ht_yam_hook.h); slots are read every 32 samples. Each
// key-on decodes the slot's sample from sound RAM up to the loop end. The
// result is a Timeline, one pattern channel per slot.
#include "voice_log.h"
#include "ht_yam_hook.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "psflib.h"
// Last: emuconfig.h defines its integer type names as macros.
#include "sega.h"
#include "satsound.h"
#include "dcsound.h"

namespace conv
{
namespace
{
constexpr double yamRate = 44100;
constexpr uint32_t fineFrames = 32;

// One decoded cut of a slot's sample, shared by key-ons that played the
// same data with the same loop.
struct Cut
{
	std::vector<int16_t> pcm;  // start to loop end
	int loopStart = 0, loopEnd = 0, loopType = 0;
	uint32_t address = 0;
};

struct Recorder
{
	void *yam = nullptr;
	int version = 1;
	int slots = 32;
	VoiceLog log;
	std::vector<int> cutOf;  // per note
	std::vector<Cut> cuts;
	std::map<std::tuple<std::vector<int16_t>, int, int, int>, int> cutIndex;
	std::vector<uint32_t> current;  // note index + 1 per slot
	std::vector<int16_t> buffer = std::vector<int16_t>(0x10000);
	size_t noise = 0, lfo = 0, fm = 0, filter = 0;
	FILE *text = nullptr;
	uint32_t seed = 1;

	uint32_t NextRandom()
	{
		seed = 1103515245 * seed + 12345;
		return seed >> 16;
	}

	void KeyOn(int slot)
	{
		conv_yam_slot s{};
		conv_yam_get_slot(yam, slot, &s);
		const double time = conv_yam_odometer(yam) / yamRate;
		Cut cut;
		cut.loopStart = s.loopstart;
		cut.loopEnd = s.loopend;
		cut.loopType = s.looptype;
		cut.address = s.sampleaddr;
		const int n = conv_yam_cut(yam, slot, buffer.data(), static_cast<int>(buffer.size()));
		cut.pcm.assign(buffer.begin(), buffer.begin() + n);
		int index = -1;
		if(n > 0)
		{
			auto key = std::make_tuple(cut.pcm, cut.loopStart, cut.loopEnd, cut.loopType);
			auto [it, added] = cutIndex.try_emplace(std::move(key), static_cast<int>(cuts.size()));
			if(added) cuts.push_back(std::move(cut));
			index = it->second;
		}
		if(text) std::fprintf(text, "%.4f kon %2d addr %06X fmt %d loop %d-%d type %d oct %X fns %03X tl %02X cut %d\n", time, slot, s.sampleaddr, s.pcms, s.loopstart, s.loopend, s.looptype, s.oct, s.fns, s.tl, index);
		log.notes.push_back({slot, time, -1});
		cutOf.push_back(index);
		current[slot] = static_cast<uint32_t>(log.notes.size());
	}

	void Snapshot()
	{
		for(int slot = 0; slot < slots; ++slot)
		{
			if(!current[slot]) continue;
			conv_yam_slot s{};
			conv_yam_get_slot(yam, slot, &s);
			if(!s.sounding) continue;
			LoggedState f;
			f.note = current[slot];
			f.voice = static_cast<uint16_t>(slot);
			f.release = s.envstate == 3;
			// Phase step (FNS + 1024) << OCT, 1 << 18 = one sample a sample.
			const int oct = (s.oct ^ 8) - 8;
			double rate = yamRate * std::ldexp((1024 + (s.fns & 0x3FF)) / 1024.0, oct);
			if(s.pcms == 2 && (s.oct ^ 8) >= 0xA) rate *= 2;  // AICA ADPCM quirk in yam.c
			// The LFO (yam.c generate_samples), when slow enough for ticks to
			// follow it: vibrato and tremolo up to 15 Hz.
			static constexpr uint32_t lfoPeriod[32] = {0x3FC00, 0x37C00, 0x2FC00, 0x27C00, 0x1FC00, 0x1BC00, 0x17C00, 0x13C00,
				0x0FC00, 0x0BC00, 0x0DC00, 0x09C00, 0x07C00, 0x06C00, 0x05C00, 0x04C00, 0x03C00, 0x03400, 0x02C00, 0x02400,
				0x01C00, 0x01800, 0x01400, 0x01000, 0x00C00, 0x00A00, 0x00800, 0x00600, 0x00400, 0x00300, 0x00200, 0x00100};
			const bool slowLfo = yamRate / lfoPeriod[s.lfof & 31] <= 15;
			const uint32_t phase = s.lfophase;
			int lfoAtt = 0;
			if((s.plfos || s.alfos) && !slowLfo) ++lfo;
			if(s.plfos && slowLfo)
			{
				uint32_t y = 0;
				switch(s.plfows)
				{
				case 0: y = phase ^ 0x80000000u; break;
				case 1: y = (phase & 0x80000000u) ? 0 : 0xFFFFFFFFu; break;
				case 2:
					y = (phase << 1) + 0x80000000u;
					if(phase >= 0x40000000u && phase < 0xC0000000u) y = ~y;
					break;
				default: y = static_cast<uint32_t>(NextRandom()) << 16; break;
				}
				rate *= 1 + std::ldexp(1.0, s.plfos - 10) * (2.0 * y / 4294967296.0 - 1);
			}
			if(s.alfos && slowLfo)
			{
				uint32_t y = 0;
				switch(s.alfows)
				{
				case 0: y = phase >> 24; break;
				case 1: y = (phase & 0x80000000u) ? 0xFF : 0; break;
				case 2:
					y = (phase >> 23) & 0xFF;
					if(phase & 0x80000000u) y ^= 0xFF;
					break;
				default: y = NextRandom() & 0xFF; break;
				}
				lfoAtt = static_cast<int>(y >> (7 - s.alfos));
			}
			f.pitch = static_cast<float>(rate);
			// Attenuation: 64 steps for 6 dB (yam.c generate_samples).
			const int att = s.attenuation + lfoAtt;
			double amp = 1;
			if(!s.voff)
				amp = att >= 0x3C0 ? 0 : ((((att & 0x3F) ^ 0x7F) + 1) / 128.0) / double(1 << (att >> 6));
			// Direct send level and pan (convert_stereo_send_level), and the
			// master volume relative to its maximum.
			auto send = [&](bool right) {
				const int sdl = s.disdl & 0xF;
				if(!sdl) return 0.0;
				static const uint8_t panL[32] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 32};
				static const uint8_t panR[32] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 32};
				const int pan = s.mono ? 0 : s.dipan & 0x1F;
				int a = (sdl ^ 0xF) + (right ? panR[pan] : panL[pan]);
				const int lin = 4 - (a & 1);
				a = (a >> 1) + 2;
				return a >= 16 ? 0.0 : lin / double(1 << a);
			};
			const int mvAtt = s.mvol ^ 0xF;
			const double master = (4 - (mvAtt & 1)) / double(1 << ((mvAtt >> 1) + 2));
			f.left = static_cast<float>(amp * send(false) * master);
			f.right = static_cast<float>(amp * send(true) * master);
			if(s.ssctl) ++noise;
			if(s.mdl) ++fm;
			if(!s.lpoff) ++filter;
			log.states.push_back(f);
		}
	}
};

void OnKeyOn(void *context, void *, int slot)
{
	static_cast<Recorder *>(context)->KeyOn(slot);
}
void OnStore(void *context, void *yam)
{
	auto *r = static_cast<Recorder *>(context);
	r->log.writes.push_back(conv_yam_odometer(yam) / yamRate);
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

struct Loader
{
	void *state = nullptr;
	uint32_t ramSize = 0;
	bool failed = false;
};

int LoadSection(void *context, const uint8_t *exe, size_t size, const uint8_t *, size_t)
{
	auto *l = static_cast<Loader *>(context);
	if(size < 5) return 0;
	// Data past the end of sound RAM would wrap around onto the vectors
	// (some SSF libraries are longer than 512 KiB); drop it like kode54's
	// players do.
	const uint32_t start = (exe[0] | exe[1] << 8 | exe[2] << 16 | uint32_t(exe[3]) << 24) & (l->ramSize - 1);
	if(start >= l->ramSize) return 0;
	size = std::min<size_t>(size, l->ramSize - start + 4);
	std::vector<uint8_t> copy(exe, exe + size);
	copy[0] = static_cast<uint8_t>(start);
	copy[1] = static_cast<uint8_t>(start >> 8);
	copy[2] = static_cast<uint8_t>(start >> 16);
	copy[3] = static_cast<uint8_t>(start >> 24);
	if(sega_upload_program(l->state, copy.data(), static_cast<uint32_t>(copy.size()))) l->failed = true;
	return 0;
}

void Status(void *context, const char *message)
{
	*static_cast<std::string *>(context) += message;
}
}  // namespace

bool IsSsfFile(const std::string &data)
{
	return data.size() >= 16 && data.compare(0, 3, "PSF") == 0 && (data[3] == 0x11 || data[3] == 0x12);
}

Timeline CaptureSsf(const std::string &data, const std::filesystem::path &input, int seconds, double tickRate)
{
	const auto tags = PsfTags(data);
	auto tag = [&](const char *name) -> std::string {
		auto it = tags.find(name);
		return it == tags.end() ? std::string() : it->second;
	};
	double length = 0, fade = 0;
	PsfLength(tags, seconds, length, fade);
	const double total = length + fade;
	const int version = data[3] == 0x11 ? 1 : 2;

	static bool initialized = false;
	if(!initialized)
	{
		if(sega_init()) throw std::runtime_error("Highly Theoretical failed to start.");
		initialized = true;
	}
	const size_t stateSize = sega_get_state_size(static_cast<uint8_t>(version));
	std::unique_ptr<uint64_t[]> stateMemory(new uint64_t[(stateSize + 7) / 8]());
	void *state = stateMemory.get();
	sega_clear_state(state, static_cast<uint8_t>(version));
	// Conversions have no DSP effects, so the debugging render leaves them out.
	sega_enable_dry(state, 1);
	sega_enable_dsp(state, 0);

	Loader loader;
	loader.state = state;
	loader.ramSize = version == 1 ? 0x80000 : 0x800000;
	std::string status;
	const psf_file_callbacks files = {"\\/:|", nullptr, FileOpen, FileRead, FileSeek, FileClose, FileTell};
	const auto uri = input.u8string();
	if(psf_load(reinterpret_cast<const char *>(uri.c_str()), &files, static_cast<uint8_t>(data[3]), LoadSection, &loader, nullptr, nullptr, 0, Status, &status) < 0 || loader.failed)
		throw std::runtime_error("Cannot load the " + std::string(version == 1 ? "SSF" : "DSF") + " (missing _lib file?)" + (status.empty() ? "" : ": " + status));

	Recorder rec;
	rec.version = version;
	rec.yam = version == 1 ? satsound_get_yam_state(sega_get_satsound_state(state)) : dcsound_get_yam_state(sega_get_dcsound_state(state));
	rec.slots = conv_yam_slots(rec.yam);
	rec.current.assign(rec.slots, 0);
	rec.log.voices = rec.slots;
	rec.log.frameLength = fineFrames / yamRate;
	// Debugging aids: CONV_SSF_LOG (key-ons), CONV_SSF_VOICES (slot mask),
	// CONV_SSF_WAV (the dry render), CONV_SSF_SAMPLES (folder for samples).
	if(const char *path = std::getenv("CONV_SSF_LOG")) rec.text = std::fopen(path, "w");
	if(const char *mask = std::getenv("CONV_SSF_VOICES")) rec.log.keep = std::strtoull(mask, nullptr, 0);
	conv_yam_mute = ~rec.log.keep;
	const char *wavPath = std::getenv("CONV_SSF_WAV");
	conv_yam_keyon_context = &rec;
	conv_yam_keyon_hook = OnKeyOn;
	conv_yam_store_hook = OnStore;
	struct Detach
	{
		Recorder &r;
		~Detach()
		{
			conv_yam_keyon_hook = nullptr;
			conv_yam_store_hook = nullptr;
			conv_yam_keyon_context = nullptr;
			conv_yam_mute = 0;
			if(r.text) std::fclose(r.text);
		}
	} detach{rec};

	std::vector<int16_t> wav, chunk(fineFrames * 2);
	const uint64_t frames = static_cast<uint64_t>(std::ceil(total * yamRate / fineFrames));
	rec.log.frameStart.reserve(frames + 1);
	for(uint64_t k = 0; k < frames; ++k)
	{
		uint32_t done = 0;
		for(int tries = 0; done < fineFrames; ++tries)
		{
			uint32_t n = fineFrames - done;
			if(sega_execute(state, 0x7FFFFFFF, chunk.data() + 2 * done, &n) < 0 || tries > 1000)
				throw std::runtime_error("The " + std::string(version == 1 ? "Saturn" : "Dreamcast") + " emulation stopped.");
			done += n;
		}
		if(wavPath) wav.insert(wav.end(), chunk.begin(), chunk.end());
		rec.log.BeginFrame();
		rec.Snapshot();
	}
	rec.log.BeginFrame();
	if(rec.text) std::fprintf(rec.text, "%zu slot register stores, PC %08X\n", rec.log.writes.size(), sega_get_pc(state));
	if(wavPath) WriteStereoWav(wavPath, wav);
	if(rec.log.notes.empty()) throw std::runtime_error("The file plays no sound chip voices within " + std::to_string(static_cast<int>(total)) + " seconds.");

	// Samples for the cuts that audible notes play. Loop types: forward,
	// backward (forward to the loop start, then the loop reversed) and
	// ping-pong; a loop start at or past the end means none.
	std::vector<Sample> samples;
	std::vector<int> sampleOfCut(rec.cuts.size(), -1);
	const auto audible = rec.log.Audible(rec.log.notes.size());
	const char *chip = version == 1 ? "SCSP" : "AICA";
	for(size_t i = 0; i < rec.log.notes.size(); ++i)
	{
		const int c = rec.cutOf[i];
		if(!audible[i] || c < 0) continue;
		if(sampleOfCut[c] < 0)
		{
			const auto &cut = rec.cuts[c];
			Sample s;
			s.pcm = cut.pcm;
			s.rate = yamRate;
			const int end = static_cast<int>(cut.pcm.size());
			if(cut.loopType != 0 && cut.loopStart >= 0 && cut.loopStart < end)
			{
				s.loopStart = cut.loopStart;
				s.loopEnd = end;
				if(cut.loopType == 2)
					std::reverse(s.pcm.begin() + cut.loopStart, s.pcm.end());
				else if(cut.loopType == 3)
					s.pingPong = true;
			}
			char name[32];
			std::snprintf(name, sizeof(name), "%s %06X", chip, cut.address);
			s.name = name;
			sampleOfCut[c] = static_cast<int>(samples.size());
			samples.push_back(std::move(s));
		}
		rec.log.notes[i].sample = sampleOfCut[c];
	}
	if(const char *dir = std::getenv("CONV_SSF_SAMPLES")) DumpSamples(samples, dir);
	Timeline tl = BuildVoiceTimeline(rec.log, std::move(samples), length, fade, tickRate);
	tl.title = tag("title");
	tl.author = tag("artist");
	if(tl.title.empty()) tl.title = tag("game");
	if(rec.noise) std::cerr << "Warning: some notes use the " << chip << " noise source; they play their sample instead.\n";
	if(rec.lfo) std::cerr << "Warning: some notes use a fast " << chip << " LFO (over 15 Hz), which is left out.\n";
	if(rec.fm) std::cerr << "Warning: some notes use SCSP FM modulation, which is left out.\n";
	if(rec.filter) std::cerr << "Warning: some notes use the AICA filter, which is left out.\n";
	return tl;
}
}  // namespace conv
