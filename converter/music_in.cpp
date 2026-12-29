// Console music rips (NSF, NSFE, GBS, HES, KSS, NSD, SGC, ZXAY) are played by
// nsf2vgm's NEZplug++ engine and recorded as VGM, which vgm_in.cpp then reads.
#include "timeline.h"

extern "C" {
#include "converter.h"
}

#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>
#ifdef _WIN32
#include <io.h>
#define DUP _dup
#define DUP2 _dup2
#define CLOSE _close
#else
#include <unistd.h>
#define DUP dup
#define DUP2 dup2
#define CLOSE close
#endif

namespace conv
{
namespace
{
// nsf2vgm reports progress on standard output; keep that for diagnostics.
class StdoutToStderr
{
public:
	StdoutToStderr()
	{
		std::fflush(stdout);
		saved = DUP(1);
		DUP2(2, 1);
	}
	~StdoutToStderr()
	{
		std::fflush(stdout);
		DUP2(saved, 1);
		CLOSE(saved);
	}

private:
	int saved;
};
}  // namespace

bool IsChipMusicFile(const std::string &data)
{
	for(const char *magic : {"NESM\x1a", "NSFE", "GBS", "GBRF", "HESM", "KSCC", "KSSX", "NESD\x1a", "SGC\x1a", "ZXAYEMUL"})
	{
		const size_t n = std::char_traits<char>::length(magic);
		if(data.size() >= n && data.compare(0, n, magic) == 0) return true;
	}
	return false;
}

std::string ChipMusicToVGM(const std::filesystem::path &input, int track, int seconds)
{
	StdoutToStderr quiet;
	if(converter_init() != 0) throw std::runtime_error("nsf2vgm could not start.");
	struct Cleanup
	{
		~Cleanup() { converter_cleanup(); }
	} cleanup;
	if(converter_load_nsf(input.string().c_str()) != 0) throw std::runtime_error("nsf2vgm could not load the file.");
	const int tracks = converter_get_track_count();
	if(track < 1 || track > tracks)
		throw std::invalid_argument("The file has " + std::to_string(tracks) + " tracks. Choose one with --track 1 to " + std::to_string(tracks) + ".");
	const int song = converter_get_track_number(track - 1);
	if(seconds <= 0)
	{
		const int ms = converter_get_track_duration_ms(song), fade = converter_get_track_fade_ms(song);
		seconds = ms >= 0 ? std::max(1, static_cast<int>(std::ceil((ms + std::max(fade, 0)) / 1000.0))) : 120;
	}
	if(const char *title = converter_get_track_title(song))
		std::cerr << "Track " << track << " of " << tracks << ": " << title << ", " << seconds << " s.\n";
	else
		std::cerr << "Track " << track << " of " << tracks << ", " << seconds << " s.\n";
	std::random_device rd;
	const auto temp = std::filesystem::temp_directory_path() / ("openmpt-conv-" + std::to_string(rd()) + ".vgm");
	struct Remove
	{
		std::filesystem::path p;
		~Remove()
		{
			std::error_code ignored;
			std::filesystem::remove(p, ignored);
		}
	} remove{temp};
	if(converter_convert(song, temp.string().c_str(), seconds) != 0) throw std::runtime_error("nsf2vgm could not record the track.");
	std::ifstream in(temp, std::ios::binary);
	std::string vgm((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	if(vgm.empty()) throw std::runtime_error("nsf2vgm produced no VGM data.");
	return vgm;
}
}  // namespace conv
