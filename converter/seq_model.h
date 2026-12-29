#pragma once
// The common ground of the console sequence outputs (PS1 SEQ, PS2 SQ, SDAT,
// ...): a Standard MIDI file read into one event list, and a SoundFont 2 or
// DLS bank read into instruments of key/velocity zones over resolved samples
// (SF2 units, as John-Spier/sf2vab reads them). Every input reaches these
// writers as MIDI plus a bank: rips and tracker songs through BuildMidi,
// VGMTrans and N64 songs as made, MIDI files with their bank.
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace conv
{
struct MidiEvent
{
	enum Kind : uint8_t
	{
		NoteOff,  // first: note-offs sort before note-ons at the same tick
		NoteOn,
		Control,
		Program,
		Bend,
		Tempo,
		TimeSignature,
		Marker,
		SysEx,
	};
	uint32_t tick = 0;
	int track = 0, index = 0;  // file order, for stable sorting
	Kind kind = NoteOn;
	uint8_t channel = 0;  // 0-15, plus 16 for each MIDI port (FF 21) above the first
	uint8_t a = 0, b = 0; // key and velocity, controller and value, program, bend LSB/MSB
	uint32_t value = 0;   // tempo (us per quarter), time signature (numerator << 8 | log2 denominator)
	std::string text;     // marker text, SysEx data (without F0)
};

struct MidiSong
{
	int division = 480;  // ticks per quarter note
	std::vector<MidiEvent> events;  // by tick, note-offs first, then file order
	uint32_t endTick = 0;           // the last event or end-of-track
	bool hasTempo = false;
	int ports = 1;
};
// SMF formats 0, 1 and 2, also inside RIFF RMID. Throws if there is no MThd.
MidiSong ReadMidi(const std::string &data, std::vector<std::string> &warnings);
// Loop markers (loopStart/loopEnd, [ and ], or CC111 for the start), as ticks;
// start < 0 if the song has no loop start.
std::pair<int64_t, int64_t> FindMidiLoop(const MidiSong &song);
// Whether a GS "use for rhythm part" message (F0 41 10 42 12 40 1p 15 vv)
// sets the drum state of a channel: returns the channel (with the port's 16s
// added from base) and the state in drum, or -1.
int GsRhythmPart(const MidiEvent &sysex, bool &drum);

// A sample cut to what a zone plays: one-shots end at their end (with a
// short fade), looped samples at the loop end.
struct BankSample
{
	std::string name;
	std::vector<int16_t> pcm;
	double rate = 44100;
	bool looped = false;
	uint32_t loopStart = 0, loopEnd = 0;  // loopEnd == pcm.size() when looped
	int source = -1, partner = -1;        // source sample and its stereo partner
};

struct BankZone
{
	int keyLo = 0, keyHi = 127, velLo = 0, velHi = 127;
	int sample = -1;           // index into SoundBank::samples
	double root = 60;          // fractional key that plays the sample at its own pitch
	double scaleTuning = 100;  // cents a key (0: every key plays the root's pitch, as drums often do)
	double attenuation = 0;    // centibels, as in the bank
	double pan = 0;            // -500 (left) .. 500 (right)
	double attack = -12000, hold = -12000, decay = -12000, release = -12000;  // timecents
	double sustain = 0;        // centibels below full level
};

// The root a region covering only `key` (or keys around it) needs so that
// playing it at 100 cents a key sounds as the zone does there.
inline double RootAt(const BankZone &z, double key) { return key - (key - z.root) * z.scaleTuning / 100.0; }

struct BankInstrument
{
	std::string name;
	int bank = 0;  // 0-127 melodic (bank select MSB, or LSB if that is 0), 128 drum kits
	int program = 0;
	std::vector<BankZone> zones;
};

struct SoundBank
{
	bool dls = false;
	std::vector<BankSample> samples;
	std::vector<BankInstrument> instruments;
};
SoundBank ReadSoundBank(const std::string &data, std::vector<std::string> &warnings);
// The instrument for a bank and program, with sf2vab's fallbacks (bank 0 or
// kit 0, the program in another bank, the first instrument of its kind);
// nullptr if the bank has none of that kind.
const BankInstrument *FindInstrument(const SoundBank &bank, int msb, int program, bool drum, std::vector<std::string> &warnings);
// The zone that plays a key: of those covering velocity 100 (else any), the loudest.
const BankZone *ZoneFor(const BankInstrument &ins, int key);

// SF2 timecents to milliseconds (-12000 and below: 0).
double TimecentsToMs(double timecents);
// Windowed-sinc resampling (sf2vab's): a one-shot of `length` input points
// to outLength points; a looped sample to attackOut points before the loop
// (ending where the loop starts) and loopOut points of loop.
std::vector<int16_t> ResampleOneShot(const std::vector<int16_t> &pcm, size_t length, size_t outLength);
std::pair<std::vector<int16_t>, std::vector<int16_t>> ResampleLooped(const std::vector<int16_t> &pcm, size_t loopStart, size_t loopEnd, size_t attackOut, size_t loopOut);

// Adds a warning unless it is there already.
void Warn(std::vector<std::string> &warnings, const std::string &message);

// A song as tracks of notes with lengths, for sequence formats without
// note-offs (SSEQ, mp2k, Saturn SEQ, ...). Each MIDI channel that plays
// notes becomes a track (at most maxTracks: further ones share); the
// sustain pedal is applied to the note lengths; each instrument the song
// plays (bank, program, drum kit) gets a program number in order.
struct TrackEvent
{
	enum Kind : uint8_t
	{
		Note,        // a key, b velocity, length
		Program,     // a program number (TrackedSong::programs)
		Volume,      // a 0-127 (CC7)
		Expression,  // a 0-127 (CC11)
		Pan,         // a 0-127 (CC10)
		Bend,        // a -8192..8191
		BendRange,   // a semitones (RPN 0)
		Tempo,       // value us per quarter (on the first track)
	};
	uint32_t tick = 0;
	Kind kind = Note;
	int a = 0, b = 0;
	uint32_t length = 0, value = 0;
};
struct SongProgram
{
	int bank = 0, program = 0;
	bool drum = false;
	std::vector<int> notes;  // the keys it plays, sorted
	int bendRange = 2;       // the largest pitch bend range of the channels playing it
};
struct TrackedSong
{
	int division = 480;
	std::vector<std::vector<TrackEvent>> tracks;  // events by tick
	std::vector<SongProgram> programs;
	int64_t loopStart = -1, loopEnd = -1;  // ticks, from the loop markers
	uint32_t endTick = 0;
	uint32_t tempo = 500000;  // at tick 0
	int numerator = 4, denominator = 2;
};
TrackedSong TrackSong(const MidiSong &song, int maxTracks, std::vector<std::string> &warnings);
}  // namespace conv
