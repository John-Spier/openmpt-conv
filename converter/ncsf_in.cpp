// NCSF input: in_xsf's SSEQ player sequences the SDAT's song on its model of
// the 16 DS sound channels; psflib loads the file and its _lib files. The
// player's timer runs every 64 * 2728 ARM7 cycles (about 192 Hz); after each
// run the channels are read. A channel that was in the Start state at the
// previous run (a note-on whose registers the channel update has now applied)
// started a note on this run. The result is a Timeline, one pattern channel
// per DS channel.
#include "voice_log.h"

#include "psflib.h"
#include "SSEQPlayer/Player.h"
#include "SSEQPlayer/SDAT.h"
#include "SSEQPlayer/SSEQ.h"
#include "SSEQPlayer/SWAV.h"
#include "SSEQPlayer/common.h"
#include "SSEQPlayer/consts.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace conv
{
namespace
{
constexpr double outRate = 44100;
constexpr double timerClock = ARM7_CLOCK / 2.0;

struct Loader
{
	std::vector<uint8_t> sdat;
	uint32_t sseq = 0;
};

// XSFPlayer_NCSF::MapNCSF: the reserved section holds the song number, the
// program section an SDAT whose size is at offset 8.
int LoadSection(void *context, const uint8_t *exe, size_t size, const uint8_t *reserved, size_t reservedSize)
{
	auto &l = *static_cast<Loader *>(context);
	if(reservedSize >= 4) l.sseq = reserved[0] | reserved[1] << 8 | reserved[2] << 16 | uint32_t(reserved[3]) << 24;
	if(size >= 12)
	{
		const uint32_t sdatSize = std::min<uint32_t>(exe[8] | exe[9] << 8 | exe[10] << 16 | uint32_t(exe[11]) << 24, static_cast<uint32_t>(size));
		if(l.sdat.size() < sdatSize) l.sdat.resize(sdatSize, 0);
		std::copy_n(exe, sdatSize, l.sdat.begin());
	}
	return 0;
}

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
void Status(void *context, const char *message)
{
	*static_cast<std::string *>(context) += message;
}

double Mul7(int n)
{
	return n >= 127 ? 1.0 : n / 128.0;
}
}  // namespace

bool IsNcsfFile(const std::string &data)
{
	return data.size() >= 16 && data.compare(0, 3, "PSF") == 0 && data[3] == 0x25;
}

Timeline CaptureNcsf(const std::string &data, const std::filesystem::path &input, int seconds, double tickRate)
{
	const auto tags = PsfTags(data);
	auto tag = [&](const char *name) -> std::string {
		auto it = tags.find(name);
		return it == tags.end() ? std::string() : it->second;
	};
	double length = 0, fade = 0;
	PsfLength(tags, seconds, length, fade);
	const double total = length + fade;

	Loader loader;
	std::string status;
	const psf_file_callbacks files = {"\\/:|", nullptr, FileOpen, FileRead, FileSeek, FileClose, FileTell};
	const auto uri = input.u8string();
	if(psf_load(reinterpret_cast<const char *>(uri.c_str()), &files, 0x25, LoadSection, &loader, nullptr, nullptr, 0, Status, &status) < 0 || loader.sdat.empty())
		throw std::runtime_error("Cannot load the NCSF (missing _lib file?)" + (status.empty() ? std::string() : ": " + status));

	PseudoFile file;
	file.data = &loader.sdat;
	std::unique_ptr<SDAT> sdat;
	try
	{
		sdat = std::make_unique<SDAT>(file, loader.sseq);
	} catch(const std::exception &e)
	{
		throw std::runtime_error(std::string("The NCSF's SDAT cannot be read: ") + e.what());
	}
	auto player = std::make_unique<Player>();
	const SSEQ *song = sdat->sseq.get();
	player->allowedChannels = std::bitset<16>(sdat->player.channelMask);
	player->sseqVol = Cnv_Scale(song->info.vol);
	player->sampleRate = static_cast<std::uint32_t>(outRate);
	if(!player->Setup(song)) throw std::runtime_error("The NCSF's song cannot be started.");

	VoiceLog log;
	log.voices = 16;
	log.frameLength = SecondsPerClockCycle;
	// Debugging aids: CONV_NCSF_LOG (notes), CONV_NCSF_VOICES (channel mask,
	// also for the WAV), CONV_NCSF_WAV (the player's own mix, no
	// interpolation).
	FILE *text = nullptr;
	if(const char *path = std::getenv("CONV_NCSF_LOG")) text = std::fopen(path, "w");
	if(const char *mask = std::getenv("CONV_NCSF_VOICES")) log.keep = std::strtoull(mask, nullptr, 0);
	const char *wavPath = std::getenv("CONV_NCSF_WAV");
	std::vector<int16_t> wav;

	struct Cut
	{
		const int16_t *data = nullptr;
		uint32_t start = 0, end = 0;
		int loop = -1, format = 0, duty = 0;
	};
	std::vector<Cut> cuts;
	std::map<std::tuple<const int16_t *, uint32_t, uint32_t, int, int, int>, int> cutIndex;
	std::vector<int> cutOf;
	std::vector<uint32_t> current(16, 0);
	// Track.cpp's note-on (in Player::Run, after the channel updates) leaves a
	// channel in the Start state with the old registers; the next run's
	// Channel::Update applies the note, so that run starts it.
	std::vector<bool> starting(16, false);
	auto read = [&](size_t run) {
		const double time = run * SecondsPerClockCycle;
		for(int ch = 0; ch < 16; ++ch)
		{
			const Channel &c = player->channels[ch];
			const bool started = starting[ch];
			starting[ch] = c.state == ChannelState::Start;
			if(c.state == ChannelState::None || c.state == ChannelState::Start)
				continue;
			const auto &r = c.reg;
			const bool psg = r.format == 3;
			if(started)
			{
				Cut cut;
				cut.format = r.format;
				if(psg)
				{
					cut.duty = ch < 14 ? r.waveDuty & 7 : -1;
					cut.loop = 0;
				} else if(r.source)
				{
					cut.data = r.source->dataptr;
					cut.end = r.totalLength;
					if(r.repeatMode == 1 && r.loopStart < r.totalLength) cut.loop = static_cast<int>(r.loopStart);
				}
				int index = -1;
				if(psg ? ch >= 8 : cut.data && cut.end)
				{
					auto key = std::make_tuple(cut.data, cut.start, cut.end, cut.loop, cut.format, cut.duty);
					auto [it, added] = cutIndex.try_emplace(key, static_cast<int>(cuts.size()));
					if(added) cuts.push_back(cut);
					index = it->second;
				}
				if(text) std::fprintf(text, "%.4f kon %2d st %d fmt %d len %u loop %d timer %04X vol %u/%u pan %u cut %d\n", time, ch, static_cast<int>(c.state), r.format, r.totalLength, cut.loop, r.timer, r.volumeMul, r.volumeDiv, r.panning, index);
				log.notes.push_back({ch, time, -1});
				cutOf.push_back(index);
				current[ch] = static_cast<uint32_t>(log.notes.size());
			}
		}
	};
	auto snapshot = [&]() {
		static constexpr int shift[4] = {0, 1, 2, 4};
		for(int ch = 0; ch < 16; ++ch)
		{
			const Channel &c = player->channels[ch];
			if(!current[ch] || c.state == ChannelState::None) continue;
			const auto &r = c.reg;
			LoggedState f;
			f.note = current[ch];
			f.voice = static_cast<uint16_t>(ch);
			f.release = c.state == ChannelState::Release;
			f.pitch = static_cast<float>(r.timer < 0xFFFF ? timerClock / (0x10000 - r.timer) : 0);
			// XSFPlayer_NCSF::GenerateSamples: muldiv7 by volume and panning.
			const double v = Mul7(r.volumeMul) / (1 << shift[r.volumeDiv & 3]);
			f.left = static_cast<float>(v * Mul7(127 - r.panning));
			f.right = static_cast<float>(v * Mul7(r.panning));
			log.states.push_back(f);
		}
	};

	// The first run happens at time 0, when the song is set up. The state
	// after run k is valid until run k + 1, which ends snapshot k.
	player->Timer();
	read(0);
	const size_t runs = static_cast<size_t>(std::ceil(total / SecondsPerClockCycle));
	double untilRun = SecondsPerClockCycle, clock = 0;
	size_t run = 0;
	while(run < runs)
	{
		if(wavPath)
		{
			// The player's mix (no interpolation) up to the next run.
			while(clock < untilRun)
			{
				int32_t left = 0, right = 0;
				for(int ch = 0; ch < 16; ++ch)
				{
					Channel &c = player->channels[ch];
					if(c.state <= ChannelState::None) continue;
					int32_t s = c.GenerateSample();
					c.IncrementSample();
					if(!(log.keep >> ch & 1)) continue;
					const uint8_t datashift = c.reg.volumeDiv == 3 ? 4 : c.reg.volumeDiv;
					s = muldiv7(s, c.reg.volumeMul) >> datashift;
					left += muldiv7(s, 127 - c.reg.panning);
					right += muldiv7(s, c.reg.panning);
				}
				wav.push_back(static_cast<int16_t>(std::clamp(left, -32768, 32767)));
				wav.push_back(static_cast<int16_t>(std::clamp(right, -32768, 32767)));
				clock += 1 / outRate;
			}
		} else
		{
			// Without audio, advance the sample positions so one-shot samples
			// end on time: a run's worth of samples at once.
			const int count = static_cast<int>(std::floor((untilRun - clock) * outRate));
			for(int ch = 0; ch < 16; ++ch)
			{
				Channel &c = player->channels[ch];
				for(int i = 0; i < count && c.state > ChannelState::None; ++i) c.IncrementSample();
			}
			clock += count / outRate;
		}
		player->Timer();
		++run;
		untilRun += SecondsPerClockCycle;
		read(run);
		log.BeginFrame();
		snapshot();
	}
	log.BeginFrame();
	if(text) std::fclose(text);
	if(wavPath) WriteStereoWav(wavPath, wav);
	if(log.notes.empty()) throw std::runtime_error("The NCSF plays no notes within " + std::to_string(static_cast<int>(total)) + " seconds.");

	std::vector<Sample> samples;
	std::vector<int> sampleOfCut(cuts.size(), -1);
	const auto audible = log.Audible(log.notes.size());
	for(size_t i = 0; i < log.notes.size(); ++i)
	{
		const int c = cutOf[i];
		if(!audible[i] || c < 0) continue;
		if(sampleOfCut[c] < 0)
		{
			const auto &cut = cuts[c];
			Sample s;
			if(cut.format == 3)
			{
				if(cut.duty < 0)
				{
					uint32_t x = 0x7FFF;
					for(int n = 0; n < 32767; ++n)
					{
						const bool bit = x & 1;
						x >>= 1;
						if(bit) x ^= 0x6000;
						s.pcm.push_back(bit ? -0x7FFF : 0x7FFF);
					}
				} else
					for(int n = 0; n < 8; ++n) s.pcm.push_back(cut.duty < 7 && n > 6 - cut.duty ? 0x7FFF : -0x7FFF);
				s.loopStart = 0;
				s.loopEnd = static_cast<int>(s.pcm.size());
				s.name = cut.duty < 0 ? "Noise" : "PSG duty " + std::to_string(cut.duty + 1) + "/8";
			} else
			{
				s.pcm.assign(cut.data + cut.start, cut.data + cut.end);
				if(cut.loop >= 0)
				{
					s.loopStart = cut.loop;
					s.loopEnd = static_cast<int>(s.pcm.size());
				}
				static const char *formats[] = {"PCM8", "PCM16", "ADPCM"};
				s.name = std::string("SWAV ") + formats[std::min(cut.format, 2)] + " " + std::to_string(c);
			}
			s.rate = timerClock / 512;  // timer 0xFE00, about 32.7 kHz
			sampleOfCut[c] = static_cast<int>(samples.size());
			samples.push_back(std::move(s));
		}
		log.notes[i].sample = sampleOfCut[c];
	}
	// The player's writes all happen on its timer runs; one run a tick.
	for(size_t k = 0; k < runs; ++k) log.writes.push_back(k * SecondsPerClockCycle);
	Timeline tl = BuildVoiceTimeline(log, std::move(samples), length, fade, tickRate);
	tl.title = tag("title");
	tl.author = tag("artist");
	if(tl.title.empty()) tl.title = tag("game");
	return tl;
}
}  // namespace conv
