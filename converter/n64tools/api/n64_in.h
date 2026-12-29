// N64 ROM input through the N64 Soundbank Tool's code (n64tools/). Free of
// MFC types, for the converter's other sources.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace conv
{
struct N64Song
{
	std::vector<uint8_t> midi;  // standard MIDI file
	std::vector<uint8_t> dls;   // DLS bank of the song's sound bank
	std::string game;           // the game configuration used
	std::string name;           // the song's name or its ROM address
	int index = 0;              // the song chosen, from 1
	std::vector<std::string> songs;     // every song, in order
	std::vector<std::string> messages;  // the tools' warnings
};

// z64 (big-endian), v64 (byte-swapped) and n64 (little-endian) images.
bool IsN64Rom(const std::string &data);

// Finds the game in the Soundbank Tool's configuration (game: a name or part
// of one, or empty to match the ROM header and file name), reads its banks
// and sequences and exports one song (track from 1; 0 picks the first) as
// MIDI with a DLS bank. Throws std::invalid_argument with the candidates if
// the game is not clear, std::runtime_error if the tools fail.
void ReadN64Song(const std::filesystem::path &rom, const std::string &game, int track, N64Song &song);

// While ReadN64Song runs the tools: what to tell the user if they crash (an
// empty string otherwise).
const char *N64CrashNote();
}  // namespace conv
