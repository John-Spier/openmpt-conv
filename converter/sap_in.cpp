// SAP input: Atari 8-bit music played with game-music-emu's 6502 and POKEY
// emulation (LGPL-2.1). Every POKEY write is recorded with its CPU cycle (hook
// in gme.cmake) and written as a VGM, which vgm_in.cpp reads with its POKEY
// decoder like any other.
#include "timeline.h"

#include "Sap_Emu.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace conv
{
namespace sap
{
constexpr double clockRate = 1773447;  // gme's Atari clock (PAL)

struct Recorder
{
	bool init = true;  // INIT runs before playback; its writes count as time 0
	double base = 0;   // CPU cycles before the current frame
	struct Entry
	{
		double cycles;
		int addr, data;
	};
	std::vector<Entry> writes;
};

Recorder *recorder = nullptr;

void Write(long time, int addr, int data)
{
	if(recorder) recorder->writes.push_back({recorder->init ? 0 : recorder->base + time, addr, data});
}

void EndFrame(long duration)
{
	if(recorder && !recorder->init) recorder->base += duration;
}

void Put32(std::string &d, size_t o, uint32_t v)
{
	for(int k = 0; k < 4; ++k) d[o + k] = static_cast<char>((v >> (8 * k)) & 0xFF);
}

// Header tags, which end at the 0xFF 0xFF binary marker.
struct Tags
{
	int songs = 1, defsong = 0;
	bool stereo = false;
	std::string name, author, date;
	std::vector<double> times;  // seconds per song, 0 if not given
};

Tags ReadTags(const std::string &data)
{
	Tags tags;
	const size_t end = data.find("\xFF\xFF");
	size_t pos = data.find('\n');
	while(pos != std::string::npos && pos < end)
	{
		const size_t next = data.find('\n', pos + 1);
		std::string line = data.substr(pos + 1, (next == std::string::npos ? end : std::min(next, end)) - pos - 1);
		while(!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
		pos = next;
		const size_t space = line.find(' ');
		const std::string tag = line.substr(0, space), value = space == std::string::npos ? "" : line.substr(space + 1);
		auto quoted = [&] {
			const size_t a = value.find('"'), b = value.rfind('"');
			return a != std::string::npos && b > a ? value.substr(a + 1, b - a - 1) : value;
		};
		if(tag == "SONGS") tags.songs = std::max(1, std::atoi(value.c_str()));
		else if(tag == "DEFSONG") tags.defsong = std::max(0, std::atoi(value.c_str()));
		else if(tag == "STEREO") tags.stereo = true;
		else if(tag == "NAME") tags.name = quoted();
		else if(tag == "AUTHOR") tags.author = quoted();
		else if(tag == "DATE") tags.date = quoted();
		else if(tag == "TIME")
		{
			// mm:ss.xxx, optionally followed by LOOP.
			int minutes = 0;
			double seconds = 0;
			if(std::sscanf(value.c_str(), "%d:%lf", &minutes, &seconds) == 2) tags.times.push_back(minutes * 60 + seconds);
			else tags.times.push_back(0);
		}
	}
	return tags;
}

void Gd3String(std::string &out, const std::string &s)
{
	for(unsigned char c : s)
	{
		out += static_cast<char>(c);
		out += '\0';
	}
	out += std::string(2, '\0');
}
}  // namespace sap

bool IsSapFile(const std::string &data)
{
	return data.size() >= 16 && (data.compare(0, 5, "SAP\r\n") == 0 || data.compare(0, 4, "SAP\n") == 0);
}

std::string SapToVGM(const std::string &data, int track, int seconds)
{
	using namespace sap;
	const Tags tags = ReadTags(data);
	if(track < 0 || track > tags.songs)
		throw std::invalid_argument("The file has " + std::to_string(tags.songs) + " songs. Choose one with --track 1 to " + std::to_string(tags.songs) + ".");
	const int song = track > 0 ? track - 1 : std::min(tags.defsong, tags.songs - 1);
	double length = seconds > 0 ? seconds : (song < static_cast<int>(tags.times.size()) ? tags.times[song] : 0);
	if(length <= 0) length = 120;

	auto emuPtr = std::make_unique<Sap_Emu>();
	Sap_Emu &emu = *emuPtr;
	if(const char *err = emu.set_sample_rate(44100)) throw std::runtime_error(std::string("game-music-emu: ") + err);
	if(const char *err = emu.load_mem(data.data(), static_cast<long>(data.size()))) throw std::runtime_error(std::string("Not a valid SAP file: ") + err);
	emu.ignore_silence(true);  // no emulation ahead of playback, which would shift times
	Recorder rec;
	recorder = &rec;
	struct Detach
	{
		~Detach() { recorder = nullptr; }
	} detach;
	if(const char *err = emu.start_track(song)) throw std::runtime_error(std::string("game-music-emu: ") + err);
	rec.init = false;
	std::vector<short> buffer(4096);
	while(rec.base < length * clockRate)
		if(const char *err = emu.play(static_cast<long>(buffer.size()), buffer.data())) throw std::runtime_error(std::string("game-music-emu: ") + err);
	recorder = nullptr;

	std::string vgm(0x100, '\0');
	vgm.replace(0, 4, "Vgm ");
	Put32(vgm, 0x08, 0x171);
	Put32(vgm, 0x34, 0x100 - 0x34);
	Put32(vgm, 0xB0, static_cast<uint32_t>(clockRate) | (tags.stereo ? 0x40000000u : 0));
	int64_t now = 0;
	auto wait = [&](int64_t until) {
		while(until > now)
		{
			const int64_t n = std::min<int64_t>(until - now, 65535);
			vgm += '\x61';
			vgm += static_cast<char>(n & 0xFF);
			vgm += static_cast<char>(n >> 8);
			now += n;
		}
	};
	const int64_t total = static_cast<int64_t>(std::llround(length * 44100));
	// The Atari OS leaves SKCTL at 3 (polynomial counters running); gme does
	// not emulate its writes, and players rarely change it.
	for(int chip = 0; chip < (tags.stereo ? 2 : 1); ++chip)
	{
		vgm += '\xBB';
		vgm += static_cast<char>(0x0F | (chip << 7));
		vgm += '\x03';
	}
	for(const auto &w : rec.writes)
	{
		const int chip = w.addr >= 10, reg = w.addr - chip * 10;
		if(reg > 8) continue;  // STIMER and the rest are not sound registers
		const int64_t at = std::min(total, static_cast<int64_t>(std::llround(w.cycles / clockRate * 44100)));
		wait(at);
		vgm += '\xBB';
		vgm += static_cast<char>(reg | (chip << 7));
		vgm += static_cast<char>(w.data);
	}
	wait(total);
	vgm += '\x66';
	Put32(vgm, 0x18, static_cast<uint32_t>(total));
	std::string gd3;
	for(const std::string &s : {tags.name, std::string(), tags.name, std::string(), std::string("Atari 8-bit"), std::string(), tags.author, std::string(), tags.date,
			std::string(), std::string()})
		Gd3String(gd3, s);
	std::string head = "Gd3 ";
	head += std::string("\x00\x01\x00\x00", 4);
	head += std::string(4, '\0');
	Put32(head, 8, static_cast<uint32_t>(gd3.size()));
	Put32(vgm, 0x14, static_cast<uint32_t>(vgm.size() - 0x14));
	vgm += head + gd3;
	Put32(vgm, 0x04, static_cast<uint32_t>(vgm.size() - 4));
	if(const char *dump = std::getenv("CONV_SAP_VGM"))
		if(FILE *f = std::fopen(dump, "wb"))
		{
			// Debugging aid: the recorded VGM, for reference renders.
			std::fwrite(vgm.data(), 1, vgm.size(), f);
			std::fclose(f);
		}
	return vgm;
}
}  // namespace conv
