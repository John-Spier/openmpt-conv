// USF input: lazyusf2 runs the game's code (ROM pieces and a save state) on
// Mupen64Plus's R4300 with the RSP's audio lists run high level. The N64 has
// no sound chip: the RSP mixes every voice in software into one stereo
// stream. So the conversion holds the recording, left and right as two long
// samples on two channels, at the Audio Interface's rate.
#include "voice_log.h"

#include "psflib.h"
#include "usf/usf.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace conv
{
namespace
{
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
	void *state = nullptr;
	bool compare = false, fifoFull = false;
};

// The ROM and save state are in each file's reserved section.
int LoadSection(void *context, const uint8_t *, size_t, const uint8_t *reserved, size_t reservedSize)
{
	auto &loader = *static_cast<Loader *>(context);
	if(reserved && reservedSize && usf_upload_section(loader.state, reserved, reservedSize) < 0) return -1;
	return 0;
}

int Info(void *context, const char *name, const char *value)
{
	auto &loader = *static_cast<Loader *>(context);
	auto is = [&](const char *key) {
		for(size_t i = 0;; ++i)
		{
			const char a = static_cast<char>(std::tolower(static_cast<unsigned char>(name[i])));
			if(a != key[i]) return false;
			if(!a) return true;
		}
	};
	if(is("_enablecompare") && *value) loader.compare = true;
	if(is("_enablefifofull") && *value) loader.fifoFull = true;
	return 0;
}

void Status(void *context, const char *message)
{
	*static_cast<std::string *>(context) += message;
}
}  // namespace

bool IsUsfFile(const std::string &data)
{
	return data.size() >= 16 && data.compare(0, 3, "PSF") == 0 && data[3] == 0x21;
}

Timeline CaptureUsf(const std::string &data, const std::filesystem::path &input, int seconds, double tickRate)
{
	const auto tags = PsfTags(data);
	auto tag = [&](const char *name) -> std::string {
		auto it = tags.find(name);
		return it == tags.end() ? std::string() : it->second;
	};
	double length = 0, fade = 0;
	PsfLength(tags, seconds, length, fade);
	const double total = length + fade;

	std::unique_ptr<uint8_t[]> state(new uint8_t[usf_get_state_size()]);
	usf_clear(state.get());
	struct Shutdown
	{
		void *state;
		bool started = false;
		~Shutdown()
		{
			if(started) usf_shutdown(state);
		}
	} shutdown{state.get()};
	Loader loader;
	loader.state = state.get();
	std::string status;
	const psf_file_callbacks files = {"\\/:|", nullptr, FileOpen, FileRead, FileSeek, FileClose, FileTell};
	const auto uri = input.u8string();
	if(psf_load(reinterpret_cast<const char *>(uri.c_str()), &files, 0x21, LoadSection, &loader, Info, &loader, 1, Status, &status) <= 0)
		throw std::runtime_error("Cannot load the USF (missing _lib file?)" + (status.empty() ? std::string() : ": " + status));
	usf_set_compare(state.get(), loader.compare);
	usf_set_fifo_full(state.get(), loader.fifoFull);
	usf_set_hle_audio(state.get(), 1);

	// The first block gives the Audio Interface's rate.
	int32_t rate = 0;
	shutdown.started = true;
	if(const char *error = usf_render(state.get(), nullptr, 0, &rate)) throw std::runtime_error(std::string("The N64 emulation failed: ") + error);
	if(rate <= 0) throw std::runtime_error("The N64 emulation reports no sample rate.");
	const auto want = static_cast<size_t>(std::ceil(total * rate));
	std::vector<int16_t> left, right;
	left.reserve(want);
	right.reserve(want);
	std::vector<int16_t> block(2048 * 2);
	while(left.size() < want)
	{
		int32_t blockRate = rate;
		const size_t count = std::min<size_t>(2048, want - left.size());
		if(const char *error = usf_render(state.get(), block.data(), count, &blockRate)) throw std::runtime_error(std::string("The N64 emulation failed: ") + error);
		if(blockRate == rate || blockRate <= 0)
		{
			for(size_t i = 0; i < count; ++i)
			{
				left.push_back(block[i * 2]);
				right.push_back(block[i * 2 + 1]);
			}
			continue;
		}
		// The game changed the rate: resample the block to the first one.
		const auto n = static_cast<size_t>(count * static_cast<double>(rate) / blockRate);
		for(size_t i = 0; i < n && left.size() < want; ++i)
		{
			const size_t k = std::min(count - 1, static_cast<size_t>(i * static_cast<double>(blockRate) / rate));
			left.push_back(block[k * 2]);
			right.push_back(block[k * 2 + 1]);
		}
	}
	if(const char *wavPath = std::getenv("CONV_USF_WAV"))
	{
		std::vector<int16_t> wav(left.size() * 2);
		for(size_t i = 0; i < left.size(); ++i)
		{
			wav[i * 2] = left[i];
			wav[i * 2 + 1] = right[i];
		}
		WriteStereoWav(wavPath, wav, rate);
	}
	auto silent = [](const std::vector<int16_t> &pcm) { return std::all_of(pcm.begin(), pcm.end(), [](int16_t s) { return std::abs(s) < 4; }); };
	if(silent(left) && silent(right)) throw std::runtime_error("The USF plays nothing within " + std::to_string(static_cast<int>(total)) + " seconds.");

	// Two voices, one note each from the start; the recording is the sample.
	VoiceLog log;
	log.voices = 2;
	log.frameLength = 0.01;
	if(const char *mask = std::getenv("CONV_USF_VOICES")) log.keep = std::strtoull(mask, nullptr, 0);
	log.notes.push_back({0, 0, 0});
	log.notes.push_back({1, 0, 1});
	const auto frames = static_cast<size_t>(std::ceil(left.size() / static_cast<double>(rate) / log.frameLength));
	for(size_t k = 0; k < frames; ++k)
	{
		log.BeginFrame();
		for(uint16_t v = 0; v < 2; ++v)
		{
			if(!(log.keep >> v & 1)) continue;
			LoggedState s;
			s.note = v + 1u;
			s.voice = v;
			s.pitch = static_cast<float>(rate);
			(v ? s.right : s.left) = 1;
			log.states.push_back(s);
		}
	}
	log.BeginFrame();
	std::vector<Sample> samples(2);
	samples[0].name = "N64 left";
	samples[1].name = "N64 right";
	samples[0].pcm = std::move(left);
	samples[1].pcm = std::move(right);
	samples[0].rate = samples[1].rate = rate;
	std::fprintf(stderr, "The N64 mixes its voices in software (RSP); the conversion holds the recording as two long samples.\n");
	Timeline tl = BuildVoiceTimeline(log, std::move(samples), length, fade, tickRate);
	tl.title = tag("title");
	tl.author = tag("artist");
	if(tl.title.empty()) tl.title = tag("game");
	return tl;
}
}  // namespace conv
