#pragma once
// Forced into VBA-M's sources and gsf_in.cpp (gsf.cmake). VBA-M's copy of
// blargg's Blip_Buffer and Gb_Apu shares class names with game-music-emu's,
// with other layouts; the linker would merge their inline functions (it did:
// VBA-M ran gme's Blip_Synth::offset and crashed). These names keep them apart.
#define Blip_Buffer vbam_Blip_Buffer
#define Blip_Synth vbam_Blip_Synth
#define Blip_Synth_ vbam_Blip_Synth_
#define Blip_Synth_Fast_ vbam_Blip_Synth_Fast_
#define Blip_Reader vbam_Blip_Reader
#define blip_eq_t vbam_blip_eq_t
#define BLIP_READER_BASS vbam_BLIP_READER_BASS
#define Multi_Buffer vbam_Multi_Buffer
#define Mono_Buffer vbam_Mono_Buffer
#define Stereo_Buffer vbam_Stereo_Buffer
#define Stereo_Mixer vbam_Stereo_Mixer
#define Silent_Blip_Buffer vbam_Silent_Blip_Buffer
#define Tracked_Blip_Buffer vbam_Tracked_Blip_Buffer
#define Gb_Apu vbam_Gb_Apu
#define Gb_Osc vbam_Gb_Osc
#define Gb_Env vbam_Gb_Env
#define Gb_Square vbam_Gb_Square
#define Gb_Sweep_Square vbam_Gb_Sweep_Square
#define Gb_Noise vbam_Gb_Noise
#define Gb_Wave vbam_Gb_Wave
