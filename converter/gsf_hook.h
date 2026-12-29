#pragma once
// Hooks that gsf.cmake adds to the copy of VBA-M's gba/Sound.cpp.
#include <cstdint>

class Gb_Apu;

// A sound register byte (address 0x60-0xA7) before VBA-M applies it.
extern void (*conv_gsf_psg_hook)(uint32_t address, uint8_t data);
// FIFO A (0) or B (1) outputs its next sample (signed 8-bit).
extern void (*conv_gsf_pcm_hook)(int fifo, int sample);
// A sound frame ends: SOUND_CLOCK_TICKS clocks have passed.
extern void (*conv_gsf_frame_hook)();
Gb_Apu *conv_gsf_apu();
// Clocks since the current sound frame began.
int conv_gsf_blip_time();
// Clocks between overflows of timer 0 or 1 (gba/GBA.cpp).
int conv_gsf_timer_period(int timer);
