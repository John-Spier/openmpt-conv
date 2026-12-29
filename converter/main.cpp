#include "stdafx.h"
#include "common/FileReader.h"
#include "mpt/io_read/filecursor_stdstream.hpp"
#include "soundlib/Sndfile.h"
#include "soundlib/mod_specifications.h"

#include "psx.h"
#include "timeline.h"
#include "vgmtrans_in.h"
#include "n64_in.h"
#include "seq_out.h"
#include "dls/Dlsbank.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <sstream>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <crtdbg.h>
#endif

OPENMPT_NAMESPACE_BEGIN

void AssertHandler(const mpt::source_location &loc, const char *expr, const char *msg)
{
	std::cerr << loc.file_name() << ":" << loc.line() << ": " << expr << " " << (msg ? msg : "") << '\n';
	std::abort();
}

void RenderOPLSamples(CSoundFile &, MODTYPE);
conv::Timeline CaptureTimeline(CSoundFile &song, const std::vector<int> &adlibSlots);
void BuildTrackerSong(const conv::Timeline &timeline, CSoundFile &song, MODTYPE target);
extern bool MidiImportClassicTempo;  // Load_mid.cpp

namespace
{
namespace fs = std::filesystem;

struct ConsoleLog final : ILog
{
	void AddToLog(LogLevel, const mpt::ustring &message) const override
	{
		std::cerr << mpt::ToCharset(mpt::Charset::UTF8, message) << '\n';
	}
};

std::string Extension(const fs::path &output)
{
	auto ext = output.extension().string();
	for(auto &c : ext)
		if(c >= 'A' && c <= 'Z')
			c += 'a' - 'A';
	return ext;
}

MODTYPE OutputType(const fs::path &output)
{
	const auto ext = Extension(output);
	if(ext == ".mod") return MOD_TYPE_MOD;
	if(ext == ".s3m") return MOD_TYPE_S3M;
	if(ext == ".xm") return MOD_TYPE_XM;
	if(ext == ".it") return MOD_TYPE_IT;
	if(ext == ".mptm") return MOD_TYPE_MPT;
	return MOD_TYPE_NONE;
}

bool Save(CSoundFile &song, std::ostream &out, bool compatibility)
{
	switch(song.GetType())
	{
		case MOD_TYPE_MOD: return song.SaveMod(out);
		case MOD_TYPE_S3M: return song.SaveS3M(out);
		case MOD_TYPE_XM: return song.SaveXM(out, compatibility);
		case MOD_TYPE_IT:
		case MOD_TYPE_MPT: return song.SaveIT(out, {}, compatibility);
		default: return false;
	}
}

// Debugging aid for scoring tracker output: CONV_TRACKER_WAV=file renders the
// written module once with OpenMPT's mixer (44.1 kHz stereo).
void RenderModule(const fs::path &module, const fs::path &wavPath)
{
	std::ifstream in(module, std::ios::binary);
	auto file = mpt::IO::make_FileCursor<mpt::PathString>(in);
	auto owner = std::make_unique<CSoundFile>();  // too large for the stack
	CSoundFile &song = *owner;
	if(!song.Create(file, CSoundFile::loadCompleteModule)) return;
	MixerSettings mixer = song.m_MixerSettings;
	mixer.gdwMixingFreq = 44100;
	mixer.gnChannels = 2;
	song.SetMixerSettings(mixer);
	song.SetRepeatCount(0);
	song.m_bIsRendering = true;
	struct Target final : IAudioTarget
	{
		std::vector<int16> pcm;
		void Process(mpt::audio_span_interleaved<MixSampleInt> b) override
		{
			for(std::size_t i = 0; i < b.size_frames(); ++i)
				for(std::size_t c = 0; c < b.size_channels(); ++c)
					pcm.push_back(static_cast<int16>(std::clamp(b(c, i) >> (MixSampleIntTraits::mix_fractional_bits - 15), -32768, 32767)));
		}
		void Process(mpt::audio_span_interleaved<MixSampleFloat> b) override
		{
			for(std::size_t i = 0; i < b.size_frames(); ++i)
				for(std::size_t c = 0; c < b.size_channels(); ++c)
					pcm.push_back(static_cast<int16>(std::clamp(std::lround(b(c, i) * 32768.0f), -32768L, 32767L)));
		}
	} target;
	while(song.Read(4096, target)) {}
	std::ofstream out(wavPath, std::ios::binary);
	auto le = [&](uint32 v, int n) { for(int i = 0; i < n; ++i) out.put(static_cast<char>(v >> (8 * i))); };
	const uint32 bytes = static_cast<uint32>(target.pcm.size() * 2);
	out.write("RIFF", 4);
	le(36 + bytes, 4);
	out.write("WAVEfmt ", 8);
	le(16, 4);
	le(1, 2);
	le(2, 2);
	le(44100, 4);
	le(44100 * 4, 4);
	le(4, 2);
	le(16, 2);
	out.write("data", 4);
	le(bytes, 4);
	for(auto s : target.pcm) le(static_cast<uint16>(s), 2);
}

// For PSX targets, discard empty channels only when needed. Never silently
// truncate a channel containing notes, volume commands or effects.
void FitChannels(CSoundFile &song, CHANNELINDEX limit = 24, const std::string &what = "PSX")
{
	const auto width = song.GetNumChannels();
	if(width <= limit) return;
	std::vector<CHANNELINDEX> keep;
	for(CHANNELINDEX c = 0; c < width; ++c)
	{
		for(const auto &pat : song.Patterns)
		{
			bool active = false;
			for(ROWINDEX r = 0; pat.IsValid() && r < pat.GetNumRows(); ++r)
				if(!pat.GetpModCommand(r, c)->IsEmpty())
				{
					active = true;
					break;
				}
			if(active)
			{
				keep.push_back(c);
				break;
			}
		}
	}
	if(keep.size() > limit) throw std::runtime_error(what + " supports at most " + std::to_string(limit) + " active channels.");
	if(keep.empty()) keep.push_back(0);
	for(size_t c = 0; c < keep.size(); ++c)
		if(c != keep[c]) song.ChnSettings[c] = song.ChnSettings[keep[c]];
	song.ChnSettings.resize(keep.size());
	for(auto &pat : song.Patterns)
	{
		if(!pat.IsValid()) continue;
		std::vector<ModCommand> cells;
		cells.reserve(pat.GetNumRows() * keep.size());
		for(ROWINDEX r = 0; r < pat.GetNumRows(); ++r)
			for(auto c : keep)
				cells.push_back(pat.GetData()[r * width + c]);
		pat.SetData(std::move(cells));
	}
}

// Conversion warnings are useful on failure or when files are produced.
// Suppress them for an intentional batch-mode skip.
class DeferredDiagnostics
{
	std::ostringstream messages;
	std::streambuf *previous;
public:
	explicit DeferredDiagnostics(bool defer) : previous(defer ? std::cerr.rdbuf(messages.rdbuf()) : nullptr) {}
	void finish(bool show)
	{
		if(!previous) return;
		std::cerr.rdbuf(previous);
		previous = nullptr;
		if(show) std::cerr << messages.str();
	}
	~DeferredDiagnostics() { finish(true); }
};

void WriteFiles(const std::vector<psx::Output> &files)
{
	for(const auto &file : files)
		if(fs::exists(file.path)) throw std::runtime_error("Output already exists. Choose a new basename.");
	size_t created = 0;
	std::vector<fs::path> folders;  // made here (AddMusicK's sample folder), removed again on failure
	try
	{
		for(const auto &file : files)
		{
			const auto folder = file.path.parent_path();
			if(!folder.empty() && !fs::exists(folder) && fs::create_directory(folder)) folders.push_back(folder);
		}
		for(const auto &file : files)
		{
			auto mode = std::ios::binary;
#ifdef __cpp_lib_ios_noreplace
			mode |= std::ios::noreplace;
#elif defined(_MSC_VER)
			mode |= std::ios::_Noreplace;
#endif
			std::ofstream out(file.path, mode);
			if(!out) throw std::runtime_error("Cannot create output.");
			++created;
			out.write(file.bytes.data(), file.bytes.size());
			out.close();
			if(!out) throw std::runtime_error("Failed to write output.");
		}
	} catch(...)
	{
		std::error_code ignored;
		while(created)
			fs::remove(files[--created].path, ignored);
		for(auto it = folders.rbegin(); it != folders.rend(); ++it) fs::remove(*it, ignored);
		throw;
	}
}

unsigned Reserve(const std::string &value)
{
	unsigned size = 0;
	bool hex = value.starts_with("0x");
	auto end = value.data() + value.size();
	auto [ptr, ec] = std::from_chars(value.data() + (hex ? 2 : 0), end, size, hex ? 16 : 10);
	if(ec != std::errc{} || ptr != end || size >= psx::capacity)
		throw std::invalid_argument("Invalid --reverb size. Specify bytes in decimal or 0x hexadecimal.");
	return size;
}

bool IsChipOutput(const std::string &ext)
{
	for(const auto *e : {".vgm", ".fur", ".dmf", ".s98", ".bin", ".zsm", ".sap", ".asm", ".tone"})
		if(ext == e) return true;
	return false;
}

std::pair<std::string, std::string> SplitAssignment(const std::string &value, const char *option)
{
	const auto eq = value.find('=');
	if(eq == std::string::npos || eq == 0 || eq + 1 == value.size())
		throw std::invalid_argument(std::string("Expected ") + option + " SOURCE=VALUE.");
	return {value.substr(0, eq), value.substr(eq + 1)};
}

std::string Lower(std::string s)
{
	for(auto &c : s)
		if(c >= 'A' && c <= 'Z') c += 'a' - 'A';
	return s;
}

// Give MIDI instruments samples from a DLS or SoundFont bank, as the OpenMPT
// tracker does with its MIDI library. A bank embedded in an RMI file or a bank
// next to the MIDI file with the same name is used when no bank is given.
// N64 sequences have no drum channel: their channel 10 is an instrument like
// the others. A GS "use for rhythm part: off" message for part 10 at the
// start of the first track tells OpenMPT's MIDI reader so.
void MidiChannel10Melodic(std::vector<uint8_t> &midi)
{
	if(midi.size() < 22 || memcmp(midi.data(), "MThd", 4)) return;
	const size_t track = 8 + (size_t(midi[4]) << 24 | size_t(midi[5]) << 16 | size_t(midi[6]) << 8 | midi[7]);
	if(track + 8 > midi.size() || memcmp(midi.data() + track, "MTrk", 4)) return;
	static const uint8_t gs[] = {0x00, 0xF0, 0x0A, 0x41, 0x10, 0x42, 0x12, 0x40, 0x10, 0x15, 0x00, 0x1B, 0xF7};
	midi.insert(midi.begin() + track + 8, std::begin(gs), std::end(gs));
	uint32_t length = uint32_t(midi[track + 4]) << 24 | uint32_t(midi[track + 5]) << 16 | uint32_t(midi[track + 6]) << 8 | midi[track + 7];
	length += sizeof(gs);
	for(int i = 0; i < 4; ++i) midi[track + 4 + i] = static_cast<uint8_t>(length >> (24 - 8 * i));
}

// Whether a standard MIDI file has a note: some N64 songs are silence or
// sound effects without notes, which OpenMPT's MIDI reader refuses.
bool MidiHasNotes(const std::vector<uint8_t> &midi)
{
	size_t pos = 0;
	auto u32 = [&](size_t at) { return uint32_t(midi[at]) << 24 | uint32_t(midi[at + 1]) << 16 | uint32_t(midi[at + 2]) << 8 | midi[at + 3]; };
	while(pos + 8 <= midi.size())
	{
		const size_t length = u32(pos + 4), start = pos + 8, end = std::min(midi.size(), start + length);
		if(!memcmp(midi.data() + pos, "MTrk", 4))
		{
			uint8_t status = 0;
			size_t at = start;
			auto varLen = [&]() {
				size_t value = 0;
				for(int i = 0; i < 4 && at < end; ++i)
				{
					const uint8_t b = midi[at++];
					value = (value << 7) | (b & 0x7F);
					if(!(b & 0x80)) break;
				}
				return value;
			};
			while(at < end)
			{
				varLen();
				if(at >= end) break;
				if(midi[at] & 0x80) status = midi[at++];
				if(status == 0xFF)
				{
					if(at >= end) break;
					++at;
					at += varLen();
				} else if(status == 0xF0 || status == 0xF7)
				{
					at += varLen();
				} else if(status >= 0x80)
				{
					const int type = status >> 4;
					const size_t data = (type == 0xC || type == 0xD) ? 1 : 2;
					if(type == 0x9 && at + 1 < end && midi[at + 1] > 0) return true;
					at += data;
				} else
				{
					break;  // data without a status
				}
			}
		}
		pos = start + length;
	}
	return false;
}

// Returns the number of MIDI instruments the bank lacks.
unsigned ApplySoundBank(CSoundFile &song, FileReader &input, const fs::path &bankPath, const fs::path &inputPath, FileReader *givenBank = nullptr)
{
	if(song.GetType() != MOD_TYPE_MID)
	{
		if(!bankPath.empty()) throw std::invalid_argument("--soundfont applies to MIDI input.");
		return 0;
	}
	ConvDLSBank bank;
	std::ifstream stream;
	FileReader bankFile;
	FileReader *source = nullptr;
	auto openPath = [&](const fs::path &path) {
		stream.open(path, std::ios::binary);
		if(!stream) return false;
		bankFile = mpt::IO::make_FileCursor<mpt::PathString>(stream);
		if(!ConvDLSBank::IsDLSBank(bankFile) || !bank.Open(bankFile)) return false;
		source = &bankFile;
		return true;
	};
	if(givenBank)
	{
		if(!ConvDLSBank::IsDLSBank(*givenBank) || !bank.Open(*givenBank)) throw std::runtime_error("Cannot read the sound bank made for the song.");
		source = givenBank;
	} else if(!bankPath.empty())
	{
		if(!openPath(bankPath)) throw std::runtime_error("Cannot read the DLS or SoundFont bank.");
	} else if(ConvDLSBank::IsDLSBank(input) && bank.Open(input))
		source = &input;
	else
		for(const auto *ext : {".sf2", ".sf3", ".sf4", ".sbk", ".dls"})
		{
			auto candidate = inputPath;
			candidate.replace_extension(ext);
			if(fs::is_regular_file(candidate) && openPath(candidate))
			{
				std::cerr << "Using sound bank " << candidate.filename().string() << ".\n";
				break;
			}
			stream.close();
			stream.clear();
		}
	if(!source)
	{
		std::cerr << "Warning: MIDI instruments have no samples. Use --soundfont to choose a DLS or SoundFont bank.\n";
		return song.GetNumInstruments();
	}
	unsigned found = 0, missing = 0;
	for(INSTRUMENTINDEX ins = 1; ins <= song.GetNumInstruments(); ++ins)
	{
		if(!song.Instruments[ins]) continue;
		const bool drum = song.Instruments[ins]->nMidiChannel == 10;
		if(bank.FindAndExtract(song, ins, drum, source))
			++found;
		else
			++missing;
	}
	std::cerr << "Sound bank supplied " << found << " MIDI instruments";
	if(missing) std::cerr << ", " << missing << " not found";
	std::cerr << ".\n";
	return missing;
}

// The SF2 or DLS bank for MIDI input, found like ApplySoundBank does:
// --soundfont, a bank inside an RMI file, or one next to the MIDI file.
std::string MidiBankBytes(const std::string &input, const fs::path &inputPath, const fs::path &bankPath)
{
	auto readFile = [](const fs::path &path) {
		std::ifstream file(path, std::ios::binary);
		return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	};
	if(!bankPath.empty())
	{
		auto bytes = readFile(bankPath);
		if(bytes.empty()) throw std::runtime_error("Cannot read the DLS or SoundFont bank.");
		return bytes;
	}
	for(size_t at = input.find("RIFF", 4); at != std::string::npos && at + 12 <= input.size(); at = input.find("RIFF", at + 4))
		if(!input.compare(at + 8, 4, "DLS "))
		{
			const uint32_t size = uint8_t(input[at + 4]) | uint8_t(input[at + 5]) << 8 | uint8_t(input[at + 6]) << 16 | uint32_t(uint8_t(input[at + 7])) << 24;
			return input.substr(at, 8 + size_t(size));
		}
	for(const auto *ext : {".sf2", ".sf3", ".sf4", ".sbk", ".dls"})
	{
		auto candidate = inputPath;
		candidate.replace_extension(ext);
		if(fs::is_regular_file(candidate))
		{
			std::cerr << "Using sound bank " << candidate.filename().string() << ".\n";
			return readFile(candidate);
		}
	}
	throw std::invalid_argument("This output needs the MIDI file's instruments: name a DLS or SoundFont bank with --soundfont.");
}

int Run(int argc, fs::path::value_type **argv)
{
	const std::string usage = std::string(
		"Usage: openmpt-conv [options] [--] INPUT OUTPUT\n"
		"Output extensions: .mod .s3m .xm .it .mptm, .mid, console sequences\n"
		"  (.seq .sq .ton .s .sdat .mlt .txt .ctl), Nugget formats (.xmp .psm .spd),\n"
		"  sound chip formats below\n"
		"Input: tracker modules, MIDI (.mid, .rmi), Furnace (.fur), DefleMask (.dmf),\n"
		"  FamiTracker (.ftm, .dnm), TFM Music Maker (.tfm), VGM, VGZ and GYM,\n"
		"  NSF, NSFE, GBS, HES, KSS, NSD, SGC and ZXAY rips (played with nsf2vgm),\n"
		"  SPC and SAP (played with game-music-emu), PSID and RSID (played with\n"
		"  libsidplayfp), PSF and PSF2 (played with PSF SPU Player's core), SSF and DSF\n"
		"  (played with Highly Theoretical), 2SF, NCSF and GSF (played with in_xsf), USF\n"
		"  (played with lazyusf2; the recording becomes two long samples).\n"
		"  Sequenced music that VGMTrans reads (in PSF, PSF2, SSF, GSF, SNSF, 2SF,\n"
		"  NCSF and SPC rips, RSN archives, MAME ROM sets, PS2 .sq with its .hd and\n"
		"  .bd, and raw data) becomes MIDI with VGMTrans's SF2 or DLS bank first; other\n"
		"  rips are played\n"
		"  --emulate              Play a rip with its emulator even if VGMTrans reads it\n"
		"  N64 ROMs (.z64 .v64 .n64) through the N64 Soundbank Tool's code: a song as MIDI\n"
		"  with its bank as DLS\n"
		"  --game NAME            The N64 Soundbank Tool's name for the ROM (default: guessed)\n"
		"  --track N             Track of a rip, in playlist order (default 1; SID and\n"
		"                        SAP: the file's default song; VGMTrans: its Nth song)\n"
		"  --length SECONDS      Recording length of a rip (default: its own timing or 120)\n"
		"  --opl                 Chip input: FM instruments become OPL patches\n"
		"                        (S3M, MPTM or with --adlib for sound chip output)\n"
		"  -c, --compatibility   Use OpenMPT compatibility export for IT or XM\n"
		"  --soundfont FILE      DLS, SF2 or SF3 bank for MIDI instruments\n"
		"  .hit                  HITMOD, optionally --split to write a separate .smp\n"
		"  .xmp                  Nugget XM with companion .smp\n"
		"  --psx page|packed     XM2PSX track (.xm) and external sample bank\n"
		"  --bank xmh|vab|vag|all   Page bank (default .xmh + .xmb)\n"
		"  --no-ping-pong        Encode Page ping-pong loops as forward loops\n"
		"  --stretch all|1,3,...    Align selected sample loops to SPU blocks\n"
		"  -f, --fit             Reduce sample rates to fit SPU or chip sample memory\n"
		"  --only-if-shrunk      Fit and silently skip outputs that already fit\n"
		"  --reverb BYTES        Reserve additional SPU RAM (decimal or hex)\n"
		"MIDI output (.mid) writes a SoundFont of the samples with the same name\n"
		"  --midi-bank sf2|dls   Bank format (default sf2). --alloc and --prio apply\n"
		"Console sequences: a song as MIDI and an SF2 or DLS bank (MIDI input: its\n"
		"  --soundfont, RMI or neighbouring bank) in a console's formats:\n"
		"  .seq                  PS1 SEQ and VAB; --split writes .vh and .vb, --fit and\n"
		"                        --reverb apply\n"
		"  .sq                   PS2 CSL SQ, HD and BD (Sony's modmidi and modhsyn);\n"
		"                        --fit and --reverb apply\n"
		"  .ton                  Sega Saturn TON, SEQ and MAP (SGL sound driver); --fit\n"
		"                        applies\n"
		"  .s                    GBA MP2k (m4a) song, voicegroup and waves as assembler\n"
		"  .sdat                 Nintendo DS SDAT (SSEQ, SBNK and SWAR)\n"
		"  .mlt                  Dreamcast Manatee MLT with its MSB (sequence) and MPB\n"
		"                        (program bank), also written alone\n"
		"  .txt                  SNES AddMusicK song text with its BRR samples in a folder\n"
		"                        of the same name (8 voices); --fit applies\n"
		"  .ctl                  N64 SDK bank (.ctl and .tbl) and sequence bank (.sbk) with\n"
		"                        the song as compressed MIDI for ALCSPlayer\n"
		"  --n64-rate HZ         The game's audio output rate, which the bank is tuned\n"
		"                        for and which limits sample rates (default 22050)\n"
		"  --adpcm, --pcm8, --pcm16   Sample encoding where the format has a choice\n"
		"                        (default: the hardware's ADPCM; the Saturn has none: PCM16;\n"
		"                        the SNES has only its BRR)\n"
		"Nugget formats (pcsx-redux's PS1 players) and their equivalents (specs/):\n"
		"  .psm                  PSM event stream with the console's bank (PS1/PS2 .vab,\n"
		"                        Dreamcast .mpb, N64 .ctl and .tbl, GBA .m4b, DS .sbnk\n"
		"                        and .swar)\n"
		"  .spd                  Register dump (SPUDUMP); a PS1 PSF is recorded with PSF\n"
		"                        SPU Player's converter, other input plays as .psm\n"
		"  --console ps1|ps2|dc|n64|gba|ds   The console of .psm, .spd and .xmp\n"
		"                        output (default ps1)\n"
		"  --tick-rate HZ        .spd: the dump's tick rate (default 240)\n"
		"Sound chip output through Furnace:\n"
		"  .vgm .fur .dmf .s98, .bin (Furnace command stream), .zsm (YM2151/VERA),\n"
		"  .sap (POKEY), .asm (TIA, TIunA), .tone (PC speaker, iPod)\n"
		"  --chips LIST          Comma-separated chips, repeat a name for a second chip\n"
		"  --alloc fixed|priority   Fixed channel mapping (default) or voice allocation\n"
		"  --map SRC=TARGET      Assign chN[-M], insN[-M], smpN[-M], adlib, pcm or all\n"
		"                        to chip[#n][:channel[-channel]], comma-separated\n"
		"  --prio SRC=N          Priority for --alloc priority (default 0)\n"
		"  --adlib CHIP          Chip for AdLib instruments, FM or sampled on PCM chips\n"
		"  --tick-rate HZ        Furnace tick rate (default: the song's, at most 150 Hz)\n"
		"  --preview FILE.wav    Render the result with Furnace's chip emulators\n"
		"Chips:\n") + conv::ChipList() +
		"Existing files are never overwritten. Conversion can lose song data.\n";
	bool compatibility = false, options = true, bankSet = false, psxFlags = false, psxOther = false, chipFlags = false, midiFlags = false, dlsBank = false, toOPL = false, emulate = false;
	psx::Options ps;
	conv::ChipOptions chip;
	fs::path soundBank;
	std::string n64Game;  // --game: the N64 Soundbank Tool's name for the ROM
	std::string seqEncoding;  // --adpcm, --pcm8, --pcm16: console sequence samples
	unsigned n64Rate = 0;  // --n64-rate: the N64 player's output rate
	std::string console = "ps1";  // --console: of .psm, .spd and .xmp output
	bool consoleSet = false, tickRateSet = false;
	int track = 0, lengthSeconds = 0;  // track 0: not given
	using Format = psx::Format;
	std::vector<fs::path> paths;
	for(int i = 1; i < argc; ++i)
	{
		fs::path arg(argv[i]);
		if(options && arg == "--")
			options = false;
		else if(options && (arg == "-h" || arg == "--help"))
		{
			std::cout << usage;
			return 0;
		} else if(options && (arg == "-c" || arg == "--compatibility"))
			compatibility = true;
		else if(options && arg == "--opl")
			toOPL = true;
		else if(options && arg == "--emulate")
			emulate = true;
		else if(options && arg == "--console")
		{
			if(++i == argc || !argv[i][0]) throw std::invalid_argument("Missing option value.");
			console = Lower(fs::path(argv[i]).string());
			if(!conv::IsNuggetConsole(console)) throw std::invalid_argument("Expected --console ps1, ps2, dc, n64, gba or ds.");
			consoleSet = true;
		}
		else if(options && arg == "--game")
		{
			if(++i == argc || !argv[i][0]) throw std::invalid_argument("Missing option value.");
			const auto name = fs::path(argv[i]).u8string();
			n64Game.assign(name.begin(), name.end());
		}
		else if(options && (arg == "--track" || arg == "--length" || arg == "--n64-rate"))
		{
			if(++i == argc || !argv[i][0]) throw std::invalid_argument("Missing option value.");
			const auto value = fs::path(argv[i]).string();
			int n = 0;
			auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), n);
			if(ec != std::errc{} || ptr != value.data() + value.size() || n < 1) throw std::invalid_argument(arg.string() + " needs a positive whole number.");
			if(arg == "--n64-rate")
			{
				// libaudio's synthesizer runs from 8 kHz up to the AI's 48 kHz.
				if(n < 8000 || n > 48000) throw std::invalid_argument("--n64-rate must be between 8000 and 48000 Hz.");
				n64Rate = static_cast<unsigned>(n);
			} else
				(arg == "--track" ? track : lengthSeconds) = n;
		}
		else if(options && (arg == "--soundfont" || arg == "--preview"))
		{
			if(++i == argc || !argv[i][0]) throw std::invalid_argument("Missing option value.");
			if(arg == "--soundfont")
				soundBank = argv[i];
			else
			{
				chip.preview = argv[i];
				chipFlags = true;
			}
		} else if(options && arg == "--midi-bank")
		{
			if(++i == argc || !argv[i][0]) throw std::invalid_argument("Missing option value.");
			const auto value = Lower(fs::path(argv[i]).string());
			if(value != "sf2" && value != "dls") throw std::invalid_argument("Expected --midi-bank sf2 or dls.");
			dlsBank = value == "dls";
			midiFlags = true;
		} else if(options && (arg == "--chips" || arg == "--alloc" || arg == "--map" || arg == "--prio" || arg == "--adlib" || arg == "--tick-rate"))
		{
			if(++i == argc || !argv[i][0]) throw std::invalid_argument("Missing option value.");
			const auto value = Lower(fs::path(argv[i]).string());
			// Voice allocation also applies to MIDI export; the tick rate also to .spd.
			if(arg == "--tick-rate")
				tickRateSet = true;
			else
				(arg == "--alloc" || arg == "--prio" ? midiFlags : chipFlags) = true;
			if(arg == "--chips")
			{
				std::stringstream list(value);
				for(std::string name; std::getline(list, name, ',');)
					if(!name.empty()) chip.chips.push_back(name);
			} else if(arg == "--alloc")
			{
				if(value != "fixed" && value != "priority") throw std::invalid_argument("Expected --alloc fixed or priority.");
				chip.priority = value == "priority";
			} else if(arg == "--map")
				chip.maps.push_back(SplitAssignment(value, "--map"));
			else if(arg == "--prio")
			{
				auto [src, num] = SplitAssignment(value, "--prio");
				int prio = 0;
				auto [ptr, ec] = std::from_chars(num.data(), num.data() + num.size(), prio);
				if(ec != std::errc{} || ptr != num.data() + num.size()) throw std::invalid_argument("--prio needs a whole number.");
				chip.priorities.push_back({src, prio});
			} else if(arg == "--adlib")
				chip.adlib = value;
			else
			{
				chip.tickRate = std::atof(value.c_str());
				if(!(chip.tickRate >= 1 && chip.tickRate <= 1000)) throw std::invalid_argument("--tick-rate must be between 1 and 1000 Hz.");
			}
		} else if(options && (arg == "--psx" || arg == "--bank" || arg == "--stretch" || arg == "--reverb"))
		{
			if(++i == argc || !argv[i][0]) throw std::invalid_argument("Missing option value.");
			auto value = fs::path(argv[i]).string();
			psxFlags = true;
			psxOther = psxOther || arg != "--reverb";
			if(arg == "--psx")
			{
				if(value == "page")
					ps.format = Format::Page;
				else if(value == "packed")
					ps.format = Format::Packed;
				else if(value == "hit")
					ps.format = Format::Hit;
				else if(value == "nugget")
					ps.format = Format::Nugget;
				else
					throw std::invalid_argument("Expected --psx page, packed, hit or nugget.");
			} else if(arg == "--bank")
			{
				bankSet = true;
				if(value != "xmh" && value != "vag" && value != "vab" && value != "all")
					throw std::invalid_argument("Unknown Page bank format.");
				ps.bank = value;
			} else if(arg == "--stretch")
				ps.stretch = value;
			else
				ps.reserve = Reserve(value);
		} else if(options && (arg == "-f" || arg == "--fit"))
			ps.fit = true;
		else if(options && arg == "--only-if-shrunk")
			ps.fit = ps.onlyIfShrunk = true;
		else if(options && arg == "--no-ping-pong")
			ps.pingPong = false;
		else if(options && arg == "--split")
			ps.split = true;
		else if(options && (arg == "--adpcm" || arg == "--pcm8" || arg == "--pcm16"))
		{
			const auto name = arg.string().substr(2);
			if(!seqEncoding.empty() && seqEncoding != name) throw std::invalid_argument("Choose one of --adpcm, --pcm8 and --pcm16.");
			seqEncoding = name;
		}
		else if(options && !arg.empty() && arg.native().front() == '-')
		{
			std::cerr << "Unknown option.\n"
					  << usage;
			return 2;
		} else
			paths.push_back(arg);
	}
	if(paths.size() != 2)
	{
		std::cerr << usage;
		return 2;
	}
	const auto ext = Extension(paths[1]);
	const bool midiOut = ext == ".mid" || ext == ".midi";
	const bool chipOut = IsChipOutput(ext);
	const bool seqOut = conv::IsSequenceOutput(ext);
	// .spd: --tick-rate is the dump's; elsewhere the chip song's.
	double spdTickRate = 240;
	if(tickRateSet && ext == ".spd")
	{
		spdTickRate = chip.tickRate;
		chip.tickRate = 0;
	} else if(tickRateSet)
		chipFlags = true;
	if(consoleSet && ext != ".psm" && ext != ".spd" && ext != ".xmp")
	{
		std::cerr << "--console applies to .xmp, .psm and .spd output.\n"
				  << usage;
		return 2;
	}
	if(ps.format == Format::None)
	{
		if(ext == ".hit") ps.format = Format::Hit;
		if(ext == ".xmp") ps.format = Format::Nugget;
	}
	const bool isPSX = ps.format != Format::None;
	const bool page = ps.format == Format::Page || ps.format == Format::Packed;
	if(((bankSet || !ps.pingPong) && !page) || (ps.split && ps.format != Format::Hit && !seqOut) || (!isPSX && (psxOther || (psxFlags && !seqOut) || (ps.fit && !chipOut && !seqOut) || ps.onlyIfShrunk)) || (page && ext != ".xm") || (ps.format == Format::Hit && ext != ".hit") || (ps.format == Format::Nugget && ext != ".xmp")
		|| (chipFlags && !chipOut) || (chipOut && (isPSX || compatibility)) || (midiFlags && !chipOut && !midiOut && !seqOut) || (dlsBank && !midiOut) || (midiOut && (isPSX || compatibility || ps.fit))
		|| (seqOut && (isPSX || compatibility)) || (!seqEncoding.empty() && !seqOut && ext != ".xmp")
		|| (n64Rate && ext != ".ctl" && !(console == "n64" && (ext == ".xmp" || ext == ".psm" || ext == ".spd"))))
	{
		std::cerr << usage;
		return 2;
	}
	chip.fit = ps.fit;
	ps.console = console;
	ps.encoding = seqEncoding;
	ps.n64Rate = n64Rate;
	if(ext == ".xmp" && console == "ps1" && !seqEncoding.empty() && seqEncoding != "adpcm")
		throw std::invalid_argument("--" + seqEncoding + " does not apply to PS1 .xmp output (SPU ADPCM).");
	const auto type = chipOut || midiOut || seqOut ? MOD_TYPE_IT : !isPSX ? OutputType(paths[1]) : ps.format == Format::Hit ? MOD_TYPE_MOD
																			   : MOD_TYPE_XM;
	if(type == MOD_TYPE_NONE || (compatibility && type != MOD_TYPE_IT && type != MOD_TYPE_XM))
	{
		std::cerr << "Unsupported output format or compatibility option.\n"
				  << usage;
		return 2;
	}
	// MOD, S3M, XM and IT players know only classic tempo, so MIDI input
	// for them (and for the PSX formats) is imported in classic tempo. MPTM
	// and the outputs played by OpenMPT itself keep modern tempo.
	MidiImportClassicTempo = !chipOut && !midiOut && !seqOut && type != MOD_TYPE_MPT;
	DeferredDiagnostics diagnostics(ps.onlyIfShrunk);
	if(!ps.onlyIfShrunk && fs::exists(paths[1]))
		throw std::runtime_error("Output already exists.");
	if(!chip.preview.empty() && fs::exists(chip.preview))
		throw std::runtime_error("Preview file already exists.");
	std::ifstream in(paths[0], std::ios::binary);
	if(!in)
		throw std::runtime_error("Cannot open input.");
	auto writeChipFiles = [&](const std::vector<conv::Output> &out) {
		std::vector<psx::Output> files;
		for(const auto &f : out) files.push_back({f.path, f.bytes});
		WriteFiles(files);
	};
	ConsoleLog log;
	// Console sequences: MIDI plus an SF2/DLS bank in the console's formats.
	const conv::SeqOptions seqOptions{ps.split, ps.fit, ps.reserve, seqEncoding, n64Rate, console, spdTickRate};
	auto writeSequence = [&](const std::string &midi, const std::string &bank) {
		writeChipFiles(conv::WriteSequenceOutput(midi, bank, paths[1], seqOptions));
	};
	auto sequenceFromTimeline = [&](const conv::Timeline &timeline) {
		const auto files = conv::BuildMidi(timeline, chip, paths[1], false, true);
		writeSequence(files[0].bytes, files[1].bytes);
	};
	auto song = std::make_unique<CSoundFile>();
	song->SetCustomLog(&log);
	FileReader inputFile;
	// VGMTrans: a collection (sequence, instruments, samples) becomes a MIDI
	// file and a bank. MIDI output writes both; other outputs load them like
	// MIDI input with a SoundFont.
	conv::SequencedSong sequenced;
	bool ripOptions = false;  // --track or --length for input that is not a rip
	bool canEmulate = false;  // the input has an emulator to fall back on
	// A rip names the song it plays; VGMTrans may find several and not know
	// which one (ambiguous). Other input takes the first song.
	bool ambiguous = false;
	auto readSequenced = [&]() {
		if(emulate) return false;
		const auto result = conv::ReadSequencedSong(paths[0], track, dlsBank, sequenced);
		ambiguous = result == conv::SequenceResult::Ambiguous;
		if(result != conv::SequenceResult::Found) return false;
		// VGMTrans repeats a warning for every event; show each kind once.
		std::vector<std::string> kinds;
		size_t hidden = 0;
		for(const auto &message : sequenced.messages)
		{
			const std::string kind = message.substr(0, message.find_first_of(":0123456789"));
			if(std::find(kinds.begin(), kinds.end(), kind) != kinds.end() || kinds.size() >= 8)
			{
				++hidden;
				continue;
			}
			kinds.push_back(kind);
			std::cerr << "VGMTrans: " << message << '\n';
		}
		if(hidden) std::cerr << "VGMTrans: " << hidden << " more messages like these.\n";
		std::cerr << "VGMTrans: " << sequenced.format << " song " << sequenced.index << " of " << sequenced.songs.size() << ", " << sequenced.name
				  << (sequenced.byTitle ? " (the rip's title)" : "") << ".\n";
		if(sequenced.songs.size() > 1 && track == 0 && !sequenced.byTitle) std::cerr << "Use --track N for another song.\n";
		if(lengthSeconds > 0) std::cerr << "Warning: --length does not apply to a sequence that VGMTrans reads (use --emulate to record a rip).\n";
		if(!soundBank.empty()) throw std::invalid_argument("--soundfont does not apply: VGMTrans makes the bank.");
		if(toOPL) throw std::invalid_argument("--opl applies to sound chip input such as Furnace, DefleMask or VGM.");
		return true;
	};
	auto writeSequenced = [&]() {
		auto bankPath = paths[1];
		bankPath.replace_extension(sequenced.dlsBank ? ".dls" : ".sf2");
		std::vector<psx::Output> files{{paths[1], std::string(sequenced.midi.begin(), sequenced.midi.end())}};
		if(!sequenced.bank.empty()) files.push_back({bankPath, std::string(sequenced.bank.begin(), sequenced.bank.end())});
		WriteFiles(files);
	};
	// False if OpenMPT cannot read VGMTrans's MIDI file (then the rip is
	// played instead, if it can be).
	auto loadSequenced = [&]() {
		std::istringstream midiStream(std::string(sequenced.midi.begin(), sequenced.midi.end()));
		std::istringstream bankStream(std::string(sequenced.bank.begin(), sequenced.bank.end()));
		FileReader midiFile = mpt::IO::make_FileCursor<mpt::PathString>(midiStream);
		FileReader bankFile = mpt::IO::make_FileCursor<mpt::PathString>(bankStream);
		if(!song->Create(midiFile, CSoundFile::loadNoPluginInstance) || song->GetType() != MOD_TYPE_MID)
		{
			song = std::make_unique<CSoundFile>();
			song->SetCustomLog(&log);
			std::cerr << "Warning: OpenMPT cannot read the MIDI file.\n";
			return false;
		}
		const unsigned instruments = song->GetNumInstruments();
		const unsigned missing = sequenced.bank.empty() ? instruments : ApplySoundBank(*song, midiFile, {}, paths[0], &bankFile);
		if(canEmulate && missing * 2 > instruments)
		{
			// VGMTrans found the sequence but not most of its samples.
			std::cerr << "Warning: VGMTrans's bank lacks " << missing << " of the song's " << instruments << " instruments, so the rip is played instead.\n";
			song = std::make_unique<CSoundFile>();
			song->SetCustomLog(&log);
			return false;
		}
		if(sequenced.bank.empty()) std::cerr << "Warning: VGMTrans made no instrument bank for this song.\n";
		if(midiOut)
		{
			writeSequenced();
			return true;
		}
		song->ChangeModTypeTo(song->GetBestSaveFormat(), false);
		return true;
	};
	bool fromSequence = false;
	{
		std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		canEmulate = conv::IsPsfFile(data) || conv::IsSsfFile(data) || conv::Is2sfFile(data) || conv::IsNcsfFile(data) || conv::IsGsfFile(data) || conv::IsUsfFile(data) || conv::IsSpcFile(data);
		if(ext == ".spd" && console == "ps1" && conv::IsPsfFile(data) && data[3] == 1)
		{
			// The PS1's own SPU writes, recorded with PSF SPU Player's converter.
			if(track > 1) throw std::invalid_argument("A PSF file holds one song, so --track does not apply.");
			if(!soundBank.empty()) throw std::invalid_argument("--soundfont applies to MIDI input.");
			if(ps.split || ps.fit || ps.reserve || !seqEncoding.empty()) throw std::invalid_argument("--split, --fit, --reverb and the encoding flags do not apply to a PSF recorded as .spd.");
			const std::string spd = conv::PsfToSpd(paths[0], spdTickRate, lengthSeconds);
			std::cerr << "SPD: recorded with PSF SPU Player's converter, " << spd.size() << " bytes.\n";
			WriteFiles({{paths[1], spd}});
			return 0;
		}
		const bool psfFamily = data.size() >= 16 && data.compare(0, 3, "PSF") == 0;
		if(conv::IsN64Rom(data))
		{
			// N64 ROMs: the N64 Soundbank Tool's game configuration finds the
			// banks and sequences; a song becomes MIDI with a DLS bank.
			if(emulate) throw std::invalid_argument("An N64 ROM has no emulator in the converter (USF rips do).");
			conv::N64Song n64;
			conv::ReadN64Song(paths[0], n64Game, track, n64);
			std::vector<std::string> shown;
			for(const auto &message : n64.messages)
				if(std::find(shown.begin(), shown.end(), message) == shown.end() && shown.size() < 8)
				{
					shown.push_back(message);
					std::cerr << "N64 Soundbank Tool: " << message << '\n';
				}
			std::cerr << "N64 Soundbank Tool: " << n64.game << ", song " << n64.index << " of " << n64.songs.size() << " (" << n64.name << ").\n";
			if(n64.songs.size() > 1 && track == 0) std::cerr << "Use --track N for another song.\n";
			if(lengthSeconds > 0) std::cerr << "Warning: --length does not apply to an N64 sequence.\n";
			if(!soundBank.empty()) throw std::invalid_argument("--soundfont does not apply: the N64 Soundbank Tool makes the bank.");
			sequenced.midi = std::move(n64.midi);
			MidiChannel10Melodic(sequenced.midi);
			sequenced.bank = std::move(n64.dls);
			sequenced.dlsBank = true;
			sequenced.name = n64.name;
			sequenced.songs = n64.songs;
			sequenced.index = n64.index;
			if(!MidiHasNotes(sequenced.midi))
				throw std::runtime_error("Song " + std::to_string(n64.index) + " of " + n64.game + " (" + n64.name + ") has no notes; the game has " + std::to_string(n64.songs.size()) + " songs (--track N).");
			if(seqOut)
			{
				writeSequence(std::string(sequenced.midi.begin(), sequenced.midi.end()), std::string(sequenced.bank.begin(), sequenced.bank.end()));
				return 0;
			}
			if(!loadSequenced()) throw std::runtime_error("OpenMPT cannot read the N64 song's MIDI file.");
			if(midiOut) return 0;
			fromSequence = true;
			data.clear();
		} else if(!n64Game.empty())
			throw std::invalid_argument("--game applies to N64 ROM input.");
		const bool emulated = canEmulate;
		if(fromSequence)
			;
		else if((psfFamily || conv::IsSpcFile(data)) && readSequenced() && loadSequenced())
		{
			if(midiOut) return 0;
			if(seqOut)
			{
				if(sequenced.bank.empty()) throw std::runtime_error("VGMTrans made no instrument bank for this song.");
				writeSequence(std::string(sequenced.midi.begin(), sequenced.midi.end()), std::string(sequenced.bank.begin(), sequenced.bank.end()));
				return 0;
			}
			fromSequence = true;
			data.clear();
		} else if(ambiguous && !emulated)
		{
			std::string list;
			for(size_t i = 0; i < sequenced.songs.size() && i < 40; ++i) list += "\n  " + std::to_string(i + 1) + ". " + sequenced.songs[i];
			throw std::invalid_argument("VGMTrans finds " + std::to_string(sequenced.songs.size()) + " songs in this rip and none has its title; choose one with --track N:" + list);
		} else if(psfFamily && !emulated)
			throw std::runtime_error(emulate ? "This PSF type (SNSF or another) has no emulator in the converter yet."
			                                 : "VGMTrans finds no song in this file, and its PSF type (SNSF or another) has no emulator in the converter yet.");
		else if(conv::IsPsfFile(data) || conv::IsSsfFile(data) || conv::Is2sfFile(data) || conv::IsNcsfFile(data) || conv::IsGsfFile(data) || conv::IsUsfFile(data))
		{
			if(ambiguous)
				std::cerr << "VGMTrans finds " << sequenced.songs.size() << " songs in this rip and none has its title, so it is played instead (--track N converts VGMTrans's Nth song).\n";
			// The sound chip's voices become a Timeline, like a captured chip song.
			if(track > 1) throw std::invalid_argument("A PSF, PSF2, SSF, DSF, 2SF, NCSF, GSF or USF file holds one song, so --track does not apply.");
			if(toOPL) throw std::invalid_argument("--opl applies to sound chip input such as Furnace, DefleMask or VGM.");
			if(!soundBank.empty()) throw std::invalid_argument("--soundfont applies to MIDI input.");
			const auto timeline = conv::IsPsfFile(data) ? conv::CapturePsf(data, paths[0], lengthSeconds, chip.tickRate)
				: conv::IsSsfFile(data)               ? conv::CaptureSsf(data, paths[0], lengthSeconds, chip.tickRate)
				: conv::Is2sfFile(data)               ? conv::Capture2sf(data, paths[0], lengthSeconds, chip.tickRate)
				: conv::IsGsfFile(data)               ? conv::CaptureGsf(data, paths[0], lengthSeconds, chip.tickRate)
				: conv::IsUsfFile(data)               ? conv::CaptureUsf(data, paths[0], lengthSeconds, chip.tickRate)
													  : conv::CaptureNcsf(data, paths[0], lengthSeconds, chip.tickRate);
			chip.tickRate = 0;
			if(chipOut)
			{
				writeChipFiles(conv::BuildChipSong(timeline, chip, paths[1]));
				return 0;
			}
			if(midiOut)
			{
				writeChipFiles(conv::BuildMidi(timeline, chip, paths[1], dlsBank));
				return 0;
			}
			if(seqOut)
			{
				sequenceFromTimeline(timeline);
				return 0;
			}
			BuildTrackerSong(timeline, *song, type);
			data.clear();
		} else if(conv::IsSpcFile(data))
		{
			if(ambiguous)
				std::cerr << "VGMTrans finds " << sequenced.songs.size() << " songs in this SPC, so it is played instead (--track N converts VGMTrans's Nth song).\n";
			// The SPC becomes a Furnace song on the SNES chip.
			if(track > 1) throw std::invalid_argument("An SPC file holds one song, so --track does not apply.");
			data = conv::SpcToFurnace(data, lengthSeconds, chip.tickRate);
			chip.tickRate = 0;
		} else if(conv::IsSidFile(data))
		{
			// The SID tune becomes a Furnace song on C64 chips.
			data = conv::SidToFurnace(data, track, lengthSeconds, chip.tickRate);
			chip.tickRate = 0;
		} else if(conv::IsChipMusicFile(data))
			data = conv::ChipMusicToVGM(paths[0], std::max(track, 1), lengthSeconds);
		else if(conv::IsSapFile(data))
			data = conv::SapToVGM(data, track, lengthSeconds);
		else if(conv::IsGymFile(data, paths[0]) && track == 0 && lengthSeconds <= 0)
			data = conv::GymToVGM(data);
		else if(track != 0 || lengthSeconds > 0)
			ripOptions = true;  // unless VGMTrans reads the file (below)
		const std::string ripOptionsError = "--track and --length apply to NSF, GBS, HES, KSS, SPC, SID, SAP, VGMTrans songs and similar input.";
		if(ripOptions && (conv::IsVGMFile(data) || conv::IsFurnaceFile(data)))
			throw std::invalid_argument(ripOptionsError);
		if(conv::IsVGMFile(data))
		{
			// The VGM becomes a Furnace song on the same chips. --tick-rate
			// applies to reading it.
			data = conv::VGMToFurnace(data, chip.tickRate);
			chip.tickRate = 0;
		}
		if(conv::IsFurnaceFile(data))
		{
			if(!soundBank.empty()) throw std::invalid_argument("--soundfont applies to MIDI input.");
			const bool reassign = !chip.chips.empty() || !chip.maps.empty() || !chip.priorities.empty() || !chip.adlib.empty()
				|| chip.priority || chip.tickRate > 0 || toOPL;
			if(toOPL && !chipOut && type != MOD_TYPE_S3M && type != MOD_TYPE_MPT)
				throw std::invalid_argument("--opl needs S3M, MPTM or sound chip output.");
			if(chipOut && !reassign)
			{
				// Keep the module's own chips.
				writeChipFiles(conv::ConvertFurnaceFile(data, chip, paths[0], paths[1]));
				return 0;
			}
			// Play the chip song and rebuild it from its voices.
			const auto timeline = conv::CaptureFurnace(data, paths[0], toOPL);
			if(chipOut)
			{
				writeChipFiles(conv::BuildChipSong(timeline, chip, paths[1]));
				return 0;
			}
			if(midiOut)
			{
				writeChipFiles(conv::BuildMidi(timeline, chip, paths[1], dlsBank));
				return 0;
			}
			if(seqOut)
			{
				sequenceFromTimeline(timeline);
				return 0;
			}
			BuildTrackerSong(timeline, *song, type);
		} else if(toOPL)
			throw std::invalid_argument("--opl applies to sound chip input such as Furnace, DefleMask or VGM.");
		in.clear();
		in.seekg(0);
	}
	if(song->GetType() == MOD_TYPE_NONE && !fromSequence)
	{
		inputFile = mpt::IO::make_FileCursor<mpt::PathString>(in);
		if(song->Create(inputFile, CSoundFile::loadNoPluginInstance))
		{
			if(ripOptions) throw std::invalid_argument("--track and --length apply to NSF, GBS, HES, KSS, SPC, SID, SAP, VGMTrans songs and similar input.");
			ApplySoundBank(*song, inputFile, soundBank, paths[0]);
			// Imported formats use the effect conventions of their preferred save format.
			song->ChangeModTypeTo(song->GetBestSaveFormat(), false);
		} else
		{
			// Raw data, RSN archives and MAME ROM sets: VGMTrans's scanners.
			if(!readSequenced() || !loadSequenced())
				throw std::runtime_error(emulate ? "Invalid or unsupported module." : "Invalid or unsupported module, and VGMTrans finds no song in it.");
			if(midiOut) return 0;
			if(seqOut)
			{
				if(sequenced.bank.empty()) throw std::runtime_error("VGMTrans made no instrument bank for this song.");
				writeSequence(std::string(sequenced.midi.begin(), sequenced.midi.end()), std::string(sequenced.bank.begin(), sequenced.bank.end()));
				return 0;
			}
		}
	}
	// Missing external samples can still carry a declared length. Never
	// advertise PCM bytes that won't be written to the intermediate file.
	for(SAMPLEINDEX i = 1; i <= song->GetNumSamples(); ++i)
	{
		auto &s = song->GetSample(i);
		if(s.nLength && !s.HasSampleData() && !s.uFlags[CHN_ADLIB])
		{
			s.nLength = 0;
			s.SanitizeLoops();
		}
	}
	if(seqOut)
	{
		if(!fromSequence)
		{
			// MIDI files keep their events and instruments.
			std::ifstream raw(paths[0], std::ios::binary);
			const std::string midi((std::istreambuf_iterator<char>(raw)), std::istreambuf_iterator<char>());
			if(!midi.compare(0, 4, "MThd") || (midi.size() > 12 && !midi.compare(0, 4, "RIFF") && !midi.compare(8, 4, "RMID")))
			{
				writeSequence(midi, MidiBankBytes(midi, paths[0], soundBank));
				return 0;
			}
		}
		std::vector<int> adlibSlots;
		for(SAMPLEINDEX i = 1; i <= song->GetNumSamples(); ++i)
			if(song->GetSample(i).uFlags[CHN_ADLIB]) adlibSlots.push_back(i);
		RenderOPLSamples(*song, MOD_TYPE_IT);
		sequenceFromTimeline(CaptureTimeline(*song, adlibSlots));
		return 0;
	}
	if(midiOut)
	{
		// The bank holds samples, so AdLib patches are sampled first.
		std::vector<int> adlibSlots;
		for(SAMPLEINDEX i = 1; i <= song->GetNumSamples(); ++i)
			if(song->GetSample(i).uFlags[CHN_ADLIB]) adlibSlots.push_back(i);
		RenderOPLSamples(*song, MOD_TYPE_IT);
		const auto timeline = CaptureTimeline(*song, adlibSlots);
		writeChipFiles(conv::BuildMidi(timeline, chip, paths[1], dlsBank));
		return 0;
	}
	if(chipOut)
	{
		// AdLib patches stay FM on FM chips. For a PCM chip, sample them first.
		std::vector<int> adlibSlots;
		if(!chip.adlib.empty() && !conv::IsFMChip(chip.adlib))
		{
			for(SAMPLEINDEX i = 1; i <= song->GetNumSamples(); ++i)
				if(song->GetSample(i).uFlags[CHN_ADLIB]) adlibSlots.push_back(i);
			RenderOPLSamples(*song, MOD_TYPE_IT);
		}
		const auto timeline = CaptureTimeline(*song, adlibSlots);
		writeChipFiles(conv::BuildChipSong(timeline, chip, paths[1]));
		return 0;
	}
	RenderOPLSamples(*song, type);
	// An instrument bank may have no song orders. The console readers
	// require at least one, so preserve silence with an empty pattern.
	if(isPSX && song->Order().GetLengthTailTrimmed() == 0)
	{
		const auto empty = song->Patterns.InsertAny(64);
		if(empty >= (type == MOD_TYPE_MOD ? 128 : 256))
			throw std::runtime_error("No pattern slot available for the empty order list.");
		song->Order().assign(1, empty);
		std::cerr << "No orders. Added a silent pattern for the PSX player.\n";
	}
	if(!song->ConvertModule(type))
		throw std::runtime_error("Module conversion failed.");
	if(isPSX)
	{
		auto exportPSX = [&](std::string module) {
			const auto files = psx::convert(std::move(module), paths[1], ps);
			diagnostics.finish(!files.empty());
			WriteFiles(files);
		};
		// XM2PSX copies FT2 headers verbatim, including the original loop
		// flags and instrument padding. Other imports use the compatibility writer.
		if(page && song->GetNumChannels() > 24)
			std::cerr << (ps.format == Format::Packed
				? "Warning: XM2PSX packed tracks omit events above channel 24.\n"
				: "Warning: Page track exceeds 24 SPU voices. Check player limits.\n");
		if(page && song->GetNumChannels() <= 32)
		{
			in.clear();
			in.seekg(0);
			char header[60]{};
			if(in.read(header, sizeof(header)) && std::string_view(header, 17) == "Extended Module: " && std::string_view(header + 38, 11) == "FastTracker" && header[58] == 4 && header[59] == 1)
			{
				std::string original(header, sizeof(header));
				original.append(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
				exportPSX(std::move(original));
				return 0;
			}
		}
		// A console's Nugget module has as many channels as its player voices.
		const CHANNELINDEX voices = ps.console == "gba" || ps.console == "ds" ? 16 : ps.console == "ps1" ? 24 : 32;
		if(!page || song->GetNumChannels() > 32) FitChannels(*song, page ? 24 : voices, ps.console == "ps1" || page ? "PSX" : "The " + ps.console + " .xmp");
		std::ostringstream stream(std::ios::binary);
		if(!Save(*song, stream, true) || !stream) throw std::runtime_error("Cannot create intermediate module.");
		exportPSX(stream.str());
		return 0;
	}
	const auto &specs = compatibility ? (type == MOD_TYPE_XM ? ModSpecs::xm : ModSpecs::it) : song->GetModSpecifications();
	const auto maxChannels = specs.channelsMax;
	if(song->GetNumChannels() > maxChannels)
		std::cerr << "Warning: Output format supports only " << maxChannels << " channels.\n";

	auto mode = std::ios::binary;
#ifdef __cpp_lib_ios_noreplace
	mode |= std::ios::noreplace;
#elif defined(_MSC_VER)
	mode |= std::ios::_Noreplace;
#endif
	std::ofstream out(paths[1], mode);
	if(!out)
		throw std::runtime_error("Cannot create output.");
	try
	{
		const bool saved = Save(*song, out, compatibility);
		out.close();
		if(!saved || !out)
			throw std::runtime_error("Failed to write module.");
	} catch(...)
	{
		out.close();
		std::error_code ignored;
		fs::remove(paths[1], ignored);
		throw;
	}
	if(const char *wav = std::getenv("CONV_TRACKER_WAV")) RenderModule(paths[1], wav);
	return 0;
}
}  // namespace
OPENMPT_NAMESPACE_END

#ifdef _WIN32
namespace
{
// A crash in an emulator core ends the process with exit code 3 and a
// message instead of waiting on Windows Error Reporting.
void CrashExit(const char *what, unsigned long code)
{
	char text[128];
	const int n = std::snprintf(text, sizeof(text), "openmpt-conv: crashed (%s 0x%08lX)\n", what, code);
	DWORD written = 0;
	if(n > 0) WriteFile(GetStdHandle(STD_ERROR_HANDLE), text, static_cast<DWORD>(n), &written, nullptr);
	if(const char *note = conv::N64CrashNote(); note && *note)
	{
		const int m = std::snprintf(text, sizeof(text), "openmpt-conv: ");
		WriteFile(GetStdHandle(STD_ERROR_HANDLE), text, static_cast<DWORD>(m), &written, nullptr);
		WriteFile(GetStdHandle(STD_ERROR_HANDLE), note, static_cast<DWORD>(std::strlen(note)), &written, nullptr);
		WriteFile(GetStdHandle(STD_ERROR_HANDLE), "\n", 1, &written, nullptr);
	}
	TerminateProcess(GetCurrentProcess(), 3);
}

LONG WINAPI CrashFilter(EXCEPTION_POINTERS *info)
{
	// The address as an offset into the executable, for the linker map
	// (openmpt-conv.map next to the build).
	if(info && info->ExceptionRecord)
	{
		char text[400];
		const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
		int n = std::snprintf(text, sizeof(text), "openmpt-conv: crash at openmpt-conv.exe+0x%llX",
			static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(info->ExceptionRecord->ExceptionAddress) - base));
#if defined(_M_X64)
		// The callers, unwound from the crash's context.
		if(info->ContextRecord)
		{
			CONTEXT context = *info->ContextRecord;
			for(int frame = 0; frame < 12 && n > 0 && n < static_cast<int>(sizeof(text)) - 32; ++frame)
			{
				DWORD64 imageBase = 0;
				auto *function = RtlLookupFunctionEntry(context.Rip, &imageBase, nullptr);
				if(!function) break;
				void *handlerData = nullptr;
				DWORD64 establisher = 0;
				RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, context.Rip, function, &context, &handlerData, &establisher, nullptr);
				if(!context.Rip) break;
				n += std::snprintf(text + n, sizeof(text) - n, " <- +0x%llX", static_cast<unsigned long long>(context.Rip - base));
			}
		}
#endif
		if(n > 0 && n < static_cast<int>(sizeof(text)) - 1) text[n++] = '\n';
		DWORD written = 0;
		if(n > 0) WriteFile(GetStdHandle(STD_ERROR_HANDLE), text, static_cast<DWORD>(std::min<int>(n, sizeof(text))), &written, nullptr);
	}
	CrashExit("exception", info && info->ExceptionRecord ? info->ExceptionRecord->ExceptionCode : 0);
	return EXCEPTION_EXECUTE_HANDLER;
}

void InvalidParameter(const wchar_t *, const wchar_t *, const wchar_t *, unsigned, uintptr_t)
{
	CrashExit("invalid parameter in the C runtime", 0);
}

void AbortSignal(int)
{
	CrashExit("abort", 0);
}

void InstallCrashHandler()
{
	SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
	SetUnhandledExceptionFilter(CrashFilter);
	ULONG stack = 64 * 1024;  // room for the filter after a stack overflow
	SetThreadStackGuarantee(&stack);
	_set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
	std::signal(SIGABRT, AbortSignal);
	_set_invalid_parameter_handler(InvalidParameter);
	_CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
	_CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
	_CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
	_CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
}

// CONV_CRASH_TEST=segv|abort|stack|terminate crashes on purpose (tests).
int CrashTest(int depth)
{
	volatile char pad[4096];
	pad[0] = static_cast<char>(depth);
	return depth > 0 ? CrashTest(depth + 1) + pad[0] : 0;
}

void RunCrashTest()
{
	const char *kind = std::getenv("CONV_CRASH_TEST");
	if(!kind) return;
	const std::string k = kind;
	if(k == "segv") *static_cast<volatile int *>(nullptr) = 1;
	if(k == "abort") std::abort();
	if(k == "stack") CrashTest(1);
	if(k == "terminate") std::terminate();
}
}  // namespace

int wmain(int argc, wchar_t **argv)
#else
int main(int argc, char **argv)
#endif
try
{
#ifdef _WIN32
	InstallCrashHandler();
	RunCrashTest();
#endif
	return OpenMPT::Run(argc, argv);
} catch(const std::invalid_argument &e)
{
	std::cerr << "openmpt-conv: " << e.what() << '\n';
	return 2;
} catch(const std::exception &e)
{
	std::cerr << "openmpt-conv: " << e.what() << '\n';
	return 1;
}
