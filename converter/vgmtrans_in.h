// VGMTrans input (vgmtrans_in.cpp). Kept free of VGMTrans and fmt types: the
// converter's other sources see Furnace's fmt.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace conv
{
struct SequencedSong
{
	std::vector<uint8_t> midi;  // standard MIDI file
	std::vector<uint8_t> bank;  // SF2, or DLS when asked for
	bool dlsBank = false;       // the bank is DLS
	std::string name;           // the collection's name
	std::string format;         // VGMTrans's format name, such as MP2k or NDS
	int index = 0;              // the chosen collection, from 1
	bool byTitle = false;       // chosen because its name is the file's title tag
	std::vector<std::string> songs;     // every collection found, in order
	std::vector<std::string> messages;  // VGMTrans's warnings and errors
};

enum class SequenceResult
{
	None,       // no collection with a sequence
	Found,      // song is filled in
	Ambiguous,  // several collections, and none is the one the rip names
};

// Scans the file with VGMTrans (its loaders unpack PSF-family rips, SPC,
// RSN and MAME ROM sets). track > 0 picks that collection; a track past the
// last one throws std::invalid_argument. Without a track, a rip whose title
// tag names one of several collections picks that one, a rip with several
// and no match is Ambiguous, and other files take the first.
// CONV_VGMTRANS_DUMP=FOLDER writes the MIDI file and bank there.
SequenceResult ReadSequencedSong(const std::filesystem::path &input, int track, bool dls, SequencedSong &song);
}  // namespace conv
