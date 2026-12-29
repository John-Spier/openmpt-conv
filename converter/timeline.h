#pragma once
// Tick-by-tick voice capture shared between the OpenMPT player (capture.cpp)
// and the Furnace song builder (chips.cpp). Neither engine's types appear here.
#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace conv
{
enum class Kind : uint8_t
{
	PCM,
	FM,  // OPL (AdLib) patch
};

struct Sample
{
	std::string name;
	std::vector<int16_t> pcm;  // mono
	double rate = 8363;        // reference playback rate
	int loopStart = -1, loopEnd = -1;
	bool pingPong = false;
};

// OpenMPT OPLPatch layout: modulator/carrier pairs for registers 20, 40, 60,
// 80 and E0, then the feedback/connection byte.
using Patch = std::array<uint8_t, 12>;

struct VoiceState
{
	int voice = -1;
	int source = -1;        // index into Timeline::samples or Timeline::patches
	bool trigger = false;   // the note (re)starts on this tick
	bool keyOff = false;    // FM key released or sample note faded
	double pitch = 0;       // PCM: playback rate in Hz. FM: tone frequency in Hz
	double volume = 0;      // PCM: linear amplitude 0...1. FM: tracker volume 0...1
	double pan = 0;         // -1 left ... 1 right
	uint32_t offset = 0;    // sample start offset on trigger
};

struct Voice
{
	Kind kind = Kind::PCM;
	bool adlib = false;     // FM voice, or PCM rendered from an AdLib patch
	int channel = 0;        // zero-based pattern channel that started the voice
	int instrument = 0;     // one-based OpenMPT instrument, 0 if none
	int sample = 0;         // one-based OpenMPT sample slot when the voice started
};

struct Tick
{
	double time = 0;        // seconds from the start
	std::vector<VoiceState> voices;
};

struct Timeline
{
	std::string title, author;
	std::vector<Sample> samples;
	std::vector<int> sampleSlot;  // OpenMPT slot of each captured sample
	std::vector<Patch> patches;
	std::vector<int> patchSlot;
	std::vector<int> adlibSlots;  // OpenMPT samples rendered from AdLib patches
	std::vector<Voice> voices;
	std::vector<Tick> ticks;
	size_t loopTick = 0;
	double tickRate = 50;   // rate of the first tick
	double length = 0;      // seconds
	int channels = 0;       // pattern channels
};

struct ChipOptions
{
	std::vector<std::string> chips;
	std::vector<std::pair<std::string, std::string>> maps;
	std::vector<std::pair<std::string, int>> priorities;
	std::string adlib;
	bool priority = false;
	bool fit = false;
	double tickRate = 0;
	std::filesystem::path preview;
};

struct Output
{
	std::filesystem::path path;
	std::string bytes;
};

// Capture ticks grouped onto a constant tick rate. Triggers are kept; other
// values come from the last capture tick in each output tick.
struct Frames
{
	std::vector<std::vector<VoiceState>> frames;
	size_t loop = 0;
};
Frames Resample(const Timeline &timeline, double rate);

// Play a Furnace-loadable module (.fur, .dmf, ...) and capture its voices.
// Chip instruments are sampled with Furnace's emulators at C-4; sample
// instruments keep their samples. With opl, FM instruments become 2-operator
// OPL patches instead.
Timeline CaptureFurnace(const std::string &data, const std::filesystem::path &input, bool opl);

// Build a Furnace song from the capture and write .fur or .vgm data.
std::vector<Output> BuildChipSong(const Timeline &timeline, const ChipOptions &options, const std::filesystem::path &output);
// Load a Furnace module and re-save it as .fur or .vgm.
std::vector<Output> ConvertFurnaceFile(const std::string &data, const ChipOptions &options, const std::filesystem::path &input, const std::filesystem::path &output);
// Write a Standard MIDI file plus a SoundFont 2 (or DLS) bank of the samples.
// quiet: no summary (the MIDI and bank are made for another writer).
std::vector<Output> BuildMidi(const Timeline &timeline, const ChipOptions &options, const std::filesystem::path &output, bool dls, bool quiet = false);
// Whether a --map or --prio source such as ch2, ins1-3 or adlib matches a voice.
bool MatchesSource(const std::string &source, const Voice &voice);
// NSF, NSFE, GBS, HES, KSS, NSD, SGC and ZXAY, recorded as VGM with nsf2vgm.
// track is a 1-based playlist position; seconds <= 0 uses the file's timing.
bool IsChipMusicFile(const std::string &data);
std::string ChipMusicToVGM(const std::filesystem::path &input, int track, int seconds);

// VGM or VGZ input, rebuilt as an uncompressed Furnace module on the same chips.
bool IsVGMFile(const std::string &data);
std::string VGMToFurnace(const std::string &data, double tickRate);
// SPC (SNES APU snapshot), played with game-music-emu and rebuilt as a
// Furnace module on the SNES chip. seconds <= 0 uses the ID666 length.
bool IsSpcFile(const std::string &data);
std::string SpcToFurnace(const std::string &data, int seconds, double tickRate);
// PSID or RSID tune, played with libsidplayfp and rebuilt as a Furnace module
// with a C64 system per SID. track 0 is the tune's start song.
// SAP (Atari 8-bit POKEY music), played with game-music-emu and recorded as a
// VGM. track 0 is the file's default song; seconds <= 0 uses its TIME tag.
bool IsSapFile(const std::string &data);
std::string SapToVGM(const std::string &data, int track, int seconds);
// GYM register log (Genesis), turned into a VGM.
bool IsGymFile(const std::string &data, const std::filesystem::path &path);
std::string GymToVGM(const std::string &data);
bool IsSidFile(const std::string &data);
std::string SidToFurnace(const std::string &data, int track, int seconds, double tickRate);
// PSF (PS1) and PSF2 (PS2), played with PSF SPU Player's core (Audio
// Overload's HLE BIOS and IOP with the PeOPS SPU/SPU2) and captured per SPU
// voice: samples are the ADPCM blocks a key-on plays, cut from SPU RAM.
// seconds <= 0 uses the length and fade tags. input locates _lib files.
bool IsPsfFile(const std::string &data);
Timeline CapturePsf(const std::string &data, const std::filesystem::path &input, int seconds, double tickRate);
// A PS1 PSF as a PS1 SPU dump (.spd): its own SPU writes and SPU RAM, recorded
// by PSF SPU Player's converter at tickRate Hz (seconds <= 0: the tags).
std::string PsfToSpd(const std::filesystem::path &input, double tickRate, int seconds);
// SSF (Saturn SCSP) and DSF (Dreamcast AICA), played with Highly Theoretical
// and captured per slot the same way.
bool IsSsfFile(const std::string &data);
Timeline CaptureSsf(const std::string &data, const std::filesystem::path &input, int seconds, double tickRate);
// 2SF (Nintendo DS), played with in_xsf's DeSmuME core and captured per SPU
// channel the same way.
bool Is2sfFile(const std::string &data);
Timeline Capture2sf(const std::string &data, const std::filesystem::path &input, int seconds, double tickRate);
// NCSF (Nintendo DS SDAT songs), sequenced with in_xsf's SSEQ player and
// captured per DS channel.
bool IsNcsfFile(const std::string &data);
Timeline CaptureNcsf(const std::string &data, const std::filesystem::path &input, int seconds, double tickRate);
// GSF (Game Boy Advance): in_xsf's VBA-M core; Game Boy channels as voices,
// each Direct Sound FIFO as one long sample.
bool IsGsfFile(const std::string &data);
Timeline CaptureGsf(const std::string &data, const std::filesystem::path &input, int seconds, double tickRate);
// USF (Nintendo 64): lazyusf2; the recording as two long samples (left, right).
bool IsUsfFile(const std::string &data);
Timeline CaptureUsf(const std::string &data, const std::filesystem::path &input, int seconds, double tickRate);
bool IsFurnaceFile(const std::string &data);
// Whether a --chips name is an FM chip (AdLib patches stay FM) or a PCM chip.
bool IsFMChip(const std::string &name);
std::string ChipList();
}  // namespace conv
