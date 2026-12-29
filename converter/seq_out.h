#pragma once
// Console sequence outputs: a song as a Standard MIDI file plus its SF2 or
// DLS bank (seq_model.h) written in a console's own sequence and bank
// formats.
#include "timeline.h"

#include <filesystem>
#include <string>
#include <vector>

namespace conv
{
struct SeqOptions
{
	bool split = false;    // PS1: .vh and .vb instead of one .vab
	bool fit = false;      // lower sample rates until the bank fits the sound RAM
	unsigned reserve = 0;  // PS1/PS2: SPU RAM kept free at the top (reverb work area)
	std::string encoding;  // sample encoding: empty (the hardware's own: ADPCM, or PCM16 on the SCSP), adpcm, pcm8 or pcm16
	unsigned outputRate = 0;  // N64: the player's output rate in Hz (--n64-rate; 0: 22050)
	std::string console = "ps1";  // .psm, .spd: ps1, ps2, dc, n64, gba or ds (--console)
	double tickRate = 240;  // .spd: the dump's tick rate in Hz (--tick-rate)
	// The bank of a .psm sequence (set by WritePsm): PS1 VAB tones in psmplayer's
	// units, the SDAT's SBNK and SWAR as files, the GBA voicegroup as binary.
	bool psmBank = false;
};

// Whether an output extension is one of these formats (.seq, .sq, .sdat, ...).
bool IsSequenceOutput(const std::string &extension);
// The files for output (the sequence, its bank files next to it).
std::vector<Output> WriteSequenceOutput(const std::string &midi, const std::string &bank, const std::filesystem::path &output, const SeqOptions &options);

// PS1 libsnd SEQ and VAB (John-Spier/mid2seqp and sf2vab in one step).
std::vector<Output> WritePs1Seq(const std::string &midi, const std::string &bank, const std::filesystem::path &output, const SeqOptions &options);
// PS2 CSL SQ, HD and BD (sq.irx with modmidi and modhsyn plays them).
std::vector<Output> WritePs2Csl(const std::string &midi, const std::string &bank, const std::filesystem::path &output, const SeqOptions &options);
// Sega Saturn SEQ, TON and MAP for the SGL sound driver (John-Spier/mid2seq and sf2ton in one step).
std::vector<Output> WriteSaturnSeq(const std::string &midi, const std::string &bank, const std::filesystem::path &output, const SeqOptions &options);
// GBA MP2k (m4a, "Sappy") song, voicegroup and 8-bit waves as one assembler file.
std::vector<Output> WriteMp2k(const std::string &midi, const std::string &bank, const std::filesystem::path &output, const SeqOptions &options);
// Dreamcast Manatee MLT with an MSB (sequence) and MPB (program bank), and the two alone.
std::vector<Output> WriteManatee(const std::string &midi, const std::string &bank, const std::filesystem::path &output, const SeqOptions &options);
// SNES AddMusicK MML text and its BRR samples (in a folder of the same name).
std::vector<Output> WriteAddMusicK(const std::string &midi, const std::string &bank, const std::filesystem::path &output, const SeqOptions &options);
// Nintendo 64 SDK bank (.ctl and .tbl) and sequence bank (.sbk) with the song as compressed MIDI.
std::vector<Output> WriteN64(const std::string &midi, const std::string &bank, const std::filesystem::path &output, const SeqOptions &options);
// Nintendo DS Nitro Composer SDAT with one SSEQ, SBNK and SWAR.
std::vector<Output> WriteSdat(const std::string &midi, const std::string &bank, const std::filesystem::path &output, const SeqOptions &options);
// Nugget's PSM event stream with the console's bank (specs/psm.md).
std::vector<Output> WritePsm(const std::string &midi, const std::string &bank, const std::filesystem::path &output, const SeqOptions &options);
// A register dump (SPUDUMP packets) for the console: the PSM sequence played
// by a simulation of the console's PSM player (specs/spd.md).
std::vector<Output> WriteSpd(const std::string &midi, const std::string &bank, const std::filesystem::path &output, const SeqOptions &options);
// The consoles of .psm, .spd and .xmp output.
bool IsNuggetConsole(const std::string &name);
// The encodings an output offers (the first is the default); empty for none.
std::vector<std::string> SequenceEncodings(const std::string &extension);
}  // namespace conv
