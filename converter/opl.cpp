#include "stdafx.h"
#include "soundlib/Sndfile.h"
#include "soundlib/OPL.h"
#include <iostream>

OPENMPT_NAMESPACE_BEGIN

// Replace only the dummy PCM held by an AdLib sample. Patterns, keyboard
// mappings, instrument envelopes and sample gain continue to use its slot.
void RenderOPLSamples(CSoundFile &song, MODTYPE target)
{
	if(CSoundFile::SupportsOPL(target)) return;
	for(SAMPLEINDEX index = 1; index <= song.GetNumSamples(); ++index)
	{
		auto &sample = song.GetSample(index);
		if(!sample.uFlags[CHN_ADLIB]) continue;
		const unsigned rate = target == MOD_TYPE_MOD ? 8363 : 16726;
		const unsigned held = rate / 28 * 28;
		const unsigned tail = target == MOD_TYPE_IT ? rate / 2 : 0;
		const unsigned oversample = 4;
		OPL opl(rate * oversample);
		opl.Patch(0, sample.adlib);
		opl.Pan(0, 128);
		opl.Volume(0, 63, false);
		// The mixer maps 8363 Hz to 261625 mHz. Keep any tuning on the sample.
		opl.Frequency(0, 261625, false, false);
		std::vector<int32> buffer((held + tail) * oversample * 2);
		opl.Mix(buffer.data(), held * oversample, 65536);
		opl.NoteOff(0);
		if(tail) opl.Mix(buffer.data() + held * oversample * 2, tail * oversample, 65536);

		sample.SetAdlib(false);
		sample.uFlags.set(CHN_16BIT);
		sample.nLength = held + tail;
		sample.nC5Speed = Util::muldivr_unsigned(sample.nC5Speed ? sample.nC5Speed : 8363, rate, 8363);
		if(!sample.AllocateSample()) throw std::bad_alloc{};
		auto pcm = sample.sample16();
		int peak = 0, endPeak = 0;
		for(unsigned i = 0; i < sample.nLength; ++i)
		{
			int64 sum = 0;
			for(unsigned j = 0; j < oversample; ++j)
				sum += buffer[2 * (i * oversample + j)];
			pcm[i] = mpt::saturate_cast<int16>(sum / (oversample * 2048));
			peak = std::max(peak, std::abs(int(pcm[i])));
			if(i >= held - rate / 8 && i < held) endPeak = std::max(endPeak, std::abs(int(pcm[i])));
		}
		if(endPeak > std::max(8, peak / 128))
		{
			// Find a close waveform match on SPU block boundaries, then blend
			// into the samples just preceding that point to avoid a click.
			constexpr unsigned blend = 128;
			unsigned start = 0;
			int64 best = std::numeric_limits<int64>::max();
			for(unsigned p = held / 56 * 28; p < held - rate / 8; p += 28)
			{
				int64 cost = 0;
				for(unsigned j = 1; j <= blend; ++j)
				{
					int64 diff = pcm[p - j] - pcm[held - j];
					cost += diff * diff;
				}
				if(cost < best)
				{
					best = cost;
					start = p;
				}
			}
			for(int j = 1; j <= int(blend); ++j)
				pcm[held - j] = int16((pcm[held - j] * j + pcm[start - j] * (int(blend) - j)) / int(blend));
			if(tail)
				sample.SetSustainLoop(start, held, true, false, song);
			else
				sample.SetLoop(start, held, true, false, song);
		}
		if(tail)
			for(int j = 0; j < 128; ++j)
				pcm[sample.nLength - 1 - j] = int16(pcm[sample.nLength - 1 - j] * j / 128);
		std::cerr << "OPL sample " << index << " converted to mono PCM" << (peak ? ".\n" : " (silent patch).\n");
	}
}

OPENMPT_NAMESPACE_END
