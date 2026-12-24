#include "stdafx.h"
#include "common/FileReader.h"
#include "mpt/io_read/filecursor_stdstream.hpp"
#include "soundlib/Sndfile.h"
#include "soundlib/mod_specifications.h"

#include "psx.h"
#include <charconv>
#include <sstream>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>

OPENMPT_NAMESPACE_BEGIN

void AssertHandler(const mpt::source_location &loc, const char *expr, const char *msg)
{
	std::cerr << loc.file_name() << ":" << loc.line() << ": " << expr << " " << (msg ? msg : "") << '\n';
	std::abort();
}

void RenderOPLSamples(CSoundFile &, MODTYPE);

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

// For PSX targets, discard empty channels only when needed. Never silently
// truncate a channel containing notes, volume commands or effects.
void FitChannels(CSoundFile &song)
{
	const auto width = song.GetNumChannels();
	if(width <= 24) return;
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
	if(keep.size() > 24) throw std::runtime_error("PSX supports at most 24 active channels.");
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
	try
	{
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

int Run(int argc, fs::path::value_type **argv)
{
	constexpr auto usage =
		"Usage: openmpt-conv [options] [--] INPUT OUTPUT\n"
		"Output extensions: .mod .s3m .xm .it .mptm\n"
		"  -c, --compatibility   Use OpenMPT compatibility export for IT or XM\n"
		"  .hit                  HITMOD, optionally --split to write a separate .smp\n"
		"  .xmp                  Nugget XM with companion .smp\n"
		"  --psx page|packed     XM2PSX track (.xm) and external sample bank\n"
		"  --bank xmh|vab|vag|all   Page bank (default .xmh + .xmb)\n"
		"  --no-ping-pong        Encode Page ping-pong loops as forward loops\n"
		"  --stretch all|1,3,...    Align selected sample loops to SPU blocks\n"
		"  -f, --fit             Reduce sample rates to fit SPU RAM\n"
		"  --only-if-shrunk      Fit and silently skip outputs that already fit\n"
		"  --reverb BYTES        Reserve additional SPU RAM (decimal or hex)\n"
		"Existing files are never overwritten. Conversion can lose song data.\n";
	bool compatibility = false, options = true, bankSet = false, psxFlags = false;
	psx::Options ps;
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
		else if(options && (arg == "--psx" || arg == "--bank" || arg == "--stretch" || arg == "--reverb"))
		{
			if(++i == argc || !argv[i][0]) throw std::invalid_argument("Missing option value.");
			auto value = fs::path(argv[i]).string();
			psxFlags = true;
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
	if(ps.format == Format::None)
	{
		if(ext == ".hit") ps.format = Format::Hit;
		if(ext == ".xmp") ps.format = Format::Nugget;
	}
	const bool isPSX = ps.format != Format::None;
	const bool page = ps.format == Format::Page || ps.format == Format::Packed;
	if(((bankSet || !ps.pingPong) && !page) || (ps.split && ps.format != Format::Hit) || (!isPSX && (psxFlags || ps.fit)) || (page && ext != ".xm") || (ps.format == Format::Hit && ext != ".hit") || (ps.format == Format::Nugget && ext != ".xmp"))
	{
		std::cerr << usage;
		return 2;
	}
	const auto type = !isPSX ? OutputType(paths[1]) : ps.format == Format::Hit ? MOD_TYPE_MOD
																			   : MOD_TYPE_XM;
	if(type == MOD_TYPE_NONE || (compatibility && type != MOD_TYPE_IT && type != MOD_TYPE_XM))
	{
		std::cerr << "Unsupported output format or compatibility option.\n"
				  << usage;
		return 2;
	}
	DeferredDiagnostics diagnostics(ps.onlyIfShrunk);
	if(!ps.onlyIfShrunk && fs::exists(paths[1]))
		throw std::runtime_error("Output already exists.");
	std::ifstream in(paths[0], std::ios::binary);
	if(!in)
		throw std::runtime_error("Cannot open input.");
	ConsoleLog log;
	auto song = std::make_unique<CSoundFile>();
	song->SetCustomLog(&log);
	if(!song->Create(mpt::IO::make_FileCursor<mpt::PathString>(in), CSoundFile::loadNoPluginInstance))
		throw std::runtime_error("Invalid or unsupported module.");

	// Imported formats use the effect conventions of their preferred save format.
	song->ChangeModTypeTo(song->GetBestSaveFormat(), false);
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
		if(!page || song->GetNumChannels() > 32) FitChannels(*song);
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
	return 0;
}
}  // namespace
OPENMPT_NAMESPACE_END

#ifdef _WIN32
int wmain(int argc, wchar_t **argv)
#else
int main(int argc, char **argv)
#endif
try
{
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
