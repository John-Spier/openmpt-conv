#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace psx
{
enum class Format
{
	None,
	Hit,
	Nugget,
	Page,
	Packed
};
struct Options
{
	Format format = Format::None;
	std::string bank = "xmh";
	std::string stretch;
	unsigned reserve = 0;
	bool fit = false;
	bool onlyIfShrunk = false;
	bool split = false;
	bool pingPong = true;
	// Nugget: the console of the .xmp (specs/xmp.md), its sample encoding
	// (empty: the console's default) and the N64 player's output rate.
	std::string console = "ps1";
	std::string encoding;
	unsigned n64Rate = 0;
};
struct Output
{
	std::filesystem::path path;
	std::string bytes;
};
inline constexpr unsigned capacity = 512 * 1024 - 0x1010;
std::vector<Output> convert(std::string module, const std::filesystem::path &path, const Options &options);
// A FastTracker 2 module as a console's Nugget module (console_xm.cpp).
std::vector<Output> consoleNugget(const std::string &xm, const std::filesystem::path &path, const Options &options);
}  // namespace psx
