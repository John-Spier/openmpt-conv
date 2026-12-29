#pragma once
// Nugget's PSM sequences and SPD register dumps for every console (specs/):
// the parts that nugget_psm.cpp and nugget_spd.cpp share.
#include "seq_out.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace conv
{
// A PSM event stream and the console bank its NOTE_ONs refer to.
struct PsmSet
{
	std::string psm;
	std::vector<Output> bank;  // the bank's files, named after the output
	bool loops = false;        // the song has loop markers: END goes back to LOOP_POINT
};
PsmSet BuildPsmSet(const std::string &midi, const std::string &bank, const std::filesystem::path &output, const SeqOptions &options);

// Little-endian and big-endian reads from a file's bytes (0 past the end).
inline uint32_t Le(const std::string &s, size_t at, int bytes)
{
	uint32_t v = 0;
	for(int i = 0; i < bytes; ++i)
		if(at + i < s.size()) v |= static_cast<uint32_t>(static_cast<uint8_t>(s[at + i])) << (8 * i);
	return v;
}
inline uint32_t Be(const std::string &s, size_t at, int bytes)
{
	uint32_t v = 0;
	for(int i = 0; i < bytes; ++i) v = v << 8 | (at + i < s.size() ? static_cast<uint8_t>(s[at + i]) : 0);
	return v;
}
inline void PutLe(std::string &s, uint32_t v, int bytes)
{
	for(int i = 0; i < bytes; ++i) s.push_back(static_cast<char>(v >> (8 * i)));
}
}  // namespace conv
