#pragma once
// Hardware sample voices recorded from an emulated sound chip (SPU, SCSP,
// AICA, ...): key-ons and voice snapshots every few output samples. The
// recording becomes a Timeline at the driver's tick rate.
#include "timeline.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace conv
{
struct LoggedNote
{
	int voice = 0;
	double time = 0;  // seconds
	int sample = -1;  // Timeline sample, -1 if the note is dropped
};

struct LoggedState
{
	uint32_t note = 0;     // index + 1 into VoiceLog::notes
	uint16_t voice = 0;
	bool release = false;  // envelope released
	float pitch = 0;       // playback rate in Hz
	float left = 0, right = 0;  // linear gains, 1 = the sample at full scale
};

struct VoiceLog
{
	int voices = 0;
	double frameLength = 0;               // seconds between snapshots
	std::vector<LoggedNote> notes;        // in time order
	std::vector<LoggedState> states;      // active voices of each snapshot
	std::vector<uint32_t> frameStart;     // first state of snapshot k; one extra at the end
	std::vector<double> writes;           // register write times, for the tick rate
	uint64_t keep = ~uint64_t(0);         // voices to keep (debugging)

	// Start the next snapshot; it ends at (frameStart.size()) * frameLength.
	void BeginFrame() { frameStart.push_back(static_cast<uint32_t>(states.size())); }
	// Whether any snapshot of each of the first count notes is audible.
	std::vector<bool> Audible(size_t count) const;
};

// Build the Timeline. tickRate <= 0 picks twice the driver's write-burst rate
// (up to 150 Hz); fade > 0 fades the volume out over the last fade seconds
// after length.
Timeline BuildVoiceTimeline(const VoiceLog &log, std::vector<Sample> samples, double length, double fade, double tickRate);

// PSF container tags (PSF, PSF2, SSF, DSF, 2SF ...), names in lower case.
std::map<std::string, std::string> PsfTags(const std::string &file);
// "1:23:45.6", "3:25" or "205.5" in seconds; -1 if empty.
double PsfTime(const std::string &text);
// Recording length and fade from the tags; seconds > 0 overrides both (no
// fade). Without a length tag: 120 seconds.
void PsfLength(const std::map<std::string, std::string> &tags, int seconds, double &length, double &fade);

// Debugging aid: write each sample as a mono WAV into a folder.
void DumpSamples(const std::vector<Sample> &samples, const std::string &folder);
void WriteStereoWav(const std::string &path, const std::vector<int16_t> &pcm, int rate = 44100);
}  // namespace conv
