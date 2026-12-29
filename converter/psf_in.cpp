// PSF and PSF2 input: PSF SPU Player's core (Audio Overload's PS1/IOP HLE with
// the PeOPS SPU and SPU2) plays the file. Every SPU register write and a voice
// snapshot every 32 samples are recorded. The samples each key-on plays are
// cut from SPU RAM as ADPCM blocks and decoded. The result is a Timeline, one
// pattern channel per SPU voice, with the hardware envelope in the volume.
#include "voice_log.h"

#include "psf2_provider_imported.h"
#include "spu2log_audacious_hooks.h"
#include "spd_psf.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

// Audio Overload's PSF engines (psx_hw.cc, peops/spu.cc, peops2/spu.cc).
void psx_hw_slice(void);
void psx_hw_frame(void);
void ps2_hw_slice(void);
void ps2_hw_frame(void);
int SPUasync(uint32_t cycles, void (*update)(const void *, int));
void SPU2async(void (*update)(const void *, int));

namespace conv
{
namespace
{
constexpr double spuRate = 44100;
constexpr uint32_t fineFrames = 32;  // samples between voice snapshots

// One raw copy of ADPCM blocks from SPU RAM, shared by the key-ons that
// played the same bytes.
struct Blob
{
	std::string bytes;
	uint32_t address = 0;  // byte address of the first use
};

struct Note
{
	int voice = 0;
	double time = 0;
	int blob = -1;           // blocks from the start address to the end flag
	uint32_t start = 0;      // byte address
	int64_t loopAtKeyOn = -1;  // the voice's loop address when keyed on
	int64_t loopWritten = -1;  // loop address the driver wrote after key-on
	double firstPassEnd = 1e9; // when the voice first reaches the end block
	uint16_t pitchAtKeyOn = 0;
	bool cut = false;          // RAM has been read
	int loopBlob = -1;       // blocks at the loop address when it lies outside the sample
	int sample = -1;         // Timeline sample
};

struct Capture
{
	int version = 1;
	int voices = 24;
	Psf2CoreBridge *core = nullptr;
	double now = 0;
	std::vector<uint16_t> volL, volR, pitch;
	std::vector<uint32_t> ssa, lsa;  // byte addresses from the registers
	std::array<uint16_t, 2> mvol{0x3FFF, 0x3FFF};
	std::vector<uint32_t> current;   // note index + 1 per voice
	std::vector<Note> notes;
	std::deque<Blob> blobs;  // references stay valid while copies are added
	std::unordered_map<std::string, int> blobIndex;
	VoiceLog vlog;
	size_t noise = 0, pmod = 0;  // snapshots of voices using them
	std::vector<uint8_t> ram;
	// Snapshot routing: 0 ignore (the provider's own), 1 fine frame, 2 loop
	// addresses at key-on.
	int snapshotMode = 0;
	std::vector<int64_t> loopNow;
	std::vector<uint32_t> lastLogged;
	FILE *log = nullptr;

	uint16_t Effective(uint16_t raw) const
	{
		// PeOPS: no sweeps (a fixed level), phase inversion keeps the magnitude.
		int v = raw;
		if(v & 0x8000)
		{
			const int inc = (v & 0x2000) ? -1 : 1;
			if(v & 0x1000) v ^= 0xFFFF;
			v = ((v & 0x7F) + 1) / 2;
			v += v / (2 * inc);
			v = (v * 128) & 0x3FFF;
			return static_cast<uint16_t>(std::abs(v));
		}
		if(v & 0x4000) return static_cast<uint16_t>(version == 1 ? 0x4000 - (v & 0x3FFF) : 0x3FFF - (v & 0x3FFF));
		return static_cast<uint16_t>(v & 0x3FFF);
	}

	int CopyBlocks(uint32_t byteAddr, uint32_t *endFlags)
	{
		// The provider takes PS1 addresses in 8-byte units, PS2 in halfwords.
		const uint32_t unit = version == 1 ? 8 : 2;
		if(byteAddr == 0 || byteAddr % unit) return -1;
		uint32_t loopOffset = 0;
		const uint32_t len = psf2log_copy_imported_sample(core, byteAddr / unit, 0, ram.data(), static_cast<uint32_t>(ram.size()), &loopOffset, endFlags);
		if(!len) return -1;
		std::string bytes(reinterpret_cast<const char *>(ram.data()), std::min<size_t>(len, ram.size()));
		auto [it, added] = blobIndex.try_emplace(bytes, static_cast<int>(blobs.size()));
		if(added)
		{
			if(log)
			{
				std::fprintf(log, "blob %d at %05X, %zu blocks, flags:", static_cast<int>(blobs.size()), byteAddr, bytes.size() / 16);
				for(size_t i = 0; i + 16 <= bytes.size(); i += 16)
					if(bytes[i + 1]) std::fprintf(log, " %zu=%X", i / 16, bytes[i + 1] & 0xFF);
				std::fprintf(log, "\n");
			}
			blobs.push_back({std::move(bytes), byteAddr});
		}
		return it->second;
	}

	void KeyOn(int v)
	{
		Note n;
		n.voice = v;
		n.time = now;
		n.start = ssa[v];
		n.pitchAtKeyOn = pitch[v];
		notes.push_back(n);
		current[v] = static_cast<uint32_t>(notes.size());
		// The core runs a little of the program while it opens the file;
		// those notes read RAM once it is open.
		if(core) Cut(notes.back());
	}

	// Copy the note's blocks from SPU RAM.
	void Cut(Note &n)
	{
		n.cut = true;
		uint32_t flags = 0;
		n.blob = CopyBlocks(n.start, &flags);
		n.loopAtKeyOn = loopNow[n.voice];
		if(n.blob < 0)
		{
			if(log) std::fprintf(log, "%.4f kon %2d start %05X: no sample\n", n.time, n.voice, n.start);
			return;
		}
		// When the voice reaches the end block for the first time (with the
		// pitch set at key-on), plus a millisecond.
		const double rate = spuRate * std::max<int>(1, n.pitchAtKeyOn ? n.pitchAtKeyOn : 0x1000) / 4096.0;
		n.firstPassEnd = n.time + (blobs[n.blob].bytes.size() / 16) * 28 / rate + 0.001;
		if(log) std::fprintf(log, "%.4f kon %2d start %05X len %zu loop %05llX\n", n.time, n.voice, n.start, blobs[n.blob].bytes.size(), static_cast<long long>(n.loopAtKeyOn));
	}
	void KeyOns(int firstVoice, uint16_t bits)
	{
		if(!bits) return;
		// The voices' current loop addresses decide samples without a loop
		// start flag.
		snapshotMode = 2;
		psf2log_emit_imported_snapshot(core);
		snapshotMode = 0;
		for(int b = 0; b < 16; ++b)
			if(bits & (1u << b)) KeyOn(firstVoice + b);
	}

	void LoopWrite(int v)
	{
		// A loop address written while the note's first pass plays replaces
		// the block flags. Later writes usually prepare the voice's next note.
		if(!current[v]) return;
		auto &n = notes[current[v] - 1];
		if(now <= n.firstPassEnd) n.loopWritten = lsa[v];
	}

	void Write(uint64_t pos, uint32_t address, uint16_t value)
	{
		now = double(pos) / spuRate;
		if(version == 1)
		{
			if(address < 0x1F801C00 || address > 0x1F801DFF) return;
			const uint32_t r = address - 0x1F801C00;
			// Voice and key registers set the tick rate; transfers do not.
			if(r < 0x190) vlog.writes.push_back(now);
			if(r < 0x180)
			{
				const int v = r >> 4;
				switch(r & 0xF)
				{
				case 0x0: volL[v] = value; break;
				case 0x2: volR[v] = value; break;
				case 0x4: pitch[v] = value; break;
				case 0x6: ssa[v] = uint32_t(value) * 8; break;
				case 0xE:
					lsa[v] = uint32_t(value) * 8;
					LoopWrite(v);
					break;
				}
			} else if(r == 0x180 || r == 0x182)
				mvol[(r - 0x180) / 2] = value;
			else if(r == 0x188)
				KeyOns(0, value);
			else if(r == 0x18A)
				KeyOns(16, value & 0xFF);
			return;
		}
		if(address < 0xBF900000 || address > 0xBF9007FF) return;
		const uint32_t r = address & 0x7FF;
		const int core = r >= 0x400 ? 1 : 0;
		const uint32_t c = r & 0x3FF;
		if(c < 0x180 || (c >= 0x1A0 && c < 0x1A8) || (c >= 0x1C0 && c < 0x2E0)) vlog.writes.push_back(now);
		if(c < 0x180)
		{
			const int v = core * 24 + (c >> 4);
			switch(c & 0xF)
			{
			case 0x0: volL[v] = value; break;
			case 0x2: volR[v] = value; break;
			case 0x4: pitch[v] = value; break;
			}
		} else if(c >= 0x1C0 && c < 0x2E0)
		{
			const int v = core * 24 + (c - 0x1C0) / 12;
			switch((c - 0x1C0) % 12)
			{
			case 0: ssa[v] = (ssa[v] & 0x1FFFF) | (uint32_t(value & 0xF) << 17); break;
			case 2: ssa[v] = (ssa[v] & 0x1E0000) | (uint32_t(value) << 1); break;
			case 4:
				lsa[v] = (lsa[v] & 0x1FFFF) | (uint32_t(value & 0xF) << 17);
				LoopWrite(v);
				break;
			case 6:
				lsa[v] = (lsa[v] & 0x1E0000) | (uint32_t(value) << 1);
				LoopWrite(v);
				break;
			}
		} else if(c == 0x1A0)
			KeyOns(core * 24, value);  // the provider passes only voices it started
		else if(c == 0x1A2)
			KeyOns(core * 24 + 16, value & 0xFF);
	}

	void Snapshot(const Spu2LogVoiceSnapshot &s)
	{
		const int v = s.core * 24 + s.voice;
		if(v >= voices) return;
		const uint32_t unit = version == 1 ? 8 : 2;
		if(snapshotMode == 2)
		{
			loopNow[v] = s.lsa ? int64_t(s.lsa) * unit : -1;
			return;
		}
		if(snapshotMode != 1 || !s.active || !current[v]) return;
		LoggedState f;
		f.note = current[v];
		f.voice = static_cast<uint16_t>(v);
		f.pitch = static_cast<float>(spuRate * s.pitch / 4096.0);
		const uint16_t l = Effective(volL[v]), r = Effective(volR[v]);
		// The PS1 core scales the mix by the master volume; PeOPS2 has none.
		const double master = version == 1 ? std::max(Effective(mvol[0]), Effective(mvol[1])) / 16383.0 : 1;
		const double gain = s.envx / 32767.0 * master / 16383.0;
		f.left = static_cast<float>(gain * l);
		f.right = static_cast<float>(gain * r);
		f.release = (s.flags & SPU2LOG_VOICE_RELEASE) != 0;
		if(s.flags & SPU2LOG_VOICE_NOISE) ++noise;
		if(s.flags & SPU2LOG_VOICE_PMOD) ++pmod;
		if(log && (lastLogged.size() != size_t(voices) || lastLogged[v] != f.note))
		{
			lastLogged.resize(voices);
			lastLogged[v] = f.note;
			std::fprintf(log, "%.4f snap %2d note %u pitch %04X env %04X vol %04X/%04X flags %X ssa %05X\n", now, v, f.note, s.pitch, s.envx, l, r, s.flags, s.ssa * unit);
		}
		vlog.states.push_back(f);
	}
};

Capture *active = nullptr;
std::vector<int16_t> *audioSink = nullptr;

void OnAudio(const void *data, int bytes)
{
	if(!audioSink || !data || bytes <= 0) return;
	const auto *s = static_cast<const int16_t *>(data);
	audioSink->insert(audioSink->end(), s, s + bytes / 2);
}

Spu2LogResult OnWrite(void *user, uint64_t pos, uint32_t address, uint16_t value)
{
	static_cast<Capture *>(user)->Write(pos, address, value);
	return SPU2LOG_OK;
}
Spu2LogResult OnVoice(void *user, uint64_t, const Spu2LogVoiceSnapshot *s)
{
	if(s) static_cast<Capture *>(user)->Snapshot(*s);
	return SPU2LOG_OK;
}
Spu2LogResult OnCore(void *, uint64_t, const Spu2LogCoreSnapshot *)
{
	return SPU2LOG_OK;
}

// SPU ADPCM, decoded as PeOPS does (unclipped history).
struct Decoder
{
	int s1 = 0, s2 = 0;
	void Block(const uint8_t *b, std::vector<int16_t> &out)
	{
		static constexpr int f[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};
		const int shift = b[0] & 0xF;
		const int filter = std::min(4, b[0] >> 4);
		for(int i = 0; i < 28; ++i)
		{
			const int nibble = (b[2 + i / 2] >> ((i & 1) * 4)) & 0xF;
			int s = (nibble << 12);
			if(s & 0x8000) s |= ~0xFFFF;
			int fa = (s >> shift) + ((s1 * f[filter][0]) >> 6) + ((s2 * f[filter][1]) >> 6);
			s2 = s1;
			s1 = fa;
			out.push_back(static_cast<int16_t>(std::clamp(fa, -32768, 32767)));
		}
	}
};

std::string AnsiPath(const std::filesystem::path &p)
{
#ifdef _WIN32
	// The core opens files with fopen; use the short name for paths outside
	// the ANSI code page.
	const std::wstring w = p.wstring();
	BOOL lossy = FALSE;
	const int n = WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, w.c_str(), -1, nullptr, 0, nullptr, &lossy);
	if(n > 0 && !lossy)
	{
		std::string s(n - 1, '\0');
		WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, w.c_str(), -1, s.data(), n, nullptr, nullptr);
		return s;
	}
	std::wstring shortName(GetShortPathNameW(w.c_str(), nullptr, 0), L'\0');
	if(!shortName.empty() && GetShortPathNameW(w.c_str(), shortName.data(), static_cast<DWORD>(shortName.size())))
	{
		shortName.resize(wcslen(shortName.c_str()));
		return std::filesystem::path(shortName).string();
	}
	throw std::runtime_error("The PSF core cannot open this path; rename the file or its folder to ASCII characters.");
#else
	return p.string();
#endif
}

}  // namespace

bool IsPsfFile(const std::string &data)
{
	return data.size() >= 16 && data.compare(0, 3, "PSF") == 0 && (data[3] == 1 || data[3] == 2);
}

Timeline CapturePsf(const std::string &data, const std::filesystem::path &input, int seconds, double tickRate)
{
	const auto tags = PsfTags(data);
	auto tag = [&](const char *name) -> std::string {
		auto it = tags.find(name);
		return it == tags.end() ? std::string() : it->second;
	};
	double length = 0, fade = 0;
	PsfLength(tags, seconds, length, fade);
	const double total = length + fade;

	Capture cap;
	cap.version = data[3];
	cap.voices = cap.version == 1 ? 24 : 48;
	for(auto *v : {&cap.volL, &cap.volR, &cap.pitch}) v->assign(cap.voices, 0);
	cap.ssa.assign(cap.voices, 0);
	cap.lsa.assign(cap.voices, 0);
	cap.current.assign(cap.voices, 0);
	cap.loopNow.assign(cap.voices, -1);
	cap.ram.resize(cap.version == 1 ? 0x80000 : 0x200000);
	const char *logPath = std::getenv("CONV_PSF_LOG");
	if(logPath) cap.log = std::fopen(logPath, "w");
	const char *wavPath = std::getenv("CONV_PSF_WAV");
	// Debugging aid: CONV_PSF_VOICES=mask keeps only those voices (core 0 in
	// the low 24 bits).
	const char *voiceMask = std::getenv("CONV_PSF_VOICES");
	const uint64_t keep = voiceMask ? std::strtoull(voiceMask, nullptr, 0) : ~uint64_t(0);

	if(active) throw std::runtime_error("The PSF core plays one file at a time.");
	const Psf2CoreProvider *provider = psf2log_get_imported_provider();
	Psf2CoreCallbacks callbacks{};
	callbacks.user = &cap;
	callbacks.spu2_write16 = OnWrite;
	callbacks.voice_snapshot = OnVoice;
	callbacks.core_snapshot = OnCore;
	// The conversion has no reverb, so the debugging render leaves it out too.
	psf2log_set_imported_reverb_enabled(0);
	psf2log_set_imported_text_log_enabled(0);
	psf2log_set_imported_voice_mute_masks_immediate(~uint32_t(keep) & 0xFFFFFF, ~uint32_t(keep >> 24) & 0xFFFFFF);
	if(provider->open(&cap.core, AnsiPath(input).c_str(), 44100, &callbacks) != PSF2_CORE_BRIDGE_OK)
		throw std::runtime_error("The PSF core cannot play this file (missing _lib file?).");
	active = &cap;
	struct Close
	{
		const Psf2CoreProvider *p;
		Capture &c;
		~Close()
		{
			p->close(c.core);
			active = nullptr;
			if(c.log) std::fclose(c.log);
		}
	} closer{provider, cap};
	if(std::any_of(cap.notes.begin(), cap.notes.end(), [](const Note &n) { return !n.cut; }))
	{
		cap.snapshotMode = 2;
		psf2log_emit_imported_snapshot(cap.core);
		cap.snapshotMode = 0;
		for(auto &n : cap.notes)
			if(!n.cut) cap.Cut(n);
	}

	std::vector<int16_t> wav;
	audioSink = wavPath ? &wav : nullptr;
	// The engines' own loop (eng_psf.cc, eng_psf2.cc): 735 CPU slices and SPU
	// samples per 60 Hz frame. The provider's render() keeps only the frames a
	// call asks for, so it cannot step in small pieces.
	auto &vlog = cap.vlog;
	vlog.voices = cap.voices;
	vlog.keep = keep;
	vlog.frameLength = fineFrames / spuRate;
	const uint64_t samples = static_cast<uint64_t>(std::ceil(total * spuRate / fineFrames)) * fineFrames;
	vlog.frameStart.reserve(samples / fineFrames + 1);
	uint32_t slice = 0;
	for(uint64_t n = 0; n < samples; ++n)
	{
		spu2log_audacious_set_sample_pos(n);
		if(cap.version == 1)
		{
			psx_hw_slice();
			SPUasync(384, OnAudio);
		} else
		{
			SPU2async(OnAudio);
			ps2_hw_slice();
		}
		if(++slice == 735)
		{
			slice = 0;
			if(cap.version == 1)
				psx_hw_frame();
			else
				ps2_hw_frame();
		}
		if((n + 1) % fineFrames == 0)
		{
			vlog.BeginFrame();
			cap.now = double(n + 1) / spuRate;
			cap.snapshotMode = 1;
			psf2log_emit_imported_snapshot(cap.core);
			cap.snapshotMode = 0;
		}
	}
	vlog.BeginFrame();
	audioSink = nullptr;
	if(wavPath) WriteStereoWav(wavPath, wav);
	if(cap.notes.empty()) throw std::runtime_error("The PSF plays no SPU voices within " + std::to_string(static_cast<int>(total)) + " seconds.");

	// Samples: the blocks from the start address to the end flag. A repeat
	// flag on the last block loops to the last loop start flag, else to the
	// voice's loop address (written by the driver or left from earlier
	// notes). Loops outside the sample append the blocks found there.
	// Drivers key voices on at zero volume to reset them; such notes need
	// no sample.
	std::vector<Sample> samplesOut;
	std::map<std::tuple<int, int, int>, int> sampleOf;  // blob, loop block, loop blob
	const auto audible = vlog.Audible(cap.notes.size());
	for(size_t i = 0; i < cap.notes.size(); ++i)
	{
		auto &n = cap.notes[i];
		if(!audible[i] || n.blob < 0) continue;
		const auto &b = cap.blobs[n.blob].bytes;
		const int blocks = static_cast<int>(b.size() / 16);
		int lastStart = -1;
		for(int q = 0; q < blocks; ++q)
			if(b[q * 16 + 1] & 4) lastStart = q;
		const int endFlags = blocks ? b[(blocks - 1) * 16 + 1] : 0;
		int loopBlock = -1, loopBlob = -1;
		if((endFlags & 3) == 3)
		{
			const int64_t target = n.loopWritten >= 0 ? n.loopWritten : lastStart >= 0 ? int64_t(n.start) + lastStart * 16 : n.loopAtKeyOn;
			if(target >= n.start && target < int64_t(n.start) + blocks * 16 && (target - n.start) % 16 == 0)
				loopBlock = static_cast<int>((target - n.start) / 16);
			else if(target > 0)
			{
				// The RAM may have changed since; this copy is taken now.
				uint32_t flags = 0;
				loopBlob = cap.CopyBlocks(static_cast<uint32_t>(target), &flags);
			}
		}
		const auto key = std::make_tuple(n.blob, loopBlock, loopBlob);
		if(auto it = sampleOf.find(key); it != sampleOf.end())
		{
			n.sample = it->second;
			continue;
		}
		Sample s;
		Decoder dec;
		for(int q = 0; q < blocks; ++q) dec.Block(reinterpret_cast<const uint8_t *>(b.data()) + q * 16, s.pcm);
		if(loopBlock >= 0)
		{
			s.loopStart = loopBlock * 28;
			s.loopEnd = static_cast<int>(s.pcm.size());
		} else if(loopBlob >= 0)
		{
			const auto &l = cap.blobs[loopBlob].bytes;
			s.loopStart = static_cast<int>(s.pcm.size());
			for(size_t q = 0; q + 16 <= l.size(); q += 16) dec.Block(reinterpret_cast<const uint8_t *>(l.data()) + q, s.pcm);
			s.loopEnd = static_cast<int>(s.pcm.size());
		}
		// A silent block that loops on itself ends many one-shot samples.
		if(s.loopEnd > s.loopStart && std::all_of(s.pcm.begin() + s.loopStart, s.pcm.end(), [](int16_t x) { return std::abs(x) < 4; }))
		{
			s.pcm.resize(std::max(1, s.loopStart));
			s.loopStart = s.loopEnd = -1;
		}
		s.rate = spuRate;  // pitch 0x1000
		char name[32];
		std::snprintf(name, sizeof(name), "SPU %05X", cap.blobs[n.blob].address);
		s.name = name;
		n.sample = sampleOf[key] = static_cast<int>(samplesOut.size());
		samplesOut.push_back(std::move(s));
	}
	if(const char *dir = std::getenv("CONV_PSF_SAMPLES")) DumpSamples(samplesOut, dir);
	for(const auto &n : cap.notes) vlog.notes.push_back({n.voice, n.time, n.sample});

	Timeline tl = BuildVoiceTimeline(vlog, std::move(samplesOut), length, fade, tickRate);
	tl.title = tag("title");
	tl.author = tag("artist");
	if(tl.title.empty()) tl.title = tag("game");
	if(cap.noise) std::cerr << "Warning: some notes use the SPU noise generator; they play their sample instead.\n";
	if(cap.pmod) std::cerr << "Warning: some notes use SPU pitch modulation, which is left out.\n";
	return tl;
}

std::string PsfToSpd(const std::filesystem::path &input, double tickRate, int seconds)
{
	unsigned char *data = nullptr;
	size_t size = 0;
	if(!conv_psf_to_spd(AnsiPath(input).c_str(), tickRate, seconds, &data, &size))
		throw std::runtime_error("PSF SPU Player's converter cannot record this PSF (a PS1 PSF, with its psflib next to it).");
	std::string out(reinterpret_cast<const char *>(data), size);
	conv_psf_spd_free(data);
	return out;
}
}  // namespace conv
