#include "psx.h"
#include "supportpsx/xm-convert.h"
#include "supportpsx/adpcm.h"
#include "tools/modconv/stretch.h"
#include "tools/modconv/layout.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iostream>
#include <numbers>
#include <random>
#include <stdexcept>

int redux_modconv(int argc, char **argv);

namespace psx
{
namespace
{
namespace fs = std::filesystem;
using namespace std;
using PCM = vector<int16_t>;

void check(bool ok, const string &message)
{
	if(!ok) throw runtime_error(message);
}

unsigned get(const string &s, size_t pos, unsigned width = 2, bool big = false)
{
	check(pos <= s.size() && width <= s.size() - pos, "Truncated tracker data.");
	unsigned n = 0;
	for(unsigned i = 0; i < width; ++i)
		n = n * 256 + uint8_t(s[pos + (big ? i : width - 1 - i)]);
	return n;
}

void put(string &s, size_t pos, unsigned value, unsigned width = 2, bool big = false)
{
	for(unsigned i = 0; i < width; ++i)
	{
		s.at(pos + (big ? width - 1 - i : i)) = char(value);
		value >>= 8;
	}
	check(!value, "Value exceeds the format's field size.");
}

vector<bool> selection(const string &list, size_t count)
{
	vector<bool> selected(count, list == "all");
	if(list == "all" || list.empty()) return selected;
	size_t pos = 0;
	while(true)
	{
		unsigned index = 0;
		auto end = list.data() + list.size();
		auto [ptr, ec] = from_chars(list.data() + pos, end, index);
		check(ec == errc{} && index && index <= count && (ptr == end || *ptr == ','), "Use --stretch all or a comma-separated list of valid 1-based sample numbers.");
		selected[index - 1] = true;
		if(ptr == end) break;
		pos = ptr - list.data() + 1;
	}
	return selected;
}

// Resample the attack and loop at the same rate. Wrap filter taps through
// the loop instead of mixing the tail with silence at the seam.
PCM resample(const PCM &src, unsigned start, unsigned loop, unsigned length, unsigned newLoop)
{
	const double rate = loop ? double(newLoop) / loop : double(length) / src.size();
	const double cutoff = min(1.0, rate);
	const int radius = int(10 / cutoff);
	PCM result(length);
	for(unsigned i = 0; i < length; ++i)
	{
		const bool inLoop = loop && i >= length - newLoop;
		double x = inLoop ? start + (i - (length - newLoop)) / rate : i / rate;
		double sum = 0, weights = 0;
		for(int j = int(x) - radius; j <= int(x) + radius; ++j)
		{
			double d = (j - x) * cutoff;
			if(abs(d) >= 10) continue;
			double t = numbers::pi * d;
			double weight = (abs(t) < 1e-8 ? 1 : sin(t) / t) * (0.5 + 0.5 * cos(t / 10));
			int p = j;
			if(loop && (inLoop || j >= int(start + loop)))
				p = int(start) + ((j - int(start)) % int(loop) + int(loop)) % int(loop);
			if(p >= 0 && size_t(p) < src.size()) sum += src[p] * weight;
			weights += weight;
		}
		result[i] = int16_t(clamp(lround(sum / weights), -32768l, 32767l));
	}
	return result;
}

struct Sample
{
	size_t header;
	unsigned instrument, slot;
	PCM pcm;
	unsigned start = 0, loop = 0;
	int tune = 0;  // XM units, 128 per semitone
	bool pingpong = false;
	bool aligned = false;
	bool resized = false;
	unsigned bankSlot = 0;
	unsigned padding() const { return aligned ? (28 - start % 28) % 28 : 0; }

	unsigned period() const { return pingpong ? 2 * loop : loop; }

	unsigned bytes() const
	{
		// A leading zero block for VAG and a terminating block for one-shots.
		if(pcm.empty()) return 0;
		// Only expansion replaces a sample's post-loop tail. Forward banks
		// keep the original allocation, including any trailing frames.
		unsigned frames = padding() + (pingpong && loop ? start + period() : unsigned(pcm.size()));
		return 16 * (1 + (frames + 27) / 28 + (loop ? 0 : 1));
	}

	bool resize(bool halve, bool align)
	{
		if(pcm.empty()) return false;
		unsigned body = halve ? (loop + 1) / 2 : loop;
		if(loop && align)
		{
			unsigned unit = pingpong ? 14 : 28;
			body = max(1u, (body + unit / 2) / unit) * unit;
		}
		const double rate = loop ? double(body) / loop : 0.5;
		if(rate * start + body > 16 * 1024 * 1024) return false;
		unsigned n = loop ? unsigned(lround(start * rate)) + body : unsigned((pcm.size() + 1) / 2);
		if(halve && n >= pcm.size()) return false;
		if(!halve && body == loop) return true;
		int adjusted = tune + int(lround(1536 * log2(loop ? rate : double(n) / pcm.size())));
		if(adjusted < -96 * 128 || adjusted >= 96 * 128) return false;
		pcm = resample(pcm, start, loop, n, body);
		resized = true;
		start = loop ? n - body : 0;
		loop = body;
		tune = adjusted;
		return true;
	}
};

struct XM
{
	string track;
	vector<Sample> samples;
	unsigned bankSlots = 0;
	// Insertion points for the PCM omitted from a Page track.
	vector<pair<size_t, size_t>> groups;

	XM(const string &data, bool packed, bool page, bool pingPong, bool vabOnly)
	{
		check(get(data, 70) <= 256 && get(data, 72) <= 128 && get(data, 58) == 0x104, "Expected XM 1.04.");
		unsigned channels = get(data, 68);
		check(channels && channels <= 32, "Too many channels for the PSX player.");
		size_t pos = 60ull + get(data, 60, 4);
		check(pos >= 80 && pos <= data.size(), "Invalid XM header.");
		track = data.substr(0, pos);
		if(packed) put(track, 58, 0xddba);
		for(unsigned pat = 0; pat < get(data, 70); ++pat)
		{
			unsigned header = get(data, pos, 4), rows = get(data, pos + 5), size = get(data, pos + 7);
			check(header >= 9 && rows && rows <= 256 && pos + header + size <= data.size(), "Invalid XM pattern.");
			if(!packed)
			{
				track.append(data, pos, header + size);
				pos += header + size;
				continue;
			}
			size_t base = track.size();
			track.append(data, pos, header);
			pos += header;
			const auto end = pos + size;
			for(unsigned row = 0; row < rows; ++row)
			{
				for(unsigned ch = 0; size && ch < channels; ++ch)
				{
					check(pos < end, "Short XM pattern.");
					uint8_t mask = data[pos];
					unsigned n = mask & 128 ? 1 + popcount(mask & 31u) : 5;
					check(pos + n <= end, "Short XM cell.");
					// XM2PSX consumes all cells but packs only the 24 hardware voices.
					if(mask != 128 && ch < 24)
					{
						track += char(ch);
						track.append(data, pos, n);
					}
					pos += n;
				}
				track += char(255);
			}
			check(pos == end, "Unexpected XM pattern padding.");
			put(track, base + 7, unsigned(track.size() - base - header));
		}
		for(unsigned ins = 0; ins < get(data, 72); ++ins)
		{
			unsigned h = get(data, pos, 4), count = get(data, pos + 27);
			unsigned sh = count ? get(data, pos + 29, 4) : 0;
			check(count <= 254 && h >= 29 && (!count || (h >= 33 && sh == 40)) && pos + h + count * sh <= data.size(), "Invalid XM instrument.");
			size_t head = track.size() + h;
			track.append(data, pos, h + count * sh);
			pos += h + count * sh;
			// XM2PSX assigns an empty bank slot even to instruments with no sample headers.
			if(page && !count)
			{
				if(h >= 33) put(track, head - h + 29, 0, 4);
				++bankSlots;
			}
			for(unsigned j = 0; j < count; ++j, head += sh)
			{
				Sample s{head, ins, j, {}};
				unsigned type = uint8_t(track[head + 14]), width = type & 16 ? 2 : 1;
				unsigned len = get(track, head, 4);
				check(!(type & 32) && (page || len % width == 0) && pos + len <= data.size(), "Invalid or stereo XM sample.");
				// Page VAB has one slot per instrument, even for multisamples.
				if(vabOnly && j)
				{
					pos += len;
					continue;
				}
				s.bankSlot = ++bankSlots;
				s.start = get(track, head + 4, 4) / width;
				if(type & 3) s.loop = get(track, head + 8, 4) / width;
				if(s.start >= len / width || !s.loop) s.start = s.loop = 0;
				s.loop = min(s.loop, len / width - s.start);
				s.tune = int8_t(track[head + 16]) * 128 + int8_t(track[head + 13]);
				// Both 0x02 and FT2's 0x03 mean bidirectional. Only the
				// encoded wave expands. The external XM header stays in PCM units.
				s.pingpong = pingPong && (type & 2);
				uint16_t acc = 0;
				s.pcm.reserve(len / width);
				// Some FT2 files have a dangling byte after the last 16-bit frame.
				// Consume the full declared size, decoding only complete frames.
				for(size_t i = 0; i + width <= len; i += width)
				{
					acc += uint8_t(data[pos + i]);
					if(width == 2) acc += uint8_t(data[pos + i + 1]) << 8;
					s.pcm.push_back(int16_t(width == 2 ? acc : acc << 8));
				}
				pos += len;
				samples.push_back(move(s));
			}
			groups.emplace_back(track.size(), samples.size());
		}
		check(bankSlots <= (page ? 255u : 254u), "Too many samples for the PSX player.");
	}

	bool prepare(const Options &opt, unsigned budget, bool page)
	{
		bool reduced = false;
		auto use = selection(opt.stretch, samples.size());
		for(size_t i = 0; i < samples.size(); ++i)
		{
			auto &s = samples[i];
			if(s.loop && use[i])
			{
				s.aligned = true;
				auto before = s.loop;
				check(s.resize(false, true), "Loop stretch exceeds XM tuning range.");
				cerr << "Sample " << i + 1 << " loop " << before << " -> " << s.loop << " frames\n";
			}
		}
		if(page)
		{
			vector<bool> fixed(samples.size());
			while(true)
			{
				uint64_t total = 0;
				size_t best = samples.size();
				for(size_t i = 0; i < samples.size(); ++i)
				{
					total += samples[i].bytes();
					if(!fixed[i] && (best == samples.size() || samples[i].bytes() > samples[best].bytes())) best = i;
				}
				if(total <= budget) break;
				check(opt.fit && best < samples.size(), "Page samples exceed SPU budget. Try --fit or reduce the reserve.");
				auto &s = samples[best];
				if(!s.resize(true, use[best]))
					fixed[best] = true;
				else
				{
					reduced = true;
					cerr << "Reduced sample " << best + 1 << " to " << s.pcm.size() << " frames\n";
				}
			}
		}
		for(auto &s : samples)
		{
			if(page && !s.resized) continue;
			auto h = s.header;
			unsigned width = (track[h + 14] & 16) ? 2 : 1;
			put(track, h, unsigned(s.pcm.size() * width), 4);
			put(track, h + 4, s.start * width, 4);
			put(track, h + 8, s.loop * width, 4);
			if(s.tune != int8_t(track[h + 16]) * 128 + int8_t(track[h + 13]))
			{
				int rel = s.tune / 128;
				track[h + 16] = char(rel);
				track[h + 13] = char(s.tune - rel * 128);
			}
		}
		return reduced;
	}

	string withPCM() const
	{
		string result;
		size_t start = 0, i = 0;
		for(auto [end, count] : groups)
		{
			result.append(track, start, end - start);
			start = end;
			for(; i < count; ++i)
			{
				auto &s = samples[i];
				bool wide = track[s.header + 14] & 16;
				int prev = 0;
				for(auto v : s.pcm)
				{
					int next = wide ? v : v >> 8;
					uint16_t delta = uint16_t(next - prev);
					result += char(delta);
					if(wide) result += char(delta >> 8);
					prev = next;
				}
			}
		}
		return groups.empty() ? track : result;
	}
};

string encodePage(const Sample &s)
{
	PCSX::ADPCM::Encoder encoder;
	encoder.reset();
	encoder.setCarryCompensation(true);
	string data(s.bytes(), 0);
	unsigned pad = s.padding();
	unsigned blocks = unsigned(data.size() / 16) - 1 - (s.loop ? 0 : 1);
	// Manual XM2PSX banks round starts up except for a one-frame
	// overhang. Keep a short loop inside the final encoded block.
	unsigned loopBlock = min((s.start + pad + 26) / 28, blocks - 1);
	for(unsigned b = 0; b < blocks; ++b)
	{
		int16_t input[28]{};
		for(unsigned i = 0; i < 28; ++i)
		{
			unsigned frame = b * 28 + i;
			if(frame < pad) continue;
			frame -= pad;
			if(s.loop && frame >= s.start)
			{
				unsigned phase = (frame - s.start) % s.period();
				if(phase >= s.loop) phase = s.period() - 1 - phase;
				frame = s.start + phase;
			}
			if(frame < s.pcm.size()) input[i] = s.pcm[frame];
		}
		auto *p = reinterpret_cast<uint8_t *>(data.data() + 16 * (1 + b));
		encoder.processSPUBlock(input, p, PCSX::ADPCM::Encoder::BlockAttribute::OneShot, s.loop && b == loopBlock);
		p[1] = s.loop ? 2 | (b == loopBlock ? 4 : 0) | (b + 1 == blocks ? 1 : 0) : 0;
	}
	if(!s.loop) data[data.size() - 15] = 7;
	return data;
}

string vab(const string &sizes, const string &body, unsigned count)
{
	// Single program with sixteen tone records, as in XM2PSX's xm.vab.
	string header(2592, 0);
	header.replace(0, 4, "pBAV");
	put(header, 4, 5, 4);
	// XM2PSX excludes the 512-byte offset table from this size field.
	put(header, 12, unsigned(header.size() + body.size()), 4);
	put(header, 18, 1);
	put(header, 20, 1);
	put(header, 22, count);
	put(header, 24, 0x407f);
	for(unsigned i = 32; i < 2080; i += 16)
	{
		put(header, i, 0xe0007f01, 4);
		header[i + 4] = 64;
	}
	for(unsigned i = 2080; i < 2592; i += 32)
	{
		put(header, i + 2, 0x407f);
		header[i + 4] = 60;
		header[i + 7] = 127;
		put(header, i + 16, 0x80ff);
		put(header, i + 22, 1);
	}
	return header + sizes + body;
}

fs::path sibling(fs::path path, const char *ext)
{
	return path.replace_extension(ext);
}

vector<Output> pageFiles(XM &xm, const fs::path &path, const Options &opt, unsigned &used)
{
	vector<Output> files;
	files.push_back({path, move(xm.track)});
	string sizes(512, 0), body, vabSizes(512, 0), vabBody;
	auto stem = sibling(path, "");
	for(size_t i = 0; i < xm.samples.size(); ++i)
	{
		auto &s = xm.samples[i];
		if(s.pcm.empty()) continue; // keep a zero entry without writing a fake VAG
		auto encoded = encodePage(s);
		put(sizes, s.bankSlot * 2, unsigned(encoded.size() / 8));
		body += encoded;
		if(!s.slot && (opt.bank == "vab" || opt.bank == "all"))
		{
			put(vabSizes, (s.instrument + 1) * 2, unsigned(encoded.size() / 8));
			vabBody += encoded;
		}
		if(opt.bank == "vag" || opt.bank == "all")
		{
			string header(48, 0);
			header.replace(0, 4, "VAGp");
			put(header, 4, 32, 4, true);
			put(header, 12, unsigned(encoded.size()), 4, true);
			put(header, 16, 44100, 4, true);
			header[32] = '0';
			auto name = stem;
			name += "_" + to_string(s.instrument) + "_" + to_string(s.slot) + ".vag";
			files.push_back({name, header + encoded});
		}
	}
	used = unsigned(body.size());
	if(opt.bank == "vab" || opt.bank == "all")
		files.push_back({sibling(path, ".vab"), vab(vabSizes, vabBody, unsigned(xm.groups.size()))});
	if(opt.bank == "xmh" || opt.bank == "all")
	{
		files.push_back({sibling(path, ".xmh"), move(sizes)});
		files.push_back({sibling(path, ".xmb"), move(body)});
	}
	return files;
}

vector<Output> nugget(string xm, const fs::path &path, unsigned budget, const Options &opt, unsigned &used)
{
	using namespace PCSX;
	IO<File> input(new BufferFile(xm.data(), xm.size()));
	IO<File> song(new BufferFile(FileOps::READWRITE)), samples(new BufferFile(FileOps::READWRITE));
	XMConvert::Options options;
	options.log = [](string_view message)
	{
		cerr << message;
	};
	bool reduced = false;
	options.reduced = &reduced;
	options.fit = opt.fit;
	options.spuBudget = budget;
	check(XMConvert::convert(input, "module.xm", song, samples, options), "Nugget XM conversion failed.");
	if(opt.onlyIfShrunk && !reduced) return {};
	auto bytes = [](IO<File> file)
	{
		auto data = file.asA<BufferFile>()->borrow();
		return data.size() ? string(reinterpret_cast<const char *>(data.data()), data.size()) : string{};
	};
	used = unsigned(samples->size());
	return {{path, bytes(song)}, {sibling(path, ".smp"), bytes(samples)}};
}

// Keep the original modconv CLI and its per-sample diagnostics. Only temporary
// files are passed to it, so a failed fit cannot leave a partial user file.
struct Scratch
{
	fs::path dir;
	Scratch()
	{
		random_device rng;
		for(int n = 0; n < 16; ++n)
		{
			dir = fs::temp_directory_path() / ("openmpt-conv-" + to_string(rng()) + "-" + to_string(rng()));
			if(fs::create_directory(dir)) return;
		}
		throw runtime_error("Cannot create temporary directory.");
	}
	~Scratch()
	{
		error_code ec;
		fs::remove(dir / "in.mod", ec);
		fs::remove(dir / "out.hit", ec);
		fs::remove(dir, ec);
	}
	string name(const char *file) const
	{
		auto utf8 = (dir / file).u8string();
		return string(utf8.begin(), utf8.end());
	}
};

string runModconv(const string &mod, const string &stretch)
{
	Scratch tmp;
	ofstream input(tmp.dir / "in.mod", ios::binary);
	input.write(mod.data(), mod.size());
	input.close();
	check(bool(input), "Cannot write temporary MOD.");
	vector<string> args{"modconv", tmp.name("in.mod"), "-o", tmp.name("out.hit")};
	if(!stretch.empty()) args.insert(args.end(), {"--stretch", stretch});
	vector<char *> argv;
	for(auto &s : args)
		argv.push_back(s.data());
	argv.push_back(nullptr);
	check(redux_modconv(int(args.size()), argv.data()) == 0, "HIT conversion failed.");
	ifstream output(tmp.dir / "out.hit", ios::binary);
	return {istreambuf_iterator<char>(output), istreambuf_iterator<char>()};
}

vector<Output> hit(string mod, const fs::path &path, const Options &opt, unsigned budget, unsigned &used)
{
	using namespace PCSX::ModConv;
	auto selected = selection(opt.stretch, 31);
	check(mod.size() >= 1084, "Invalid intermediate MOD.");
	unsigned channels = 4;
	if(mod[1080] != 'M')
	{
		channels = mod[1080] - '0';
		if(mod[1081] != 'C') channels = channels*10 + mod[1081] - '0';
	}
	check(channels && channels <= 24, "HIT supports up to 24 channels.");
	auto *orders = reinterpret_cast<const uint8_t *>(mod.data() + 952);
	unsigned offset = 1084 + 256 * channels * (1 + *max_element(orders, orders + 128));
	check(offset <= mod.size(), "Invalid MOD pattern size.");
	vector<uint8_t> patterns(mod.begin() + 1084, mod.begin() + offset);
	auto cells = mapCells(patterns, channels, orders, min(128u, unsigned(uint8_t(mod[950]))));
	auto notes = notesPerSample(patterns, cells);
	vector<optional<Stretch>> shifts(32);
	struct Part
	{
		PCM pcm;
		unsigned start, loop, encoded;
		int fine;
	};
	vector<Part> parts;
	size_t pos = offset;
	for(unsigned i = 0; i < 31; ++i)
	{
		unsigned h = 42 + 30 * i;
		auto length = 2 * get(mod, h, 2, true);
		auto l = computeLayout(length / 2, get(mod, h + 4, 2, true), get(mod, h + 6, 2, true));
		check(pos + length <= mod.size(), "Truncated MOD samples.");
		Part p{{}, l.loopStart, l.loopLength, 0, finetuneFromNibble(mod[h + 2])};
		for(unsigned j = 0; j < length; ++j)
			p.pcm.push_back(int8_t(mod[pos++]) * 256);
		parts.push_back(move(p));
	}
	while(true)
	{
		unsigned total = 0, largest = 0, best = 31;
		for(unsigned i = 0; i < 31; ++i)
		{
			auto &p = parts[i];
			auto l = computeLayout(unsigned(p.pcm.size() / 2), p.start / 2, p.loop / 2);
			p.encoded = l.encodedLength;
			if(selected[i] && l.hasLoop && !l.exact)
			{
				auto ns = notes[i + 1];
				if(shifts[i + 1])
					for(int &n : ns)
						n = clamp(n + shifts[i + 1]->semitones, 0, c_maxNote);
				auto st = chooseStretch(l.loopLength, p.fine, ns);
				unsigned start = unsigned(lround(p.start * st.ratio() / 2));
				auto scaled = computeLayout(start + st.newLoopLength / 2, start, st.newLoopLength / 2);
				if(!st.offTable && st.worstCents < st.roundedCents && scaled.encodedLength < 65536)
					p.encoded = scaled.encodedLength;
			}
			total += p.encoded;
			if(p.encoded > largest && p.pcm.size() >= 8 && (!p.loop || p.loop >= 8))
			{
				best = i;
				largest = p.encoded;
			}
		}
		if(total <= budget && largest < 65536) break;
		check(opt.fit && best < 31, "HIT exceeds the SPU budget or 16-bit sample length. Try --fit or reduce the reserve.");
		auto &p = parts[best];
		auto &shift = shifts[best + 1];
		if(!shift) shift = Stretch{1, 1, 0, p.fine, p.fine};
		shift->loopLength *= 2;
		shift->semitones -= 12;
		unsigned body = (p.loop / 4) * 2;
		unsigned begin = (p.start / 4) * 2;
		unsigned n = body ? begin + body : unsigned(p.pcm.size() / 4) * 2;
		p.pcm = resample(p.pcm, p.start, p.loop, n, body);
		p.loop = body;
		p.start = begin;
		cerr << "Reduced HIT sample " << best + 1 << " to " << n << " frames\n";
	}
	if(opt.onlyIfShrunk && none_of(shifts.begin(), shifts.end(), [](const auto &s){ return s.has_value(); }))
		return {};
	for(auto &msg : rewritePatterns(patterns, cells, shifts))
		cerr << msg << '\n';
	copy(patterns.begin(), patterns.end(), mod.begin() + 1084);
	mod.resize(offset);
	for(unsigned i = 0; i < 31; ++i)
	{
		auto &p = parts[i];
		unsigned h = 42 + 30 * i;
		put(mod, h, unsigned(p.pcm.size() / 2), 2, true);
		put(mod, h + 4, p.start / 2, 2, true);
		put(mod, h + 6, p.loop ? p.loop / 2 : 1, 2, true);
		for(auto v : p.pcm)
			mod += char(v >> 8);
	}
	auto result = runModconv(mod, opt.stretch);
	size_t expected = offset;
	for(unsigned i = 0; i < 31; ++i)
		expected += get(result, 42 + i * 30, 2, true);
	check(result.size() == expected, "Incomplete HIT sample data.");
	used = unsigned(result.size() - offset);
	if(!opt.split) return {{path, move(result)}};
	return {{path, result.substr(0, offset)}, {sibling(path, ".smp"), result.substr(offset)}};
}
}  // namespace

vector<Output> convert(string module, const fs::path &path, const Options &opt)
{
	const unsigned budget = capacity - opt.reserve;
	unsigned used = 0;
	vector<Output> files;
	if(opt.format == Format::Nugget && opt.console != "ps1")
		return consoleNugget(module, path, opt);
	if(opt.format == Format::Hit)
		files = hit(move(module), path, opt, budget, used);
	else
	{
		const bool page = opt.format != Format::Nugget;
		if(page || !opt.stretch.empty())
		{
			XM xm(module, opt.format == Format::Packed, page, opt.pingPong, page && opt.bank == "vab");
			bool reduced = xm.prepare(opt, budget, page);
			if(page && opt.onlyIfShrunk && !reduced) return {};
			if(page)
				files = pageFiles(xm, path, opt, used);
			else
				module = xm.withPCM();
		}
		if(!page) files = nugget(move(module), path, budget, opt, used);
	}
	if(files.empty()) return {};
	check(used <= budget, "Encoded samples exceed SPU RAM budget.");
	cerr << "SPU samples: " << used << " / " << budget << " bytes, reverb reserve " << opt.reserve << " bytes\n";
	return files;
}
}  // namespace psx
