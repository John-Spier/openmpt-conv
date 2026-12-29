// VGMTrans input: VGMTrans's loaders unpack the file (PSF-family rips, SPC,
// RSN, MAME ROM sets) and its scanners find sequences, instrument sets and
// sample collections, grouped into collections. One collection becomes a
// standard MIDI file and an SF2 or DLS bank, which the converter then reads
// like MIDI input with a SoundFont.
#include "vgmtrans_in.h"

#include "ConversionContext.h"
#include "DLSConversion.h"
#include "DLSFile.h"
#include "LogItem.h"
#include "MidiFile.h"
#include "Options.h"
#include "PSFFile.h"
#include "RawFile.h"
#include "Root.h"
#include "SF2Conversion.h"
#include "SF2File.h"
#include "VGMColl.h"
#include "VGMSeq.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#include <windows.h>
#elif defined(__linux__)
#include <unistd.h>
#endif

namespace
{
std::filesystem::path ExecutableDir()
{
#ifdef _WIN32
	std::wstring path(32768, L'\0');
	const DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
	if(n > 0 && n < path.size()) return std::filesystem::path(path.substr(0, n)).parent_path();
#elif defined(__linux__)
	char path[4096];
	const ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
	if(n > 0) return std::filesystem::path(std::string(path, static_cast<size_t>(n))).parent_path();
#endif
	return {};
}

class ConvRoot final : public VGMRoot
{
public:
	std::vector<std::string> *messages = nullptr;

	void UI_setRootPtr(VGMRoot **theRoot) override { *theRoot = this; }
	std::filesystem::path UI_getSaveFilePath(const std::string &, const std::string &) override { return {}; }
	std::filesystem::path UI_getSaveDirPath(const std::filesystem::path &) override { return {}; }
	// mame_roms.json is installed next to the executable.
	std::filesystem::path UI_getResourceDirPath() override
	{
		const auto dir = ExecutableDir();
		if(!dir.empty() && std::filesystem::exists(dir / "mame_roms.json")) return dir;
		return VGMRoot::UI_getResourceDirPath();
	}
	void UI_log(LogItem *item) override
	{
		if(messages && item->logLevel() <= LOG_LEVEL_WARN) messages->push_back(item->text());
	}
};
}  // namespace

namespace conv
{
// The title tag of a PSF-family file. VGMTrans names a collection after it
// when the rip says which song it plays (minigsf song number, minincsf
// origFilename).
bool ReadRipTitle(const std::filesystem::path &input, std::string &title)
{
	try
	{
		DiskFile file(input);
		if(file.size() < 16 || file.get<u8>(0) != 'P' || file.get<u8>(1) != 'S' || file.get<u8>(2) != 'F') return false;
		PSFFile psf(file);
		const auto it = psf.tags().find("title");
		if(it != psf.tags().end()) title = it->second;
		return true;
	} catch(...)
	{
	}
	return false;
}

void Dump(const std::filesystem::path &path, const std::vector<uint8_t> &bytes)
{
	std::ofstream out(path, std::ios::binary);
	out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

// Note-ons in a standard MIDI file with a valid PPQN division. A scanner's
// false match gives a MIDI file without either.
size_t CountNotes(const std::vector<uint8_t> &midi)
{
	auto be = [&](size_t at, int n) {
		uint32_t v = 0;
		for(int i = 0; i < n; ++i) v = v << 8 | midi[at + i];
		return v;
	};
	if(midi.size() < 14 || std::memcmp(midi.data(), "MThd", 4) || (be(12, 2) & 0x8000) || !be(12, 2)) return 0;
	size_t notes = 0, pos = 8 + be(4, 4);
	while(pos + 8 <= midi.size())
	{
		const size_t end = std::min(midi.size(), pos + 8 + be(pos + 4, 4));
		const bool track = !std::memcmp(midi.data() + pos, "MTrk", 4);
		size_t i = pos + 8;
		pos = end;
		if(!track) continue;
		uint8_t status = 0;
		while(i < end)
		{
			while(i < end && (midi[i++] & 0x80)) {}  // delta time
			if(i >= end) break;
			uint8_t b = midi[i];
			if(b & 0x80)
			{
				status = b;
				++i;
			}
			if(status == 0xFF || status == 0xF0 || status == 0xF7)
			{
				if(status == 0xFF) ++i;  // meta type
				size_t len = 0;
				while(i < end)
				{
					const uint8_t c = midi[i++];
					len = len << 7 | (c & 0x7F);
					if(!(c & 0x80)) break;
				}
				i += len;
				status = 0;
				continue;
			}
			const int type = status >> 4;
			const int bytes = type == 0xC || type == 0xD ? 1 : 2;
			if(type == 0x9 && i + 1 < end && midi[i + 1]) ++notes;
			i += bytes;
		}
	}
	return notes;
}

SequenceResult ReadSequencedSong(const std::filesystem::path &input, int track, bool dls, SequencedSong &song)
{
	static ConvRoot root;
	static const bool ready = root.init();
	(void)ready;
	root.removeAllFilesAndCollections();
	root.messages = &song.messages;
	struct Detach
	{
		ConvRoot &root;
		~Detach() { root.messages = nullptr; }
	} detach{root};

	// A PS2 CSL song is three files: VGMTrans pairs the sequence with the
	// bank (.hd) and body (.bd) of the same name.
	{
		std::string ext = input.extension().string();
		for(auto &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		if(ext == ".sq" || ext == ".hd" || ext == ".bd")
		{
			std::vector<std::filesystem::path> opened{input};
			for(const char *other : {".hd", ".bd", ".sq", ".HD", ".BD", ".SQ"})
			{
				auto sibling = input;
				sibling.replace_extension(other);
				std::error_code error;
				if(!std::filesystem::is_regular_file(sibling, error)) continue;
				if(std::any_of(opened.begin(), opened.end(), [&](const auto &p) { return std::filesystem::equivalent(sibling, p, error); })) continue;
				opened.push_back(sibling);
				root.openRawFile(sibling);
			}
		}
	}
	if(!root.openRawFile(input)) return SequenceResult::None;
	std::vector<VGMColl *> colls;
	for(auto *coll : root.vgmColls())
		if(coll && coll->seq()) colls.push_back(coll);
	if(colls.empty()) return SequenceResult::None;
	for(auto *coll : colls) song.songs.push_back(coll->name());
	int index = track > 0 ? track : 1;
	if(index > static_cast<int>(colls.size()))
		throw std::invalid_argument("VGMTrans found " + std::to_string(colls.size()) + " songs in the file, so --track " + std::to_string(index) + " does not exist.");
	std::string title;
	if(track <= 0 && colls.size() > 1 && ReadRipTitle(input, title))
	{
		// A rip plays one song: take the collection named after its title.
		index = 0;
		for(size_t i = 0; i < colls.size() && !index && !title.empty(); ++i)
			if(colls[i]->name() == title) index = static_cast<int>(i + 1);
		if(!index) return SequenceResult::Ambiguous;
		song.byTitle = true;
	}
	VGMColl &coll = *colls[index - 1];
	song.index = index;
	song.name = coll.name();
	song.format = coll.seq()->formatName();

	// One repeat of an endless loop, like VGMTrans's default.
	auto &options = ConversionOptions::the();
	options.setNumSequenceLoops(1);
	const auto context = ConversionContext::fromOptions(options, dls ? SynthTarget::DLS : SynthTarget::SoundFont);
	auto midi = coll.seq()->convertToMidi(&coll, context);
	if(!midi) throw std::runtime_error("VGMTrans could not convert the sequence " + song.name + ".");
	midi->writeMidiToBuffer(song.midi);
	song.dlsBank = dls;
	if(dls)
	{
		DLSFile file;
		if(conversion::createDLSFile(file, coll, context)) file.writeDLSToBuffer(song.bank);
	} else if(auto file = conversion::createSF2File(coll, context))
		song.bank = file->saveToMem();
	if(const char *dump = std::getenv("CONV_VGMTRANS_DUMP"))
	{
		const std::filesystem::path dir(dump);
		Dump(dir / "vgmtrans.mid", song.midi);
		Dump(dir / (dls ? "vgmtrans.dls" : "vgmtrans.sf2"), song.bank);
	}
	// A false match: no notes or no valid time division.
	return CountNotes(song.midi) ? SequenceResult::Found : SequenceResult::None;
}
}  // namespace conv
