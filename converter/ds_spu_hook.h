// Hooks ds.cmake adds to a copy of in_xsf's DeSmuME SPU.cpp for ds_in.cpp.
#pragma once

// A channel starts (SOUNDxCNT start bit), after its registers are set.
extern void (*conv_ds_keyon_hook)(int channel);
// An SPU register store (address & 0xFFF).
extern void (*conv_ds_store_hook)(unsigned address);
// SPU_Emulate_core produced this many samples (once per scanline).
extern void (*conv_ds_core_hook)(int samples);
