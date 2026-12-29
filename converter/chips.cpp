// Furnace bridge: turns a captured voice timeline into a Furnace song that
// drives real sound chips, then saves it as .fur or as a VGM register log.
// This translation unit includes Furnace headers only (plus the shared PCH).
#include "timeline.h"

#include "furnace_song.h"
#include <zlib.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <cmath>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

// Furnace's front end normally provides this. The engine calls it for
// configuration file problems, which do not arise without a config.
void reportError(String what)
{
	std::cerr << "Furnace: " << what << '\n';
}

namespace conv
{
namespace
{
struct ChipInfo
{
	const char *name;
	DivSystem system;
	const char *description;
	int vgmMax = 2;             // chips of this kind a VGM header can hold
	const char *vgmSlot = nullptr;  // header field shared with other chips
	double maxRate = 0;         // highest accurate sample playback rate, 0 if unlimited
};

// Chips Furnace can export to VGM that have pitched sample playback or FM.
// Fixed-rate ADPCM channels (YM2610 ADPCM-A, MSM6295) are not used for samples.
// GA20, X1-010, K053260 and VERA are left out: Furnace rendered them silent or
// out of tune in the pitch tests.
constexpr ChipInfo chipTable[] = {
	{"segapcm", DIV_SYSTEM_SEGAPCM, "Sega PCM, 16 PCM", 2, nullptr, 31000},
	{"rf5c68", DIV_SYSTEM_RF5C68, "Ricoh RF5C68, 8 PCM, 64 KiB RAM, one per VGM", 1},
	{"multipcm", DIV_SYSTEM_MULTIPCM, "Yamaha YMW258-F MultiPCM, 28 PCM"},
	{"ymz280b", DIV_SYSTEM_YMZ280B, "Yamaha YMZ280B, 8 PCM", 2, nullptr, 88000},
	{"c140", DIV_SYSTEM_C140, "Namco C140, 24 PCM", 2, "c140", 42000},
	{"c219", DIV_SYSTEM_C219, "Namco C219, 16 PCM, shares the C140 slot", 2, "c140", 44000},
	{"qsound", DIV_SYSTEM_QSOUND, "Capcom QSound, 16 PCM"},
	{"es5506", DIV_SYSTEM_ES5506, "Ensoniq ES5506, 32 PCM"},
	{"ym2612", DIV_SYSTEM_YM2612, "Yamaha YM2612 OPN2, 6 FM, FM 6 doubles as DAC", 2, nullptr, 26000},
	{"ym2610b", DIV_SYSTEM_YM2610B, "Yamaha YM2610B OPNB, 6 FM, 1 ADPCM-B", 2, nullptr, 44000},
	{"ym2608", DIV_SYSTEM_YM2608, "Yamaha YM2608 OPNA, 6 FM, 1 ADPCM-B", 2, nullptr, 44000},
	{"ym2203", DIV_SYSTEM_YM2203, "Yamaha YM2203 OPN, 3 FM"},
	{"ym2151", DIV_SYSTEM_YM2151, "Yamaha YM2151 OPM, 8 FM"},
	{"opl", DIV_SYSTEM_OPL, "Yamaha YM3526 OPL, 9 FM"},
	{"opl2", DIV_SYSTEM_OPL2, "Yamaha YM3812 OPL2, 9 FM"},
	{"y8950", DIV_SYSTEM_Y8950, "Yamaha Y8950, 9 FM, 1 ADPCM"},
	{"opl3", DIV_SYSTEM_OPL3, "Yamaha YMF262 OPL3, 18 FM"},
};

const ChipInfo &FindChip(const std::string &name)
{
	for(const auto &c : chipTable)
		if(name == c.name) return c;
	throw std::invalid_argument("Unknown chip \"" + name + "\". Use --help for the chip list.");
}

bool IsSampleType(DivInstrumentType t)
{
	switch(t)
	{
		case DIV_INS_AMIGA: case DIV_INS_SEGAPCM: case DIV_INS_RF5C68: case DIV_INS_MULTIPCM:
		case DIV_INS_YMZ280B: case DIV_INS_C140: case DIV_INS_C219: case DIV_INS_K053260:
		case DIV_INS_QSOUND: case DIV_INS_GA20: case DIV_INS_X1_010: case DIV_INS_ES5506:
		case DIV_INS_ADPCMB:
			return true;
		default:
			return false;
	}
}

bool IsFMType(DivInstrumentType t)
{
	return t == DIV_INS_FM || t == DIV_INS_OPM || t == DIV_INS_OPL;
}

struct Channel
{
	int chip = 0, index = 0;
	bool pcm = false, fm = false;
	DivInstrumentType pcmType = DIV_INS_NULL, fmType = DIV_INS_NULL;
	int volMax = 0;
};

struct Chip
{
	const ChipInfo *info;
	int instance = 1;  // 1-based among chips of the same kind
	int firstChannel = 0, channels = 0;
};

struct Layout
{
	std::vector<Chip> chips;
	std::vector<Channel> channels;
};

Layout MakeLayout(const std::vector<std::string> &names)
{
	Layout layout;
	std::map<std::string, int> count;
	for(const auto &name : names)
	{
		const auto &info = FindChip(name);
		Chip chip{&info, ++count[name], static_cast<int>(layout.channels.size()), 0};
		const std::string slot = info.vgmSlot ? info.vgmSlot : info.name;
		if(++count["slot:" + slot] > info.vgmMax)
			throw std::invalid_argument("A VGM file holds at most " + std::to_string(info.vgmMax) + " " + slot + " chip" + (info.vgmMax > 1 ? "s" : "") + ".");
		const auto *def = DivEngine::getSystemDef(info.system);
		if(!def) throw std::runtime_error("Furnace lacks chip " + name + ".");
		chip.channels = def->channels;
		for(int i = 0; i < def->channels; ++i)
		{
			int ch = i;
			const DivChanDef cd = def->getChanDef(ch);
			Channel c;
			c.chip = static_cast<int>(layout.chips.size());
			c.index = i;
			const bool fixedRate = cd.insType[0] == DIV_INS_ADPCMA || cd.insType[0] == DIV_INS_MSM6295 || cd.insType[0] == DIV_INS_MSM6258;
			for(auto t : cd.insType)
			{
				if(!fixedRate && IsSampleType(t) && !c.pcm)
				{
					c.pcm = true;
					c.pcmType = t;
				}
				if(IsFMType(t) && !c.fm)
				{
					c.fm = true;
					c.fmType = t;
				}
			}
			layout.channels.push_back(c);
		}
		layout.chips.push_back(chip);
	}
	return layout;
}

std::pair<int, int> ParseRange(const std::string &text, const std::string &what)
{
	int a = 0, b = 0;
	char dash = 0;
	std::istringstream in(text);
	if(!(in >> a) || a < 1) throw std::invalid_argument("Invalid " + what + " range \"" + text + "\".");
	if(in >> dash)
	{
		if(dash != '-' || !(in >> b) || b < a) throw std::invalid_argument("Invalid " + what + " range \"" + text + "\".");
	} else
		b = a;
	if(in.rdbuf()->in_avail()) throw std::invalid_argument("Invalid " + what + " range \"" + text + "\".");
	return {a, b};
}

struct Source
{
	enum Type { Channel, Instrument, Sample, AdLib, PCM, All } type = All;
	int from = 0, to = 0;
	bool Matches(const Voice &v) const
	{
		switch(type)
		{
			case Channel: return v.channel + 1 >= from && v.channel + 1 <= to;
			case Instrument: return v.instrument >= from && v.instrument <= to;
			case Sample: return v.sample >= from && v.sample <= to;
			case AdLib: return v.adlib;
			case PCM: return !v.adlib;
			default: return true;
		}
	}
};

Source ParseSource(const std::string &text, bool priority)
{
	Source s;
	auto range = [&](size_t prefix, Source::Type type, const char *what) {
		s.type = type;
		std::tie(s.from, s.to) = ParseRange(text.substr(prefix), what);
	};
	if(text == "adlib") s.type = Source::AdLib;
	else if(text == "pcm") s.type = Source::PCM;
	else if(text == "all") s.type = Source::All;
	else if(text.starts_with("ch")) range(2, Source::Channel, "channel");
	else if(text.starts_with("ins")) range(3, Source::Instrument, "instrument");
	else if(text.starts_with("smp")) range(3, Source::Sample, "sample");
	else throw std::invalid_argument("Unknown map source \"" + text + "\". Use chN, insN, smpN, adlib, pcm or all.");
	if(!priority && (s.type == Source::Instrument || s.type == Source::Sample))
		throw std::invalid_argument("Instrument and sample maps need --alloc priority.");
	return s;
}

// TARGET is chip[#instance][:channel or channel range], all 1-based.
std::vector<int> ParseTarget(const std::string &text, const Layout &layout)
{
	std::string name = text, chans;
	int instance = 0;
	if(auto colon = name.find(':'); colon != std::string::npos)
	{
		chans = name.substr(colon + 1);
		name.resize(colon);
	}
	if(auto hash = name.find('#'); hash != std::string::npos)
	{
		instance = ParseRange(name.substr(hash + 1), "chip instance").first;
		name.resize(hash);
	}
	FindChip(name);
	std::vector<int> result;
	bool found = false;
	for(const auto &chip : layout.chips)
	{
		if(name != chip.info->name || (instance && chip.instance != instance)) continue;
		found = true;
		int from = 1, to = chip.channels;
		if(!chans.empty())
		{
			std::tie(from, to) = ParseRange(chans, "chip channel");
			if(to > chip.channels) throw std::invalid_argument("Chip " + name + " has only " + std::to_string(chip.channels) + " channels.");
		}
		for(int c = from; c <= to; ++c) result.push_back(chip.firstChannel + c - 1);
	}
	if(!found) throw std::invalid_argument("Map target \"" + text + "\" is not in --chips.");
	return result;
}

struct Rule
{
	Source source;
	std::vector<int> targets;
};

std::vector<Rule> ParseRules(const ChipOptions &options, const Layout &layout)
{
	std::vector<Rule> rules;
	for(const auto &[src, dst] : options.maps)
	{
		Rule r;
		r.source = ParseSource(src, options.priority);
		size_t start = 0;
		while(start <= dst.size())
		{
			auto comma = dst.find(',', start);
			if(comma == std::string::npos) comma = dst.size();
			auto t = ParseTarget(dst.substr(start, comma - start), layout);
			r.targets.insert(r.targets.end(), t.begin(), t.end());
			start = comma + 1;
		}
		rules.push_back(std::move(r));
	}
	return rules;
}

bool Supports(const Channel &c, Kind k) { return k == Kind::FM ? c.fm : c.pcm; }

// Candidate chip channels for a voice, in preference order.
std::vector<int> Pool(const Voice &v, const std::vector<Rule> &rules, const Layout &layout, const std::string &adlib)
{
	std::vector<int> pool;
	const Rule *rule = nullptr;
	for(const auto &r : rules)
		if(r.source.Matches(v))
		{
			rule = &r;
			break;
		}
	if(rule)
	{
		for(int c : rule->targets)
			if(Supports(layout.channels[c], v.kind)) pool.push_back(c);
		return pool;
	}
	std::vector<int> later;
	for(int c = 0; c < static_cast<int>(layout.channels.size()); ++c)
	{
		const auto &ch = layout.channels[c];
		if(!Supports(ch, v.kind)) continue;
		// AdLib voices default to the --adlib chip. Other voices use that
		// chip only after every other suitable chip.
		const bool onAdlib = !adlib.empty() && layout.chips[ch.chip].info->name == adlib;
		if(v.adlib && !adlib.empty() && !onAdlib) continue;
		(onAdlib && !v.adlib ? later : pool).push_back(c);
	}
	pool.insert(pool.end(), later.begin(), later.end());
	return pool;
}

// assignment[frame][chip channel] = index into frame voices, or -1
using Assignment = std::vector<std::vector<int>>;

Assignment AllocateFixed(const Timeline &tl, const Frames &f, const Layout &layout, const std::vector<Rule> &rules, const std::string &adlib)
{
	// Each pattern channel gets one chip channel per voice kind it uses.
	using Key = std::tuple<int, Kind, bool>;
	std::map<Key, int> slot;
	std::set<Key> used;
	for(const auto &v : tl.voices) used.insert({v.channel, v.kind, v.adlib});
	std::vector<bool> taken(layout.channels.size());
	for(const auto &[chn, kind, isAdlib] : used)
	{
		Voice probe;
		probe.channel = chn;
		probe.kind = kind;
		probe.adlib = isAdlib;
		bool placed = false;
		for(int c : Pool(probe, rules, layout, adlib))
			if(!taken[c])
			{
				taken[c] = true;
				slot[{chn, kind, isAdlib}] = c;
				placed = true;
				break;
			}
		if(!placed)
			std::cerr << "Warning: no free " << (kind == Kind::FM ? "FM" : "PCM") << " chip channel for pattern channel " << chn + 1 << ". Its notes are dropped.\n";
	}
	Assignment a(f.frames.size(), std::vector<int>(layout.channels.size(), -1));
	std::map<Key, int> owner;  // latest triggered voice
	for(size_t j = 0; j < f.frames.size(); ++j)
	{
		const auto &frame = f.frames[j];
		for(size_t k = 0; k < frame.size(); ++k)
		{
			const auto &v = tl.voices[frame[k].voice];
			auto &o = owner[{v.channel, v.kind, v.adlib}];
			if(frame[k].trigger) o = frame[k].voice + 1;
		}
		for(size_t k = 0; k < frame.size(); ++k)
		{
			const auto &v = tl.voices[frame[k].voice];
			const Key key{v.channel, v.kind, v.adlib};
			auto s = slot.find(key);
			if(s != slot.end() && owner[key] == frame[k].voice + 1) a[j][s->second] = static_cast<int>(k);
		}
	}
	return a;
}

Assignment AllocatePriority(const Timeline &tl, const Frames &f, const Layout &layout, const std::vector<Rule> &rules, const ChipOptions &options, size_t &dropped, size_t &stolen)
{
	std::vector<Source> prioSrc;
	for(const auto &[src, value] : options.priorities) prioSrc.push_back(ParseSource(src, true));
	std::vector<int> prio(tl.voices.size(), 0);
	std::vector<std::vector<int>> pools(tl.voices.size());
	for(size_t v = 0; v < tl.voices.size(); ++v)
	{
		for(size_t r = 0; r < prioSrc.size(); ++r)
			if(prioSrc[r].Matches(tl.voices[v]))
			{
				prio[v] = options.priorities[r].second;
				break;
			}
		pools[v] = Pool(tl.voices[v], rules, layout, options.adlib);
	}
	Assignment a(f.frames.size(), std::vector<int>(layout.channels.size(), -1));
	std::vector<int> holder(layout.channels.size(), -1);  // voice id
	std::vector<size_t> since(layout.channels.size());
	std::vector<int> chanOf(tl.voices.size(), -1);
	for(size_t j = 0; j < f.frames.size(); ++j)
	{
		const auto &frame = f.frames[j];
		std::vector<int> index(tl.voices.size(), -1);
		for(size_t k = 0; k < frame.size(); ++k) index[frame[k].voice] = static_cast<int>(k);
		for(size_t c = 0; c < holder.size(); ++c)
			if(holder[c] >= 0 && index[holder[c]] < 0)
			{
				chanOf[holder[c]] = -1;
				holder[c] = -1;
			}
		// Higher priority triggers choose first.
		std::vector<size_t> order;
		for(size_t k = 0; k < frame.size(); ++k)
			if(chanOf[frame[k].voice] < 0 && frame[k].trigger) order.push_back(k);
		std::stable_sort(order.begin(), order.end(), [&](size_t x, size_t y) { return prio[frame[x].voice] > prio[frame[y].voice]; });
		for(size_t k : order)
		{
			const int v = frame[k].voice;
			int best = -1;
			for(int c : pools[v])
				if(holder[c] < 0)
				{
					best = c;
					break;
				}
			if(best < 0)
			{
				// Steal from a lower priority, then a released note, the previous
				// note of the same pattern channel, a quieter or an older note.
				auto score = [&](int c) {
					const auto &s = frame[index[holder[c]]];
					const bool released = s.keyOff || s.volume <= 0.0;
					const bool own = tl.voices[holder[c]].channel == tl.voices[v].channel;
					return std::make_tuple(prio[holder[c]], released ? 0 : 1, own ? 0 : 1, s.volume, static_cast<double>(since[c]));
				};
				for(int c : pools[v])
				{
					// Never steal from a higher priority or from a note that
					// started on this same tick.
					if(prio[holder[c]] > prio[v] || since[c] == j) continue;
					if(best < 0 || score(c) < score(best)) best = c;
				}
				if(best >= 0)
				{
					// A new note replacing its own channel's fading note is normal.
					if(tl.voices[holder[best]].channel != tl.voices[v].channel) ++stolen;
					chanOf[holder[best]] = -1;
				}
			}
			if(best < 0)
			{
				++dropped;
				continue;
			}
			holder[best] = v;
			chanOf[v] = best;
			since[best] = j;
		}
		for(size_t c = 0; c < holder.size(); ++c)
			if(holder[c] >= 0) a[j][c] = index[holder[c]];
	}
	return a;
}

std::string TakeWriter(SafeWriter *w)
{
	std::string bytes(reinterpret_cast<const char *>(w->getFinalBuf()), w->size());
	w->finish();
	delete w;
	return bytes;
}

// The engine swaps songs safely only through load(). Serialize the new song
// with a separate, uninitialized engine and load it into the host.
void LoadSong(EngineHost &host, const DivSong &song)
{
	auto builder = std::make_unique<EngineHost>();
	builder->e.song.unload();
	builder->e.song = song;
	SafeWriter *w = builder->e.saveFur();
	if(!w) throw std::runtime_error("Furnace could not build the song: " + builder->e.getLastError());
	const auto bytes = TakeWriter(w);
	builder->e.song.unload();
	auto *buf = new unsigned char[bytes.size()];
	std::copy(bytes.begin(), bytes.end(), buf);
	if(!host.e.load(buf, bytes.size(), "song.fur"))
		throw std::runtime_error("Furnace could not load the song: " + host.e.getLastError());
	host.Init();
}

std::vector<Output> Save(EngineHost &host, const std::filesystem::path &output, const ChipOptions &options)
{
	auto ext = output.extension().string();
	for(auto &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	auto &e = host.e;
	std::vector<Output> files;
	auto take = [&](SafeWriter *w, const char *what) {
		if(!w) throw std::runtime_error(std::string("Furnace could not write the ") + what + ": " + e.getLastError());
		files.push_back({output, TakeWriter(w)});
	};
	if(ext == ".vgm")
		take(e.saveVGM(nullptr, true, 0x171, false, false), "VGM");
	else if(ext == ".s98")
		take(e.saveS98(0.0f, nullptr, true), "S98 file");
	else if(ext == ".bin")
		take(e.saveCommand(nullptr, DivCSOptions()), "command stream");
	else if(ext == ".fur" || ext == ".dmf")
	{
		if(ext == ".dmf")
			for(int c = 0; c < e.song.chans; ++c)
				if(e.curSubSong->pat[c].effectCols > 4)
					throw std::runtime_error("DefleMask allows four effect columns, but channel " + std::to_string(c + 1) + " needs " + std::to_string(e.curSubSong->pat[c].effectCols) + ".");
		// Furnace and DefleMask store modules zlib-compressed, as Furnace
		// does by default. DefleMask cannot read uncompressed files.
		take(ext == ".fur" ? e.saveFur() : e.saveDMF(26), ext == ".fur" ? "module" : "DefleMask module");
		auto &raw = files.back().bytes;
		uLongf size = compressBound(static_cast<uLong>(raw.size()));
		std::string packed(size, '\0');
		if(compress2(reinterpret_cast<Bytef *>(packed.data()), &size, reinterpret_cast<const Bytef *>(raw.data()), static_cast<uLong>(raw.size()), Z_DEFAULT_COMPRESSION) != Z_OK)
			throw std::runtime_error("Could not compress the module.");
		packed.resize(size);
		raw = std::move(packed);
	}
	else
	{
		// Furnace's ROM exporters. Their chip requirements are mirrored here,
		// because Furnace registers the definitions only with its user config.
		std::map<DivSystem, int> count;
		for(int i = 0; i < e.song.systemLen; ++i) ++count[e.song.system[i]];
		DivROMExportOptions target = DIV_ROM_ABSTRACT;
		std::string needs;
		bool ok = false;
		if(ext == ".zsm")
		{
			target = DIV_ROM_ZSM;
			needs = "a YM2151 or VERA chip";
			ok = count[DIV_SYSTEM_YM2151] || count[DIV_SYSTEM_VERA];
		} else if(ext == ".sap")
		{
			target = DIV_ROM_SAP_R;
			needs = "exactly one POKEY chip and nothing else";
			ok = e.song.systemLen == 1 && count[DIV_SYSTEM_POKEY] == 1;
		} else if(ext == ".asm")
		{
			target = DIV_ROM_TIUNA;
			needs = "an Atari 2600 TIA chip";
			ok = count[DIV_SYSTEM_TIA] > 0;
		} else if(ext == ".tone")
		{
			target = DIV_ROM_IPOD;
			needs = "a PC speaker";
			ok = count[DIV_SYSTEM_PCSPKR] > 0;
		} else
			throw std::invalid_argument("Unknown sound chip output " + ext + ".");
		if(!ok) throw std::runtime_error(ext + " export needs " + needs + ".");
		std::unique_ptr<DivROMExport> exporter(e.buildROM(target));
		if(!exporter || !exporter->go(&e)) throw std::runtime_error("Furnace could not start the " + ext + " export.");
		exporter->wait();
		if(exporter->hasFailed()) throw std::runtime_error("Furnace's " + ext + " export failed: " + e.getLastError());
		for(const auto &line : exporter->exportLog) std::cerr << "Furnace: " << line << '\n';
		auto &result = exporter->getResult();
		if(result.empty()) throw std::runtime_error("Furnace's " + ext + " export produced no data.");
		for(auto &r : result)
		{
			files.push_back({output, TakeWriter(r.data)});
			r.data = nullptr;
		}
		if(files.size() > 1) throw std::runtime_error("Furnace's " + ext + " export produced several files.");
	}
	if(const auto warnings = e.getWarnings(); !warnings.empty())
		std::cerr << "Furnace: " << warnings << '\n';
	if(!options.preview.empty())
	{
		DivAudioExportOptions opt;
		opt.loops = 0;
		if(!host.e.saveAudio(options.preview.string().c_str(), opt))
			throw std::runtime_error("Furnace could not render the preview.");
		while(host.e.isExporting())
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	return files;
}

// Map a 2-operator OPL patch to a Furnace FM instrument for the target chip.
DivInstrument *MakeFM(const Patch &p, DivInstrumentType type, const std::string &name, bool &lostWave)
{
	auto *ins = new DivInstrument;
	ins->type = type;
	ins->name = name;
	auto &fm = ins->fm;
	const bool additive = p[10] & 1;
	fm.fb = (p[10] >> 1) & 7;
	for(int op = 0; op < 2; ++op)
	{
		auto &o = fm.op[op];
		o = DivInstrumentFM::Operator();
		const uint8_t r20 = p[op], r40 = p[2 + op], r60 = p[4 + op], r80 = p[6 + op], rE0 = p[8 + op];
		o.am = (r20 >> 7) & 1;
		o.vib = (r20 >> 6) & 1;
		o.sus = (r20 >> 5) & 1;
		o.ksr = (r20 >> 4) & 1;
		o.mult = r20 & 15;
		o.ksl = (r40 >> 6) & 3;
		o.tl = r40 & 63;
		o.ar = r60 >> 4;
		o.dr = r60 & 15;
		o.sl = r80 >> 4;
		o.rr = r80 & 15;
		o.ws = rE0 & 7;
		if(o.ws) lostWave = true;
	}
	if(type == DIV_INS_OPL)
	{
		fm.ops = 2;
		fm.alg = additive ? 1 : 0;
		lostWave = false;
		return ins;
	}
	// OPN and OPM: Furnace stores operators in register order 1, 3, 2, 4.
	// The OPL modulator becomes operator 1 and the carrier operator 2.
	// Algorithm 4 is 1->2 plus 3->4; algorithm 7 outputs every operator.
	static constexpr uint8_t multTable[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 10, 12, 12, 15, 15};
	fm.ops = 4;
	fm.alg = additive ? 7 : 4;
	fm.ams = 0;
	fm.fms = 0;
	fm.op[2] = fm.op[1];
	for(int op : {0, 2})
	{
		auto &o = fm.op[op];
		const bool sustain = o.sus;
		// OPN and OPM envelopes advance at a third of the output rate, so
		// they need one doubling step more than the OPL value implies:
		// +2 on the 5-bit rates and +1 on the 4-bit release. 0 stays 0.
		auto rate5 = [](int r) { return r ? std::min(31, r * 2 + 2) : 0; };
		o.mult = multTable[o.mult];
		o.ar = rate5(o.ar);
		o.d2r = sustain ? 0 : rate5(o.rr);
		o.dr = rate5(o.dr);
		o.rr = o.rr ? std::min(15, o.rr + 1) : 0;
		o.rs = o.ksr ? 2 : 0;
		o.dt = 3;  // centre detune in Furnace's encoding
		o.ws = o.sus = o.ksl = o.vib = o.ksr = 0;
	}
	for(int op : {1, 3})
	{
		fm.op[op] = DivInstrumentFM::Operator();
		fm.op[op].tl = 127;
		fm.op[op].ar = 31;
		fm.op[op].rr = 15;
		fm.op[op].dt = 3;
		fm.op[op].enable = false;
	}
	return ins;
}

struct ChanState
{
	int voice = -1;
	bool playing = false, keyOn = false, legato = false;
	int ins = -1, note = -1, pitch = 0, vol = -1, pan = 0x80;
};

constexpr int noteC4 = 108;  // Furnace pattern note C-4

double Log2(double x) { return std::log(x) / std::log(2.0); }

}  // namespace

// Group capture ticks onto a constant Furnace tick rate. Triggers are kept;
// other values come from the last capture tick in each Furnace tick.
Frames Resample(const Timeline &tl, double rate)
{
	Frames f;
	const size_t count = std::max<size_t>(1, static_cast<size_t>(std::llround(tl.length * rate)));
	f.frames.resize(count);
	std::vector<bool> filled(count);
	for(size_t i = 0; i < tl.ticks.size(); ++i)
	{
		const auto &tick = tl.ticks[i];
		size_t j = std::min(count - 1, static_cast<size_t>(std::llround(tick.time * rate)));
		if(i == tl.loopTick) f.loop = j;
		auto &frame = f.frames[j];
		if(!filled[j])
		{
			frame = tick.voices;
			filled[j] = true;
			continue;
		}
		for(const auto &v : tick.voices)
		{
			auto it = std::find_if(frame.begin(), frame.end(), [&](const VoiceState &o) { return o.voice == v.voice; });
			if(it == frame.end())
				frame.push_back(v);
			else
			{
				const bool trig = it->trigger || v.trigger;
				const auto offset = it->trigger ? it->offset : v.offset;
				*it = v;
				it->trigger = trig;
				it->offset = offset;
			}
		}
	}
	// A slower capture tick spans several Furnace ticks. Hold its state.
	for(size_t j = 1; j < count; ++j)
		if(!filled[j])
		{
			f.frames[j] = f.frames[j - 1];
			for(auto &v : f.frames[j]) v.trigger = false;
		}
	return f;
}

std::string ChipList()
{
	std::string s;
	for(const auto &c : chipTable)
	{
		s += "    ";
		s += c.name;
		s.append(std::max<size_t>(1, 10 - std::string(c.name).size()), ' ');
		s += c.description;
		s += '\n';
	}
	return s;
}

bool MatchesSource(const std::string &source, const Voice &voice)
{
	return ParseSource(source, true).Matches(voice);
}

bool IsFMChip(const std::string &name)
{
	const auto &info = FindChip(name);
	// Chip definitions come from Furnace's registry, so consult the table:
	// every chip here except the pure PCM ones offers FM channels.
	switch(info.system)
	{
		case DIV_SYSTEM_YM2612: case DIV_SYSTEM_YM2610B: case DIV_SYSTEM_YM2608: case DIV_SYSTEM_YM2203:
		case DIV_SYSTEM_YM2151: case DIV_SYSTEM_OPL: case DIV_SYSTEM_OPL2: case DIV_SYSTEM_Y8950: case DIV_SYSTEM_OPL3:
			return true;
		default:
			return false;
	}
}

bool IsFurnaceFile(const std::string &data)
{
	// Formats Furnace loads that OpenMPT does not: Furnace and DefleMask
	// modules (usually zlib-compressed), FamiTracker and TFM Music Maker.
	static constexpr const char *magics[] = {"-Furnace module-", "Furnace-B module", ".DelekDefleMask.",
		"FamiTracker Module", "Dn-FamiTracker Module", "TFMfmtV2"};
	auto matches = [](const unsigned char *p, size_t n) {
		for(const char *m : magics)
		{
			const size_t len = std::strlen(m);
			if(n >= len && std::equal(m, m + len, reinterpret_cast<const char *>(p))) return true;
		}
		return false;
	};
	if(matches(reinterpret_cast<const unsigned char *>(data.data()), data.size())) return true;
	if(data.size() < 2 || static_cast<unsigned char>(data[0]) != 0x78) return false;
	unsigned char head[32];
	z_stream z{};
	z.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(data.data()));
	z.avail_in = static_cast<uInt>(std::min<size_t>(data.size(), 4096));
	z.next_out = head;
	z.avail_out = sizeof(head);
	if(inflateInit(&z) != Z_OK) return false;
	inflate(&z, Z_SYNC_FLUSH);
	const bool ok = matches(head, sizeof(head) - z.avail_out);
	inflateEnd(&z);
	return ok;
}

std::vector<Output> BuildChipSong(const Timeline &tl, const ChipOptions &optionsIn, const std::filesystem::path &output)
{
	ChipOptions options = optionsIn;
	auto hostPtr = std::make_unique<EngineHost>();
	auto &host = *hostPtr;
	auto &e = host.e;

	std::set<int> pcmChans, fmChans;
	for(const auto &v : tl.voices) (v.kind == Kind::FM ? fmChans : pcmChans).insert(v.channel);
	if(options.chips.empty())
	{
		bool plain = false, adlibVoices = false;
		for(const auto &v : tl.voices)
		{
			plain |= !v.adlib;
			adlibVoices |= v.adlib;
		}
		if(plain)
		{
			options.chips.push_back("segapcm");
			if(!options.priority && pcmChans.size() > 16) options.chips.push_back("segapcm");
		}
		if(adlibVoices)
		{
			const auto fmChip = options.adlib.empty() ? std::string("opl3") : options.adlib;
			if(std::find(options.chips.begin(), options.chips.end(), fmChip) == options.chips.end()) options.chips.push_back(fmChip);
			if(!options.priority && options.adlib.empty() && fmChans.size() > 18) options.chips.push_back(fmChip);
		}
		if(options.chips.empty()) options.chips.push_back("segapcm");
		std::string list;
		for(const auto &c : options.chips) list += (list.empty() ? "" : ",") + c;
		std::cerr << "Using --chips " << list << ".\n";
	} else if(!options.adlib.empty() && std::find(options.chips.begin(), options.chips.end(), options.adlib) == options.chips.end())
		options.chips.push_back(options.adlib);
	if(!options.adlib.empty()) FindChip(options.adlib);

	Layout layout = MakeLayout(options.chips);
	if(layout.channels.size() > DIV_MAX_CHANS) throw std::invalid_argument("Too many chip channels for one Furnace song.");
	const auto rules = ParseRules(options, layout);

	double rate = options.tickRate > 0 ? options.tickRate : tl.tickRate;
	if(options.tickRate <= 0 && rate > 150) rate /= std::ceil(rate / 150);
	const Frames frames = Resample(tl, rate);
	size_t dropped = 0, stolen = 0;
	const Assignment assign = options.priority
		? AllocatePriority(tl, frames, layout, rules, options, dropped, stolen)
		: AllocateFixed(tl, frames, layout, rules, options.adlib);
	if(dropped) std::cerr << "Warning: " << dropped << " notes found no free chip channel and were dropped.\n";
	if(stolen) std::cerr << stolen << " notes took over a channel from an older or quieter note.\n";

	// Only the samples a chip actually plays go into its memory.
	std::vector<std::set<int>> usedOn(layout.chips.size());
	std::set<int> usedSamples, usedPatches;
	// Lowest rate limit relative to the highest rate a sample is played at.
	std::map<int, double> rateScale;
	for(size_t j = 0; j < assign.size(); ++j)
		for(size_t c = 0; c < layout.channels.size(); ++c)
			if(assign[j][c] >= 0)
			{
				const auto &s = frames.frames[j][assign[j][c]];
				if(tl.voices[s.voice].kind == Kind::PCM)
				{
					usedOn[layout.channels[c].chip].insert(s.source);
					usedSamples.insert(s.source);
					const double limit = layout.chips[layout.channels[c].chip].info->maxRate;
					auto &scale = rateScale.try_emplace(s.source, 1.0).first->second;
					if(limit > 0 && s.pitch > limit) scale = std::min(scale, limit / s.pitch);
				} else
					usedPatches.insert(s.source);
			}

	auto songPtr = std::make_unique<DivSong>();
	DivSong &song = *songPtr;
	song.version = DIV_ENGINE_VERSION;
	song.name = tl.title;
	song.author = tl.author;
	song.systemLen = static_cast<unsigned char>(layout.chips.size());
	for(size_t i = 0; i < layout.chips.size(); ++i)
	{
		song.system[i] = layout.chips[i].info->system;
		song.systemChans[i] = static_cast<unsigned short>(layout.chips[i].channels);
		song.systemVol[i] = 1.0f;
		song.systemPan[i] = 0.0f;
		song.systemPanFR[i] = 0.0f;
	}
	song.compatFlags.linearPitch = 1;
	std::map<int, int> furSample;  // timeline sample -> Furnace sample
	for(int s : usedSamples)
	{
		const auto &src = tl.samples[s];
		if(src.pcm.empty()) continue;
		auto *ds = new DivSample;
		ds->name = src.name;
		ds->depth = DIV_SAMPLE_DEPTH_16BIT;
		ds->init(static_cast<int>(src.pcm.size()));
		std::copy(src.pcm.begin(), src.pcm.end(), ds->data16);
		ds->centerRate = std::max(1, static_cast<int>(std::lround(src.rate)));
		// Chips clamp higher playback rates, which would detune the notes.
		if(const double scale = rateScale[s]; scale < 0.999)
		{
			const double from = ds->centerRate;
			ds->resample(from, std::max(100.0, from * scale * 0.99), DIV_RESAMPLE_BEST);
			std::cerr << "Resampled \"" << src.name << "\" to " << ds->centerRate << " Hz to stay within the chip's playback rate.\n";
		}
		if(src.loopEnd > src.loopStart)
		{
			ds->loop = true;
			ds->loopStart = src.loopStart;
			ds->loopEnd = src.loopEnd;
			ds->loopMode = src.pingPong ? DIV_SAMPLE_LOOP_PINGPONG : DIV_SAMPLE_LOOP_FORWARD;
		}
		for(size_t chip = 0; chip < layout.chips.size(); ++chip)
			for(int t = 0; t < DIV_MAX_SAMPLE_TYPE; ++t) ds->renderOn[t][chip] = usedOn[chip].count(s) != 0;
		furSample[s] = static_cast<int>(song.sample.size());
		song.sample.push_back(ds);
	}
	song.sampleLen = static_cast<int>(song.sample.size());
	song.recalcChans();

	LoadSong(host, song);

	// Check every chip's sample memory, as hardware players load data blocks
	// into it. Optionally halve sample rates until everything fits.
	for(int pass = 0;; ++pass)
	{
		std::vector<std::string> problems;
		int worst = -1;
		for(size_t chip = 0; chip < layout.chips.size(); ++chip)
		{
			if(usedOn[chip].empty()) continue;
			DivDispatch *d = e.getDispatch(static_cast<int>(chip));
			size_t capacity = 0, usage = 0;
			for(int m = 0; m < 4; ++m)
			{
				capacity += d->getSampleMemCapacity(m);
				usage += d->getSampleMemUsage(m);
			}
			if(!capacity)
			{
				// The YM2612 DAC has no sample memory. VGM players stream its
				// samples from the file's data block.
				if(pass == 0)
					std::cerr << layout.chips[chip].info->name << " #" << layout.chips[chip].instance << " streams its samples from the VGM data block.\n";
				continue;
			}
			int missing = 0, biggest = -1;
			for(int s : usedOn[chip])
			{
				auto it = furSample.find(s);
				if(it == furSample.end()) continue;
				bool loaded = false;
				for(int m = 0; m < 4 && !loaded; ++m)
					loaded = d->getSampleMemCapacity(m) && d->isSampleLoaded(m, it->second);
				if(!loaded) ++missing;
				if(biggest < 0 || e.song.sample[it->second]->samples > e.song.sample[biggest]->samples) biggest = it->second;
			}
			if(pass == 0 || missing)
				std::cerr << layout.chips[chip].info->name << " #" << layout.chips[chip].instance << " sample memory: " << usage << " of " << capacity << " bytes"
						  << (missing ? ", " + std::to_string(missing) + " samples do not fit" : std::string()) << ".\n";
			if(missing)
			{
				problems.push_back(layout.chips[chip].info->name);
				worst = biggest;
			}
		}
		if(problems.empty()) break;
		if(!options.fit)
			throw std::runtime_error("Samples exceed " + problems.front() + " memory, so hardware could not play this VGM. Use --fit to reduce sample rates or assign fewer samples to the chip.");
		if(worst < 0 || pass > 64 || e.song.sample[worst]->samples < 64)
			throw std::runtime_error("Samples still exceed " + problems.front() + " memory after reducing sample rates.");
		auto *s = e.song.sample[worst];
		const double from = s->centerRate;
		e.synchronized([&] { s->resample(from, from / 2, DIV_RESAMPLE_LINEAR); });
		std::cerr << "Reduced sample \"" << s->name << "\" to " << s->centerRate << " Hz.\n";
		e.renderSamples();
	}

	for(auto &ch : layout.channels)
		ch.volMax = std::max(1, e.getDispatch(ch.chip)->dispatch(DivCommand(DIV_CMD_GET_VOLMAX, static_cast<unsigned char>(ch.index))));

	// Instruments are created on first use for each chip instrument type.
	std::map<std::pair<int, int>, int> pcmIns, fmIns;  // (source, type) -> index
	bool lostWave = false;
	auto instrument = [&](Kind kind, int source, DivInstrumentType type) -> int {
		auto &table = kind == Kind::FM ? fmIns : pcmIns;
		auto key = std::make_pair(source, static_cast<int>(type));
		if(auto it = table.find(key); it != table.end()) return it->second;
		DivInstrument *ins;
		if(kind == Kind::FM)
		{
			bool lost = false;
			ins = MakeFM(tl.patches[source], type, "AdLib " + std::to_string(tl.patchSlot[source]), lost);
			lostWave |= lost;
		} else
		{
			ins = new DivInstrument;
			ins->type = type;
			ins->name = tl.samples[source].name;
			ins->amiga.initSample = static_cast<short>(furSample.at(source));
			ins->amiga.useSample = true;
		}
		if(e.song.ins.size() >= 256) throw std::runtime_error("The conversion needs more than 256 Furnace instruments.");
		e.song.ins.push_back(ins);
		e.song.insLen = static_cast<int>(e.song.ins.size());
		return table[key] = static_cast<int>(e.song.ins.size() - 1);
	};

	DivSubSong &sub = *e.song.subsong[0];
	sub.hz = static_cast<float>(rate);
	sub.speeds.val[0] = 1;
	sub.speeds.len = 1;
	sub.virtualTempoN = sub.virtualTempoD = 150;
	PatternWriter writer(sub, static_cast<int>(layout.channels.size()));
	std::vector<ChanState> state(layout.channels.size());
	int loopOrder = 0;
	bool clamped = false;
	for(size_t j = 0; j < frames.frames.size(); ++j)
	{
		writer.BeginFrame(j == frames.loop && j != 0);
		const auto &frame = frames.frames[j];
		for(size_t c = 0; c < layout.channels.size(); ++c)
		{
			const auto &ch = layout.channels[c];
			auto &st = state[c];
			const int k = assign[j][c];
			if(k < 0)
			{
				if(st.playing)
				{
					writer.Cell(static_cast<int>(c))[DIV_PAT_NOTE] = DIV_NOTE_OFF;
					st.playing = false;
					st.voice = -1;
				}
				continue;
			}
			const auto &v = frame[k];
			const Kind kind = tl.voices[v.voice].kind;
			if(kind == Kind::PCM && !furSample.count(v.source)) continue;
			// Pitch in 1/128 semitones, so that E5xx covers fine tuning.
			double semis;
			if(kind == Kind::PCM)
				// Captured rates are in the original sample's units. Fitting
				// scales the data and centerRate together, so compare with the
				// original rate.
				semis = 12.0 * Log2(v.pitch / std::max(1L, std::lround(tl.samples[v.source].rate)));
			else
				semis = 12.0 * Log2(v.pitch / 261.6255653);
			int total = static_cast<int>(std::lround((noteC4 + semis) * 128.0));
			if(total < 0 || total > 179 * 128)
			{
				clamped = true;
				total = std::clamp(total, 0, 179 * 128);
			}
			int vol;
			if(kind == Kind::PCM && (ch.pcmType == DIV_INS_MULTIPCM || ch.pcmType == DIV_INS_ES5506))
			{
				// Furnace's MultiPCM total level and ES5506 volume are
				// logarithmic: 0.375 dB per step below the maximum.
				vol = v.volume > 0 ? std::clamp(static_cast<int>(std::lround(ch.volMax + 20 * std::log10(v.volume) / 0.375)), 0, ch.volMax) : 0;
			} else if(kind == Kind::PCM)
				vol = static_cast<int>(std::lround(v.volume * ch.volMax));
			else
			{
				// Reproduce OpenMPT's carrier attenuation on the target's scale.
				const int tl0 = tl.patches[v.source][3] & 63, level = 63 - tl0;
				const int v63 = static_cast<int>(std::lround(v.volume * 63));
				const int scaled = v63 >= 63 ? level : (level * (v63 ? v63 + 1 : 0)) / 64;
				vol = std::max(0, ch.volMax - (level - scaled));
			}
			const int pan = std::clamp(static_cast<int>(std::lround(128 + v.pan * 127)), 0, 255);
			const bool retrigger = st.voice != v.voice || v.trigger || !st.playing;
			short *cell = nullptr;
			auto get = [&] { return cell ? cell : (cell = writer.Cell(static_cast<int>(c))); };
			if(retrigger)
			{
				const int note = std::min(179, (total + 64) / 128);
				const int pitch = std::clamp(total - note * 128, -128, 127);
				const int ins = instrument(kind, v.source, kind == Kind::FM ? ch.fmType : ch.pcmType);
				get()[DIV_PAT_NOTE] = static_cast<short>(note);
				cell[DIV_PAT_INS] = static_cast<short>(ins);
				cell[DIV_PAT_VOL] = static_cast<short>(vol);
				if(pitch != st.pitch) PatternWriter::SetFx(cell, PatternWriter::FxPitch, 0xe5, pitch + 0x80);
				if(pan != st.pan) PatternWriter::SetFx(cell, PatternWriter::FxPan, 0x80, pan);
				if(st.legato) PatternWriter::SetFx(cell, PatternWriter::FxLegato, 0xea, 0);
				if(kind == Kind::PCM && v.offset)
				{
					PatternWriter::SetFx(cell, PatternWriter::FxOff0, 0x90, v.offset & 0xff);
					if(v.offset > 0xff) PatternWriter::SetFx(cell, PatternWriter::FxOff1, 0x91, (v.offset >> 8) & 0xff);
					if(v.offset > 0xffff) PatternWriter::SetFx(cell, PatternWriter::FxOff2, 0x92, (v.offset >> 16) & 0xff);
				}
				st = ChanState{v.voice, true, true, false, ins, note, pitch, vol, pan};
				continue;
			}
			if(kind == Kind::FM && v.keyOff && st.keyOn)
			{
				get()[DIV_PAT_NOTE] = DIV_NOTE_REL;
				st.keyOn = false;
			}
			if(st.keyOn || kind == Kind::PCM)
			{
				int diff = total - st.note * 128;
				if(diff < -128 || diff > 127)
				{
					// Change the note without restarting it.
					const int note = std::min(179, (total + 64) / 128);
					get()[DIV_PAT_NOTE] = static_cast<short>(note);
					if(!st.legato) PatternWriter::SetFx(cell, PatternWriter::FxLegato, 0xea, 0xff);
					st.legato = true;
					st.note = note;
					diff = total - note * 128;
				}
				diff = std::clamp(diff, -128, 127);
				if(diff != st.pitch)
				{
					PatternWriter::SetFx(get(), PatternWriter::FxPitch, 0xe5, diff + 0x80);
					st.pitch = diff;
				}
			}
			if(vol != st.vol)
			{
				get()[DIV_PAT_VOL] = static_cast<short>(vol);
				st.vol = vol;
			}
			if(pan != st.pan)
			{
				PatternWriter::SetFx(get(), PatternWriter::FxPan, 0x80, pan);
				st.pan = pan;
			}
		}
		writer.EndFrame();
		if(j == frames.loop) loopOrder = std::max(0, writer.Order());
	}
	const int orders = writer.Finish(loopOrder);
	if(clamped) std::cerr << "Warning: some notes were outside Furnace's note range and were clamped.\n";
	if(lostWave) std::cerr << "Warning: OPN and OPM chips only have sine waves. OPL waveforms were replaced.\n";
	std::cerr << "Furnace song: " << tl.length << " s, " << layout.channels.size() << " chip channels, " << orders << " orders at " << rate << " Hz, "
			  << e.song.ins.size() << " instruments, " << e.song.sample.size() << " samples.\n";
	return Save(host, output, options);
}

std::vector<Output> ConvertFurnaceFile(const std::string &data, const ChipOptions &options, const std::filesystem::path &input, const std::filesystem::path &output)
{
	// Keeps the module's own chips. main() routes chip reassignment through
	// CaptureFurnace() instead.
	auto hostPtr = std::make_unique<EngineHost>();
	auto &host = *hostPtr;
	host.Load(data, input.filename().string());

	host.Init();
	for(int chip = 0; chip < host.e.song.systemLen; ++chip)
	{
		DivDispatch *d = host.e.getDispatch(chip);
		for(int m = 0; m < 4; ++m)
		{
			const size_t capacity = d->getSampleMemCapacity(m);
			if(!capacity) continue;
			for(int s = 0; s < host.e.song.sampleLen; ++s)
				if(host.e.song.sample[s]->renderOn[m][chip] && !d->isSampleLoaded(m, s) && host.e.song.sample[s]->samples)
				{
					std::cerr << "Warning: sample " << s << " does not fit " << host.e.getSystemName(host.e.song.system[chip]) << " memory.\n";
					break;
				}
		}
	}
	return Save(host, output, options);
}
}  // namespace conv
