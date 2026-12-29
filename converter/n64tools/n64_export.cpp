// The N64 Soundbank Tool without its window. make_export.py copies the
// dialog's export methods into n64_export_methods.inc; this file declares
// them on CN64SoundbankExport, with stand-ins for the dialog's controls (a
// combo box holds its strings, a check box its state, a file dialog returns
// the path it is given), and drives them: load the game's configuration and
// ROM, list its songs, export one as MIDI and its bank as DLS to temporary
// files. Compiled against mfc_compat (or MFC) like the libraries.
#include "n64_prelude.h"
#include "api/n64_in.h"

#include <filesystem>
#include <stdexcept>

#ifdef _WIN32
#include <windows.h>
#elif defined(__linux__)
#include <unistd.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace n64midi
{
#include "N64MidiToolReader/N64MidiToolReader.h"
}
// flzh_rn.h and LZARIDecoder.h leave these behind.
#undef N
#undef F
#undef T
#undef THRESHOLD

namespace n64sound
{
#include "N64SoundToolReader/N64SoundToolReader.h"
#include "N64SoundLibrary/MidwayLZ.h"
#include "N64SoundLibrary/GECompression.h"
#undef N
#undef F
#undef T
#undef THRESHOLD
#include "vgmtrans2009/DLSFile.h"

using n64midi::CMidiParse;
using n64midi::CN64MidiToolReader;
using n64midi::MidiGameConfig;
using n64midi::SngDrumPaperMario;
using n64midi::SngInstrumentPaperMario;

// Stand-ins for the dialog's controls.
class CWndStandIn
{
public:
	std::string text;
	void ShowWindow(int) {}
	void EnableWindow(BOOL = TRUE) {}
	void SetWindowText(const char *t) { text = t ? t : ""; }
	void GetWindowText(CString &s) const { s = text.c_str(); }
};

class CComboBox : public CWndStandIn
{
public:
	std::vector<std::string> items;
	int selection = -1;
	int AddString(const char *s)
	{
		items.push_back(s ? s : "");
		return static_cast<int>(items.size()) - 1;
	}
	void ResetContent()
	{
		items.clear();
		selection = -1;
	}
	int SetCurSel(int i)
	{
		selection = i >= 0 && i < static_cast<int>(items.size()) ? i : -1;
		return selection;
	}
	int GetCurSel() const { return selection; }
	int GetCount() const { return static_cast<int>(items.size()); }
	void GetLBText(int i, CString &s) const { s = i >= 0 && i < static_cast<int>(items.size()) ? items[i].c_str() : ""; }
	void GetWindowText(CString &s) const { s = selection >= 0 ? items[selection].c_str() : text.c_str(); }
};

class CEdit : public CWndStandIn
{
};

class CStatic : public CWndStandIn
{
};

class CButton : public CWndStandIn
{
public:
	int check = 0;
	int GetCheck() const { return check; }
	void SetCheck(int c) { check = c; }
};

// File dialogs answer with the path the exporter sets.
std::string nextPath;
class CFileDialog
{
public:
	template<class... Args>
	CFileDialog(Args &&...) {}
	INT_PTR DoModal() { return nextPath.empty() ? IDCANCEL : IDOK; }
	CString GetPathName() const { return nextPath.c_str(); }
	CString GetFileName() const { return std::filesystem::path(nextPath).filename().string().c_str(); }
};
class CFolderDialog
{
public:
	INT_PTR DoModal() { return IDCANCEL; }  // writing every bank to a folder is not used
	CString GetPathName() const { return ""; }
};

// The two MIDI player helpers the DLS writers use (MidiPlayer.cpp; the
// player itself is DirectMusic).
typedef long TCENT;
typedef long PCENT;
class CMidiPlayer
{
public:
	float EADGameReleaseTimeSeconds[0x100];
	CMidiPlayer()
	{
#include "n64_ead_release.inc"
	}
	static double Log2(double n) { return std::log(n) / std::log(2.0); }
	static TCENT TimeSecondsToCents(double timeSeconds)
	{
		if(timeSeconds == 0)
			return (TCENT)0x80000000;
		return (TCENT)ceil((Log2(timeSeconds)) * 1200.0 * 65536.0);
	}
	static PCENT PitchHzToCents(double frequencyHz) { return (PCENT)(((Log2(frequencyHz / 440.0)) * 1200.0 + 6900.0) * 65536.0); }
};
struct MIDIINFO
{
	int unused;
};
#include "n64_midiplayer_types.inc"

// dls1.h (DirectMusic), for the DLS writers.
#ifndef F_RGN_OPTION_SELFNONEXCLUSIVE
#define F_RGN_OPTION_SELFNONEXCLUSIVE 0x0001
#endif

// N64SoundbankToolDlg.h's game configuration.
struct SoundfontBank
{
	int soundBankNumber;
	std::vector<int> midiNumbers;
};

struct GameConfig
{
	CString gameType;
	CString gameName;
	std::vector<SoundfontBank> soundfontBank;
	bool halfSamplingRate;
	float timeMultiplier;
	int samplingRate;
	bool overrideSamplingRate;
	std::vector<int> skipInstruments;
	unsigned long percussionOffset;
	unsigned long projOffset;
	unsigned long poolOffset;
	unsigned long projSize;
	unsigned long poolSize;
	unsigned long sDirOffset;
	unsigned long sDirSize;
	bool absoluteOffsets;

	GameConfig()
	{
		halfSamplingRate = false;
		timeMultiplier = 0.000001f;

		overrideSamplingRate = false;
		samplingRate = 22050;
		percussionOffset = 0;
		projOffset = 0;
		poolOffset = 0;
		projSize = 0;
		poolSize = 0;
		sDirOffset = 0xFFFFFFFF;
		sDirSize = 0;
		absoluteOffsets = false;
	}
};

class CN64SoundbankExport
{
public:
	CN64SoundbankExport()
	{
		// OnInitDialog's defaults.
		mSeparateByInstrument.SetCheck(true);
		mTimeMultiplier.SetWindowText("0.000001");
		mOutputLoop.SetCheck(false);
		mOutputLoopCount.SetWindowText("1");
		mUseT1SamplingRate.SetCheck(true);
		compressed = false;
		romSize = 0;
		buffer = NULL;
		gameConfig = NULL;
		gameConfigSound = NULL;
		gameConfigMidi = NULL;
		countGames = countGamesSound = countGamesMidi = 0;
		midiPlayer = new CMidiPlayer();
	}
	~CN64SoundbankExport();
	void OnCancel() { throw std::runtime_error("The N64 tools' game configuration files (gameconfig*.ini) are missing next to the converter."); }
	void OnCbnSelchangeCombogame() {}

	CString FilterGameName(CString gameName);
	void InitializeSpecificGames();
	CString mainFolder;
	int countGames;
	GameConfig *gameConfig;
	int countGamesSound;
	SoundGameConfig *gameConfigSound;
	int countGamesMidi;
	MidiGameConfig *gameConfigMidi;
	CComboBox m_game;
	std::vector<t1Result> t1BankList;
	std::vector<ALBank *> alBankList;
	CN64AIFCAudio n64audio;
	void OnBnClickedButtonloadrom();
	int GetSizeFile(CString filename);
	CMidiPlayer *midiPlayer;
	void OnBnClickedButtonwritedlssoundfont();
	void ParseSoundMacroList(std::vector<Factor5SoundMacro> soundMacroList, std::map<int, Factor5ADSR> poolTables, int &sampleId, unsigned long &attackTime, unsigned long &decayTime, float &sustainPercentage, unsigned long &releaseTime, unsigned char &macroPan);
	bool WriteDLS(CString pathNameStr, std::vector<ALBank *> alBanks, std::vector<int> soundBankIndexes, bool combineBanks, FILE *outFileDebug = NULL);
	bool WriteDLSCombinedFactor5(CString pathNameStr, std::vector<ALBank *> alBanks, std::vector<int> soundBankIndexes, unsigned char *buffer, int romSize, unsigned long projOffset, unsigned long poolOffset, int projSize, int poolSize, FILE *outFileDebug, bool absoluteOffsets);
	bool WriteDLSGMBankPaperMario(CString pathNameStr, std::vector<ALBank *> alBanks, std::vector<int> soundBankIndexes, std::vector<int> instrumentIndex, std::vector<int> instrumentOffset, FILE *outFileDebug = NULL);
	bool WriteDLSCombinedPaperMario(CString pathNameStr, std::vector<ALBank *> alBanks, std::vector<int> soundBankIndexes, unsigned char *buffer, int romSize, unsigned long percussionOffset, std::vector<int> instrumentIndex, std::vector<int> instrumentOffset, FILE *outFileDebug = NULL);
	float Round(float value);
	CComboBox mMidi;
	bool compressed;
	unsigned char *buffer;
	int romSize;
	CMidiParse midiParse;
	std::string CStringToString(CString cstring);
	std::vector<MIDIINFO> midiInfos;
	CEdit mTimeMultiplier;
	CComboBox mSoundBankNumber;
	CButton mHalfSamplingRate;
	void OnCbnSelchangeCombosound();
	CButton mLoopPlayback;
	CButton mPreviewButton;
	CButton mStopButton;
	CEdit mSamplingRate;
	void OnBnClickedButtonwritedlssoundfont2();
	void OnBnClickedButtonexportmidi();
	CStatic mGameDescription;
	CButton mSeparateByInstrument;
	CEdit mOutputLoopCount;
	CButton mOutputLoop;
	int CEditControlToDecimalValue(CEdit *editControl);
	CButton mWriteDLSCombinedBanksButton;
	void OnBnClickedButtonwritedlssoundfont3();
	CButton mMergePreviewBanksCheck;
	CButton mExtendSmallerTracksToEnd;
	void OnBnClickedCheckextendloopstohighesttrack();
	void OnBnClickedCheckoutputloop();
	unsigned long CharArrayToLong(unsigned char *currentSpot);
	unsigned short CharArrayToShort(unsigned char *currentSpot);
	unsigned short Flip16Bit(unsigned short ShortValue);
	unsigned long Flip32Bit(unsigned long inLong);
	CButton mUseT1SamplingRate;
	void fprintfIfDebug(FILE *outFileDebug, char *format, ...);
#ifndef CONV_N64_MFC
	// The calls pass CStrings, which C variadic functions cannot take here.
	template<class... Args>
	void fprintfIfDebug(FILE *outFileDebug, const char *format, Args &&...args)
	{
		if(outFileDebug) (std::fprintf)(outFileDebug, format, CString::Pass(std::forward<Args>(args))...);
	}
#endif
	CButton mDebug;
	CComboBox mComboSongId;
};

#include "n64_export_methods.inc"
}  // namespace n64sound

namespace
{
std::filesystem::path ExecutableDir()
{
#ifdef _WIN32
	char path[MAX_PATH * 4];
	const DWORD n = GetModuleFileNameA(nullptr, path, sizeof(path));
	if(n > 0 && n < sizeof(path)) return std::filesystem::path(std::string(path, n)).parent_path();
#elif defined(__linux__)
	char path[4096];
	const ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
	if(n > 0) return std::filesystem::path(std::string(path, static_cast<size_t>(n))).parent_path();
#elif defined(__APPLE__)
	uint32_t size = 0;
	_NSGetExecutablePath(nullptr, &size);
	std::string path(size, '\0');
	if(_NSGetExecutablePath(path.data(), &size) == 0) return std::filesystem::path(path.c_str()).parent_path();
#endif
	return std::filesystem::current_path();
}

std::vector<std::string> Tokens(const std::string &text)
{
	std::vector<std::string> out;
	std::string word;
	// Words split at spaces, punctuation and between letters and digits
	// ("KIDS2" is "kids 2").
	for(char c : text + " ")
	{
		const auto u = static_cast<unsigned char>(c);
		if(std::isalnum(u) && !word.empty() && !std::isdigit(u) != !std::isdigit(static_cast<unsigned char>(word.back())))
		{
			out.push_back(word);
			word.clear();
		}
		if(std::isalnum(u))
			word += static_cast<char>(std::tolower(u));
		else if(!word.empty())
		{
			out.push_back(word);
			word.clear();
		}
	}
	return out;
}

std::vector<uint8_t> ReadAll(const std::filesystem::path &path)
{
	std::ifstream in(path, std::ios::binary);
	return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::vector<std::string> *n64Messages = nullptr;

// A temporary file name no other converter process uses at the same time.
std::filesystem::path TempPath(const std::string &suffix)
{
	static std::mt19937_64 random{std::random_device{}() ^ static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count())};
	char name[64];
	(std::snprintf)(name, sizeof(name), "openmpt-conv-n64-%016llx", static_cast<UINT64>(random()));
	return std::filesystem::temp_directory_path() / (name + suffix);
}

// Sets a standard MIDI file's track count to the tracks it holds (some of
// the tool's files, such as Turok 2's, count more than they have, which
// OpenMPT refuses).
void FixMidiTrackCount(std::vector<uint8_t> &midi)
{
	if(midi.size() < 14 || memcmp(midi.data(), "MThd", 4)) return;
	auto u32 = [&](size_t at) { return static_cast<uint32_t>(midi[at]) << 24 | static_cast<uint32_t>(midi[at + 1]) << 16 | static_cast<uint32_t>(midi[at + 2]) << 8 | midi[at + 3]; };
	uint32_t count = 0;
	for(size_t pos = 8 + u32(4); pos + 8 <= midi.size(); pos += 8 + u32(pos + 4))
		count += !memcmp(midi.data() + pos, "MTrk", 4);
	if(count && count < (static_cast<uint32_t>(midi[10]) << 8 | midi[11]))
	{
		midi[10] = static_cast<uint8_t>(count >> 8);
		midi[11] = static_cast<uint8_t>(count);
	}
}

// Adds the tracks of a second standard MIDI file to the first as MIDI port 2
// (the N64 Soundbank Tool writes channels past the 16th to further files),
// with a GS "rhythm part off" message for that port's part 10 like the
// first port's (MidiChannel10Melodic in main.cpp). False if the files do
// not fit together.
bool AddMidiPort(std::vector<uint8_t> &midi, const std::vector<uint8_t> &extra)
{
	auto u16 = [](const std::vector<uint8_t> &d, size_t at) { return static_cast<uint32_t>(d[at] << 8 | d[at + 1]); };
	auto u32 = [](const std::vector<uint8_t> &d, size_t at) { return static_cast<uint32_t>(d[at]) << 24 | static_cast<uint32_t>(d[at + 1]) << 16 | static_cast<uint32_t>(d[at + 2]) << 8 | d[at + 3]; };
	if(midi.size() < 14 || extra.size() < 14 || memcmp(midi.data(), "MThd", 4) || memcmp(extra.data(), "MThd", 4) || u16(midi, 12) != u16(extra, 12))
		return false;
	// The tracks, each checked to parse.
	struct Track
	{
		size_t start, end;
	};
	std::vector<Track> tracks;
	for(size_t pos = 8 + u32(extra, 4); pos + 8 <= extra.size(); pos += 8 + u32(extra, pos + 4))
		if(!memcmp(extra.data() + pos, "MTrk", 4)) tracks.push_back({pos + 8, std::min(extra.size(), pos + 8 + u32(extra, pos + 4))});
	auto forEachStatus = [&](const Track &track, auto &&visit) {
		size_t at = track.start;
		uint8_t status = 0;
		auto varLen = [&]() {
			size_t value = 0;
			for(int i = 0; i < 4 && at < track.end; ++i)
			{
				const uint8_t b = extra[at++];
				value = (value << 7) | (b & 0x7F);
				if(!(b & 0x80)) break;
			}
			return value;
		};
		while(at < track.end)
		{
			varLen();
			if(at >= track.end) break;
			if(extra[at] & 0x80)
			{
				status = extra[at];
				if(status < 0xF0) visit(at);
				++at;
			}
			if(status == 0xFF)
			{
				if(at >= track.end) break;
				++at;
				at += varLen();
			} else if(status == 0xF0 || status == 0xF7)
			{
				at += varLen();
			} else if(status >= 0x80)
			{
				at += ((status >> 4) == 0xC || (status >> 4) == 0xD) ? 1 : 2;
			} else
			{
				return false;
			}
		}
		return true;
	};
	for(const auto &track : tracks)
		if(!forEachStatus(track, [](size_t) {})) return false;
	static const uint8_t port[] = {0x00, 0xFF, 0x21, 0x01, 0x01};
	static const uint8_t gs[] = {0x00, 0xF0, 0x0A, 0x41, 0x10, 0x42, 0x12, 0x40, 0x10, 0x15, 0x00, 0x1B, 0xF7};
	for(size_t i = 0; i < tracks.size(); ++i)
	{
		const auto &track = tracks[i];
		const uint32_t length = static_cast<uint32_t>(track.end - track.start + sizeof(port) + (i ? 0 : sizeof(gs)));
		const uint8_t header[] = {'M', 'T', 'r', 'k', static_cast<uint8_t>(length >> 24), static_cast<uint8_t>(length >> 16), static_cast<uint8_t>(length >> 8), static_cast<uint8_t>(length)};
		midi.insert(midi.end(), std::begin(header), std::end(header));
		midi.insert(midi.end(), std::begin(port), std::end(port));
		if(!i) midi.insert(midi.end(), std::begin(gs), std::end(gs));
		midi.insert(midi.end(), extra.begin() + track.start, extra.begin() + track.end);
	}
	const uint32_t count = u16(midi, 10) + static_cast<uint32_t>(tracks.size());
	midi[8] = 0;
	midi[9] = 1;  // format 1
	midi[10] = static_cast<uint8_t>(count >> 8);
	midi[11] = static_cast<uint8_t>(count);
	return true;
}

// File names with their numbers in order: "x_Segment2" before "x_Segment10".
bool NaturalLess(const std::string &a, const std::string &b)
{
	size_t i = 0, j = 0;
	while(i < a.size() && j < b.size())
	{
		if(std::isdigit(static_cast<unsigned char>(a[i])) && std::isdigit(static_cast<unsigned char>(b[j])))
		{
			size_t ie = i, je = j;
			while(ie < a.size() && std::isdigit(static_cast<unsigned char>(a[ie]))) ++ie;
			while(je < b.size() && std::isdigit(static_cast<unsigned char>(b[je]))) ++je;
			const auto na = std::stoull(a.substr(i, ie - i)), nb = std::stoull(b.substr(j, je - j));
			if(na != nb) return na < nb;
			i = ie;
			j = je;
		} else
		{
			if(a[i] != b[j]) return a[i] < b[j];
			++i;
			++j;
		}
	}
	return a.size() - i < b.size() - j;
}
}  // namespace

int ConvN64Message(const char *text, unsigned type)
{
	const std::string message = text ? text : "";
	if(n64Messages)
		n64Messages->push_back(message);
	else
		(std::fprintf)(stderr, "N64 tools: %s\n", message.c_str());
	// Questions (MB_YESNO and the like) are answered "no".
	return (type & 0x0F) ? IDNO : IDOK;
}

namespace conv
{
namespace
{
char crashNote[300];
}

const char *N64CrashNote()
{
	return crashNote;
}

bool IsN64Rom(const std::string &data)
{
	if(data.size() < 0x1000) return false;
	const auto *d = reinterpret_cast<const uint8_t *>(data.data());
	return (d[0] == 0x80 && d[1] == 0x37 && d[2] == 0x12 && d[3] == 0x40)    // z64
		|| (d[0] == 0x37 && d[1] == 0x80 && d[2] == 0x40 && d[3] == 0x12)    // v64
		|| (d[0] == 0x40 && d[1] == 0x12 && d[2] == 0x37 && d[3] == 0x80);  // n64
}

void ReadN64Song(const std::filesystem::path &rom, const std::string &game, int track, N64Song &song)
{
	using namespace n64sound;
	n64Messages = &song.messages;
	struct ClearNote
	{
		~ClearNote() { crashNote[0] = 0; }
	} clearNote;
	struct Detach
	{
		~Detach()
		{
			n64Messages = nullptr;
			nextPath.clear();
		}
	} detach;
	auto tool = std::make_unique<CN64SoundbankExport>();
	auto folder = ExecutableDir().string();
	if(!folder.empty() && folder.back() != '/' && folder.back() != '\\') folder += static_cast<char>(std::filesystem::path::preferred_separator);
	tool->mainFolder = folder.c_str();
	if(!std::filesystem::exists(ExecutableDir() / "gameconfig.ini")) tool->OnCancel();
	tool->InitializeSpecificGames();

	// The Soundbank Tool's ROM loader takes z64 and v64; make n64 images z64.
	auto image = ReadAll(rom);
	std::filesystem::path romPath = rom;
	std::filesystem::path swapped;
	if(image.size() >= 4 && image[0] == 0x40)
	{
		for(size_t i = 0; i + 3 < image.size(); i += 4)
		{
			std::swap(image[i], image[i + 3]);
			std::swap(image[i + 1], image[i + 2]);
		}
		swapped = TempPath(".z64");
		std::ofstream(swapped, std::ios::binary).write(reinterpret_cast<const char *>(image.data()), static_cast<std::streamsize>(image.size()));
		romPath = swapped;
	} else if(image.size() >= 4 && image[0] == 0x37)
	{
		for(size_t i = 0; i + 1 < image.size(); i += 2) std::swap(image[i], image[i + 1]);
	}
	struct RemoveTemp
	{
		std::filesystem::path path;
		~RemoveTemp()
		{
			std::error_code ec;
			if(!path.empty()) std::filesystem::remove(path, ec);
		}
	} removeSwapped{swapped};

	// The game: by name, or the configuration that best matches the ROM's
	// internal name, region and file name.
	const auto &names = tool->m_game.items;
	int chosen = -1;
	if(!game.empty())
	{
		std::vector<int> partial;
		for(size_t i = 0; i < names.size(); ++i)
		{
			if(CString(names[i].c_str()).CompareNoCase(game.c_str()) == 0) chosen = static_cast<int>(i);
			CString lower = names[i].c_str(), part = game.c_str();
			lower.MakeLower();
			part.MakeLower();
			if(lower.Find(part) >= 0) partial.push_back(static_cast<int>(i));
		}
		if(chosen < 0 && partial.size() == 1) chosen = partial[0];
		if(chosen < 0)
		{
			std::string list;
			for(size_t i = 0; i < partial.size() && i < 30; ++i) list += "\n  " + names[partial[i]];
			throw std::invalid_argument(partial.empty() ? "No N64 Soundbank Tool game is named like \"" + game + "\"." : "Several N64 Soundbank Tool games match \"" + game + "\"; give the whole name:" + list);
		}
	} else
	{
		// Names without their tags: "(U)", "(V1.1)", "[!]", "(En,Fr)" ...
		auto baseTokens = [](std::string text) {
			std::string out;
			int depth = 0;
			for(char ch : text)
			{
				if(ch == '(' || ch == '[') ++depth;
				else if(ch == ')' || ch == ']') depth = std::max(0, depth - 1);
				else if(!depth) out += ch;
			}
			return Tokens(out);
		};
		auto tagTokens = [](std::string text) {
			std::string out;
			int depth = 0;
			for(char ch : text)
			{
				if(ch == '(' || ch == '[') ++depth, out += ' ';
				else if(ch == ')' || ch == ']') depth = std::max(0, depth - 1), out += ' ';
				else if(depth) out += ch;
			}
			return Tokens(out);
		};
		const std::string header(reinterpret_cast<const char *>(image.data()) + 0x20, 20);
		const char country = image.size() > 0x3E ? static_cast<char>(image[0x3E]) : 0;
		const int version = image.size() > 0x3F ? image[0x3F] : 0;
		const auto stem = rom.stem().string();
		const auto fileTokens = baseTokens(stem), fileTags = tagTokens(stem), headerTokens = Tokens(header);
		std::vector<std::string> romTokens = fileTokens;
		romTokens.insert(romTokens.end(), headerTokens.begin(), headerTokens.end());
		// The region from the header (or the file's tags), as the configuration's tag.
		std::string region = country == 'E' ? "u" : country == 'J' ? "j" : (country == 'P' || country == 'D' || country == 'F' || country == 'I' || country == 'S' || country == 'X' || country == 'Y' || country == 'U') ? "e" : "";
		for(const auto &t : fileTags)
			if(region.empty()) region = t == "usa" ? "u" : t == "japan" ? "j" : t == "europe" ? "e" : "";
		auto joined = [](const std::vector<std::string> &t) {
			std::string s;
			for(const auto &w : t) s += w;
			return s;
		};
		const std::string fileJoined = joined(fileTokens), headerJoined = joined(headerTokens);
		std::vector<std::pair<double, int>> scores;
		for(size_t i = 0; i < names.size(); ++i)
		{
			const auto ct = baseTokens(names[i]), tags = tagTokens(names[i]);
			if(ct.empty()) continue;
			auto in = [](const std::vector<std::string> &set, const std::string &w) { return std::find(set.begin(), set.end(), w) != set.end(); };
			// A word of the configuration's name is in the ROM's name, or (from
			// three letters) part of it written together: "Space Station" in
			// "Spacestation".
			auto inRom = [&](const std::string &w) {
				return in(romTokens, w) || (w.size() >= 3 && (fileJoined.find(w) != std::string::npos || headerJoined.find(w) != std::string::npos));
			};
			int covered = 0, fileCovered = 0;
			for(const auto &w : ct) covered += inRom(w);
			for(const auto &w : fileTokens) fileCovered += in(ct, w);
			if(!covered) continue;
			double s = 100.0 * covered / ct.size() + (fileTokens.empty() ? 0 : 50.0 * fileCovered / fileTokens.size());
			const auto cj = joined(ct);
			if(cj == fileJoined || cj == headerJoined) s += 40;
			// The configuration's regions ("(U)", "(JU)", "(G)" ...) must
			// include the ROM's, where both are known.
			std::string regions;
			for(const auto &tag : tags)
				if(tag.size() <= 3 && tag.find_first_not_of("ujegfsi") == std::string::npos) regions += tag;
			const char *accept = region == "u" ? "u" : region == "j" ? "j" : region == "e" ? "egfsi" : "";
			const bool regionOk = !*accept || regions.empty() || regions.find_first_of(accept) != std::string::npos;
			if(*accept && !regions.empty() && regionOk) s += 15;
			// The version byte: 0 is the first release, named without "(V1.0)" too.
			if(names[i].find("(V1." + std::to_string(version) + ")") != std::string::npos || (version == 0 && names[i].find("(V1.") == std::string::npos)) s += 3;
			for(const char *odd : {"proto", "prototype", "beta", "demo", "kiosk", "hack", "speech", "sfx", "unreleased", "lodgenet", "vc", "gc", "debug"})
				if((in(tags, odd) || in(ct, odd)) && !in(fileTags, odd) && !in(fileTokens, odd)) s -= 30;
			// Every word of the configuration's name must be in the ROM's
			// (so "Snowboard Kids 2" is not "Snowboard Kids").
			if(covered == static_cast<int>(ct.size()) && regionOk) s += 1000;
			scores.emplace_back(s, static_cast<int>(i));
		}
		std::stable_sort(scores.begin(), scores.end(), [](auto a, auto b) { return a.first > b.first; });
		if(std::getenv("CONV_N64_DEBUG"))
			for(size_t i = 0; i < scores.size() && i < 5; ++i) (std::fprintf)(stderr, "game score %.1f %s\n", scores[i].first, names[scores[i].second].c_str());
		if(!scores.empty() && scores[0].first >= 1100 && (scores.size() == 1 || scores[0].first > scores[1].first || names[scores[0].second] == names[scores[1].second])) chosen = scores[0].second;
		if(chosen < 0)
		{
			std::string list;
			for(size_t i = 0; i < scores.size() && i < 15; ++i) list += "\n  " + names[scores[i].second];
			throw std::invalid_argument(scores.empty() ? "No N64 Soundbank Tool game matches this ROM; name it with --game." : "Which N64 game is this? Choose with --game:" + list);
		}
	}
	tool->m_game.SetCurSel(chosen);
	song.game = names[chosen];

	nextPath = romPath.string();
	(std::snprintf)(crashNote, sizeof(crashNote), "The N64 Soundbank Tool crashed reading the ROM as %s; --game chooses another game.", song.game.c_str());
	tool->OnBnClickedButtonloadrom();
	if(!tool->buffer) throw std::runtime_error("The N64 Soundbank Tool cannot read the ROM as " + song.game + ".");
	if(std::getenv("CONV_N64_DEBUG"))
	{
		(std::fprintf)(stderr, "banks %zu, bank list %d:", tool->alBankList.size(), tool->mSoundBankNumber.GetCount());
		for(const auto &s : tool->mSoundBankNumber.items) (std::fprintf)(stderr, " [%s]", s.c_str());
		(std::fprintf)(stderr, "\n");
	}

	// The songs: each bank's MIDI list (OnCbnSelchangeCombosound), each
	// song once, with the bank that lists it first.
	struct Entry
	{
		int bank, midi;
		std::string text;
	};
	std::vector<Entry> entries;
	for(int b = 0; b < tool->mSoundBankNumber.GetCount(); ++b)
	{
		tool->mSoundBankNumber.SetCurSel(b);
		tool->mMidi.ResetContent();
		tool->OnCbnSelchangeCombosound();
		if(std::getenv("CONV_N64_DEBUG")) (std::fprintf)(stderr, "bank %d: %d songs\n", b, tool->mMidi.GetCount());
		for(int m = 0; m < tool->mMidi.GetCount(); ++m)
		{
			const auto &text = tool->mMidi.items[m];
			if(std::none_of(entries.begin(), entries.end(), [&](const Entry &e) { return e.text == text; })) entries.push_back({b, m, text});
		}
	}
	if(entries.empty()) throw std::runtime_error("The N64 Soundbank Tool finds no songs for " + song.game + ".");
	for(const auto &e : entries) song.songs.push_back(e.text);
	const int index = track > 0 ? track : 1;
	if(index > static_cast<int>(entries.size()))
		throw std::invalid_argument(song.game + " has " + std::to_string(entries.size()) + " songs, so --track " + std::to_string(index) + " does not exist.");
	const auto &entry = entries[index - 1];
	song.index = index;
	song.name = entry.text;
	while(!song.name.empty() && std::isspace(static_cast<unsigned char>(song.name.back()))) song.name.pop_back();

	tool->mSoundBankNumber.SetCurSel(entry.bank);
	tool->mMidi.ResetContent();
	tool->OnCbnSelchangeCombosound();
	tool->mMidi.SetCurSel(entry.midi);
	const auto temp = TempPath("");
	RemoveTemp removeMidi{temp.string() + ".mid"}, removeBank{temp.string() + ".dls"};
	nextPath = removeMidi.path.string();
	// Paper Mario's songs are segments made of parts; the tool joins each
	// segment's parts with its "extend smaller tracks" option.
	for(int x = 0; x < tool->countGamesMidi; ++x)
	{
		if(tool->FilterGameName(tool->gameConfigMidi[x].gameName).CompareNoCase(tool->FilterGameName(CString(song.game.c_str()))) != 0) continue;
		if(tool->gameConfigMidi[x].gameType.CompareNoCase("PaperMario") == 0) tool->mExtendSmallerTracksToEnd.SetCheck(1);
		break;
	}
	tool->OnBnClickedButtonexportmidi();
	// Songs in several segments (Paper Mario) come as "NAME_Segment0.mid"
	// and so on, and channels past the 16th as "NAME_AdditionalPart1.mid".
	struct RemoveAll
	{
		std::vector<std::filesystem::path> paths;
		~RemoveAll()
		{
			for(const auto &path : paths)
			{
				std::error_code ec;
				std::filesystem::remove(path, ec);
			}
		}
	} parts;
	{
		std::error_code ec;
		const auto prefix = temp.filename().string() + "_";
		for(const auto &entry : std::filesystem::directory_iterator(temp.parent_path(), ec))
		{
			const auto name = entry.path().filename().string();
			if(name.size() > prefix.size() + 4 && !name.compare(0, prefix.size(), prefix) && !name.compare(name.size() - 4, 4, ".mid"))
				parts.paths.push_back(entry.path());
		}
	}
	std::sort(parts.paths.begin(), parts.paths.end(), [](const auto &a, const auto &b) { return NaturalLess(a.filename().string(), b.filename().string()); });
	std::vector<std::filesystem::path> segments;
	for(const auto &part : parts.paths)
		if(part.filename().string().find("_AdditionalPart") == std::string::npos) segments.push_back(part);
	std::filesystem::path midiPath = removeMidi.path;
	std::error_code exists;
	if(!std::filesystem::exists(midiPath, exists) && !segments.empty())
	{
		midiPath = segments.front();
		if(segments.size() > 1)
			song.messages.push_back("The song has " + std::to_string(segments.size()) + " segments; the first is converted.");
	}
	// The chosen file's further parts: the first becomes MIDI port 2.
	std::vector<std::filesystem::path> extraParts;
	{
		auto stem = midiPath.filename().string();
		stem = stem.substr(0, stem.size() - 4) + "_AdditionalPart";
		for(const auto &part : parts.paths)
			if(!part.filename().string().compare(0, stem.size(), stem)) extraParts.push_back(part);
	}
	nextPath = removeBank.path.string();
	tool->OnBnClickedButtonwritedlssoundfont();
	song.midi = ReadAll(midiPath);
	FixMidiTrackCount(song.midi);
	if(!extraParts.empty() && !song.midi.empty())
	{
		auto extra = ReadAll(extraParts.front());
		FixMidiTrackCount(extra);
		if(!AddMidiPort(song.midi, extra))
			song.messages.push_back("The song has more than 16 channels; the others are in a MIDI file that cannot be added.");
		if(extraParts.size() > 1)
			song.messages.push_back("The song has more than 32 channels; only the first 32 are converted.");
	}
	song.dls = ReadAll(removeBank.path);
	if(const char *dump = std::getenv("CONV_N64_DUMP"))
	{
		std::error_code ec;
		std::ofstream(std::filesystem::path(dump) / "n64.mid", std::ios::binary).write(reinterpret_cast<const char *>(song.midi.data()), static_cast<std::streamsize>(song.midi.size()));
		for(const auto &part : parts.paths)
			std::filesystem::copy_file(part, std::filesystem::path(dump) / ("n64" + part.filename().string().substr(temp.filename().string().size())), std::filesystem::copy_options::overwrite_existing, ec);
		std::filesystem::copy_file(removeBank.path, std::filesystem::path(dump) / "n64.dls", std::filesystem::copy_options::overwrite_existing, ec);
	}
	// A bank without instruments (some of 1080 Snowboarding's) would play
	// nothing.
	if(song.dls.size() >= 24 && !memcmp(song.dls.data(), "RIFF", 4) && !memcmp(song.dls.data() + 12, "colh", 4)
		&& !(song.dls[20] | song.dls[21] | song.dls[22] | song.dls[23]) && !song.midi.empty())
		throw std::runtime_error("The N64 Soundbank Tool's bank for song " + std::to_string(index) + " of " + song.game + " (" + song.name + ") has no instruments; the game has " + std::to_string(song.songs.size()) + " songs (--track N).");
	// The tool writes no file for a song without notes.
	if(song.midi.empty())
	{
		std::string why;
		for(const auto &m : song.messages) why += " " + m;
		throw std::runtime_error("Song " + std::to_string(index) + " of " + song.game + " (" + song.name + ") has no notes; the game has " + std::to_string(song.songs.size()) + " songs (--track N)." + (why.empty() ? "" : " The N64 Soundbank Tool says:" + why));
	}
}
}  // namespace conv
