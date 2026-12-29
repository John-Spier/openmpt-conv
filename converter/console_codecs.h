#pragma once
// Sample encoders of the console writers, for the other Nugget formats.
#include <cstdint>
#include <string>
#include <vector>

namespace conv
{
// The AICA's Yamaha 4-bit ADPCM: two points a byte, low nibble first
// (manatee_out.cpp).
std::string YamahaAdpcm(const std::vector<int16_t> &pcm);
// The DS's IMA ADPCM: a word of state (first point, step index), then two
// points a byte, low nibble first (sdat_out.cpp).
std::string DsImaAdpcm(const std::vector<int16_t> &pcm);
// N64 VADPCM of points on whole 16-point frames, looping from loopStart (a
// multiple of 16; negative: no loop) to the end: order, predictor count, the
// coefficients, the 16 loop state values (zero without a loop), then the
// frames, all big-endian (n64_out.cpp).
std::string VadpcmSample(const std::vector<int16_t> &pcm, int64_t loopStart);
}  // namespace conv
