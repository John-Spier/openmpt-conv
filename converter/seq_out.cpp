// The console sequence outputs by output extension (seq_out.h).
#include "seq_out.h"

#include <algorithm>
#include <cctype>
#include <stdexcept>

namespace conv
{
bool IsSequenceOutput(const std::string &extension)
{
	return extension == ".seq" || extension == ".sq" || extension == ".sdat" || extension == ".ton" || extension == ".s" || extension == ".mlt" || extension == ".txt" || extension == ".ctl" || extension == ".psm" || extension == ".spd";
}

std::vector<std::string> SequenceEncodings(const std::string &extension)
{
	if(extension == ".sdat") return {"adpcm", "pcm8", "pcm16"};
	if(extension == ".ton") return {"pcm16", "pcm8"};  // the SCSP has no ADPCM
	if(extension == ".mlt") return {"adpcm", "pcm8", "pcm16"};
	if(extension == ".txt") return {"adpcm"};  // BRR only
	if(extension == ".ctl") return {"adpcm", "pcm16"};  // VADPCM or AL_RAW16_WAVE
	return {};
}

bool IsNuggetConsole(const std::string &name) { return name == "ps1" || name == "ps2" || name == "dc" || name == "n64" || name == "gba" || name == "ds"; }

// The encodings of a console's Nugget formats (.psm, .spd, .xmp).
static std::vector<std::string> ConsoleEncodings(const std::string &console)
{
	if(console == "dc" || console == "ds") return {"adpcm", "pcm8", "pcm16"};
	if(console == "n64") return {"adpcm", "pcm16"};
	if(console == "gba") return {"pcm8"};
	return {"adpcm"};
}

std::vector<Output> WriteSequenceOutput(const std::string &midi, const std::string &bank, const std::filesystem::path &output, const SeqOptions &options)
{
	auto ext = output.extension().string();
	for(auto &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	const bool nugget = ext == ".psm" || ext == ".spd";
	const auto encodings = nugget ? ConsoleEncodings(options.console) : SequenceEncodings(ext);
	if(!options.encoding.empty() && std::find(encodings.begin(), encodings.end(), options.encoding) == encodings.end())
		throw std::invalid_argument("--" + options.encoding + " does not apply to " + ext + " output" + (encodings.empty() ? " (it has one sample encoding)." : "."));
	if(nugget)
	{
		const bool ps = options.console == "ps1" || options.console == "ps2";
		if((options.split && (!ps || ext == ".spd")) || (!ps && (options.fit || options.reserve)))
			throw std::invalid_argument("--split, --fit and --reverb apply to PS1 and PS2 .psm output (--fit and --reverb also to .spd).");
		return ext == ".psm" ? WritePsm(midi, bank, output, options) : WriteSpd(midi, bank, output, options);
	}
	if(ext == ".sdat")
	{
		// The DS plays waves from main RAM: no SPU RAM to fit or reserve, one file.
		if(options.split || options.fit || options.reserve) throw std::invalid_argument("--split, --fit and --reverb do not apply to .sdat output.");
		return WriteSdat(midi, bank, output, options);
	}
	if(ext == ".mlt")
	{
		if(options.split || options.reserve || options.fit) throw std::invalid_argument("--split, --fit and --reverb do not apply to .mlt output.");
		return WriteManatee(midi, bank, output, options);
	}
	if(ext == ".ctl")
	{
		if(options.split || options.reserve || options.fit) throw std::invalid_argument("--split, --fit and --reverb do not apply to .ctl (N64) output.");
		return WriteN64(midi, bank, output, options);
	}
	if(ext == ".txt")
	{
		if(options.split || options.reserve) throw std::invalid_argument("--split and --reverb do not apply to .txt (AddMusicK) output.");
		return WriteAddMusicK(midi, bank, output, options);
	}
	if(ext == ".s")
	{
		if(options.split || options.reserve || options.fit) throw std::invalid_argument("--split, --fit and --reverb do not apply to .s (MP2k) output.");
		return WriteMp2k(midi, bank, output, options);
	}
	if(ext == ".ton")
	{
		if(options.split || options.reserve) throw std::invalid_argument("--split and --reverb do not apply to .ton output.");
		return WriteSaturnSeq(midi, bank, output, options);
	}
	if(ext == ".sq")
	{
		if(options.split) throw std::invalid_argument("--split does not apply to .sq output (it writes .sq, .hd and .bd).");
		return WritePs2Csl(midi, bank, output, options);
	}
	return WritePs1Seq(midi, bank, output, options);
}
}  // namespace conv
