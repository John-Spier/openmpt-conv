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
};
struct Output
{
	std::filesystem::path path;
	std::string bytes;
};
inline constexpr unsigned capacity = 512 * 1024 - 0x1010;
std::vector<Output> convert(std::string module, const std::filesystem::path &path, const Options &options);
}  // namespace psx
