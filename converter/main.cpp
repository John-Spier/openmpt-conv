#include "stdafx.h"
#include "common/FileReader.h"
#include "mpt/io_read/filecursor_stdstream.hpp"
#include "soundlib/Sndfile.h"
#include "soundlib/mod_specifications.h"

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

MODTYPE OutputType(const fs::path &output)
{
	auto ext = output.extension().string();
	for(auto &c : ext)
		if(c >= 'A' && c <= 'Z')
			c += 'a' - 'A';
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

int Run(int argc, fs::path::value_type **argv)
{
	constexpr auto usage =
		"Usage: openmpt-conv [-c|--compatibility] [--] INPUT OUTPUT\n"
		"Output extensions: .mod .s3m .xm .it .mptm\n"
		"  -c, --compatibility   Use OpenMPT compatibility export for IT or XM\n"
		"Existing files are never overwritten. Conversion can lose song data.\n";
	bool compatibility = false, options = true;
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
		}
		else if(options && (arg == "-c" || arg == "--compatibility"))
			compatibility = true;
		else if(options && !arg.empty() && arg.native().front() == '-')
		{
			std::cerr << "Unknown option.\n" << usage;
			return 2;
		}
		else
			paths.push_back(arg);
	}
	if(paths.size() != 2)
	{
		std::cerr << usage;
		return 2;
	}
	const auto type = OutputType(paths[1]);
	if(type == MOD_TYPE_NONE || (compatibility && type != MOD_TYPE_IT && type != MOD_TYPE_XM))
	{
		std::cerr << "Unsupported output format or compatibility option.\n" << usage;
		return 2;
	}
	if(fs::exists(paths[1]))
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
	if(!song->ConvertModule(type))
		throw std::runtime_error("Module conversion failed.");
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
} // namespace
OPENMPT_NAMESPACE_END

#ifdef _WIN32
int wmain(int argc, wchar_t **argv)
#else
int main(int argc, char **argv)
#endif
try
{
	return OpenMPT::Run(argc, argv);
} catch(const std::exception &e)
{
	std::cerr << "openmpt-conv: " << e.what() << '\n';
	return 1;
}
