// GYM input: Genesis YM2612 and SN76489 register logs at 60 frames a second
// (raw, or GYMX with a header, loop point and optional zlib packing). They
// become a VGM, which vgm_in.cpp then reads like any other.
#include "timeline.h"

#include <zlib.h>

#include <cctype>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>

namespace conv
{
namespace
{
constexpr size_t gymxHeader = 0x1AC;

uint32_t Le32(const std::string &d, size_t o)
{
	return o + 4 <= d.size() ? uint32_t(uint8_t(d[o])) | uint32_t(uint8_t(d[o + 1])) << 8 | uint32_t(uint8_t(d[o + 2])) << 16 | uint32_t(uint8_t(d[o + 3])) << 24 : 0;
}

void Put32(std::string &d, size_t o, uint32_t v)
{
	for(int k = 0; k < 4; ++k) d[o + k] = static_cast<char>((v >> (8 * k)) & 0xFF);
}

std::string Text(const std::string &d, size_t at, size_t n)
{
	std::string s = d.substr(at, n);
	return s.substr(0, s.find('\0'));
}

// GD3 strings are UTF-16LE; GYM text is taken as Latin-1.
void Gd3String(std::string &out, const std::string &s)
{
	for(unsigned char c : s)
	{
		out += static_cast<char>(c);
		out += '\0';
	}
	out += std::string(2, '\0');
}
}  // namespace

bool IsGymFile(const std::string &data, const std::filesystem::path &path)
{
	if(data.size() >= 4 && data.compare(0, 4, "GYMX") == 0) return true;
	auto ext = path.extension().string();
	for(auto &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return ext == ".gym";
}

std::string GymToVGM(const std::string &input)
{
	std::string data = input;
	uint32_t loopFrame = 0;
	std::string title, game, copyright, dumper;
	if(data.size() >= gymxHeader && data.compare(0, 4, "GYMX") == 0)
	{
		title = Text(data, 0x04, 32);
		game = Text(data, 0x24, 32);
		copyright = Text(data, 0x44, 32);
		dumper = Text(data, 0x84, 32);
		loopFrame = Le32(data, 0x1A4);
		const uint32_t packed = Le32(data, 0x1A8);
		std::string body = data.substr(gymxHeader);
		if(packed)
		{
			// Packed files hold the log compressed with zlib; packed is its size.
			std::string out(packed, '\0');
			uLongf size = packed;
			if(uncompress(reinterpret_cast<Bytef *>(out.data()), &size, reinterpret_cast<const Bytef *>(body.data()), static_cast<uLong>(body.size())) != Z_OK)
				throw std::runtime_error("The packed GYM file could not be unpacked.");
			out.resize(size);
			body = out;
		}
		data = body;
	}

	std::string vgm(0x40, '\0');
	vgm.replace(0, 4, "Vgm ");
	Put32(vgm, 0x08, 0x151);
	Put32(vgm, 0x0C, 3579545);  // SN76489
	Put32(vgm, 0x2C, 7670453);  // YM2612
	vgm[0x28] = 0x09;           // SN76489 feedback and shift register width (Sega)
	vgm[0x2A] = 16;
	Put32(vgm, 0x34, 0x40 - 0x34);
	uint32_t frames = 0, loopOffset = 0, loopSamples = 0;
	for(size_t pos = 0; pos < data.size();)
	{
		const uint8_t cmd = uint8_t(data[pos]);
		if(cmd == 0)
		{
			vgm += '\x62';  // 735 samples
			++frames;
			if(loopFrame && frames == loopFrame) loopOffset = static_cast<uint32_t>(vgm.size());
			++pos;
		} else if((cmd == 1 || cmd == 2) && pos + 2 < data.size())
		{
			vgm += static_cast<char>(cmd == 1 ? 0x52 : 0x53);
			vgm += data[pos + 1];
			vgm += data[pos + 2];
			pos += 3;
		} else if(cmd == 3 && pos + 1 < data.size())
		{
			vgm += '\x50';
			vgm += data[pos + 1];
			pos += 2;
		} else
			break;  // unknown command: the log ends here
	}
	if(!frames) throw std::runtime_error("The GYM file contains no frames.");
	vgm += '\x66';
	Put32(vgm, 0x18, frames * 735);
	if(loopOffset && loopFrame < frames)
	{
		Put32(vgm, 0x1C, loopOffset - 0x1C);
		loopSamples = (frames - loopFrame) * 735;
		Put32(vgm, 0x20, loopSamples);
	}
	// GD3 tag: track and game names, author (copyright field) and dumper.
	std::string gd3;
	Gd3String(gd3, title);
	Gd3String(gd3, "");
	Gd3String(gd3, game);
	Gd3String(gd3, "");
	Gd3String(gd3, "Sega Genesis");
	Gd3String(gd3, "");
	Gd3String(gd3, copyright);
	Gd3String(gd3, "");
	Gd3String(gd3, "");
	Gd3String(gd3, dumper);
	Gd3String(gd3, "");
	std::string head = "Gd3 ";
	head += std::string("\x00\x01\x00\x00", 4);
	head += std::string(4, '\0');
	Put32(head, 8, static_cast<uint32_t>(gd3.size()));
	Put32(vgm, 0x14, static_cast<uint32_t>(vgm.size() - 0x14));
	vgm += head + gd3;
	Put32(vgm, 0x04, static_cast<uint32_t>(vgm.size() - 4));
	return vgm;
}
}  // namespace conv
