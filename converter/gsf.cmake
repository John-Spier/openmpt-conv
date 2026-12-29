# GSF: in_xsf's VBA-M core (GPL-2.0-or-later; ARM7TDMI, HLE BIOS, the Game
# Boy APU and Direct Sound FIFOs) plays the ROM. gsf_in.cpp records the GB
# sound registers, the samples each FIFO outputs and the APU's channel state,
# through hooks added to a copy of the core in the build folder:
# - Sound.cpp: every sound register byte written (soundEvent), every FIFO
#   sample (timer_overflowed), the end of each sound frame (psoundTickfn),
#   plus accessors for the APU and the time within the frame;
# - GBA.cpp: the period of timers 0 and 1 (Direct Sound rates);
# - Gb_Apu.h, Gb_Oscs.h: friend access for reading the oscillators.
set(gsf_src "${xsf}/in_gsf/vbam")
if(NOT EXISTS "${gsf_src}/gba/Sound.cpp")
  message(FATAL_ERROR "Run git submodule update --init converter/in_xsf")
endif()
set(gsf_gen "${CMAKE_CURRENT_BINARY_DIR}/gsf/vbam")
function(gsf_replace from to)
  string(FIND "${text}" "${from}" at)
  if(at EQUAL -1)
    message(FATAL_ERROR "in_xsf's in_gsf/vbam/${f} changed; update gsf.cmake")
  endif()
  string(REPLACE "${from}" "${to}" out "${text}")
  set(text "${out}" PARENT_SCOPE)
endfunction()
file(GLOB_RECURSE gsf_files RELATIVE "${gsf_src}" CONFIGURE_DEPENDS "${gsf_src}/*.cpp" "${gsf_src}/*.h")
set(gsf_sources)
foreach(f IN LISTS gsf_files)
  file(READ "${gsf_src}/${f}" text)
  if(f STREQUAL "gba/Sound.cpp")
    gsf_replace("void soundEvent(uint32_t address, uint8_t data)" "void soundEvent(uint32_t address, uint8_t data)
#define CONV_GSF_PSG_HOOK if(conv_gsf_psg_hook) conv_gsf_psg_hook(address, data);")
    string(REGEX REPLACE "(#define CONV_GSF_PSG_HOOK[^\n]*\n[\r\n]*{)" "\\1 CONV_GSF_PSG_HOOK" text "${text}")
    gsf_replace("this->readIndex = (this->readIndex + 1) & 31;" "this->readIndex = (this->readIndex + 1) & 31; if(conv_gsf_pcm_hook) conv_gsf_pcm_hook(this->which, this->dac);")
    gsf_replace("end_frame(SOUND_CLOCK_TICKS);" "end_frame(SOUND_CLOCK_TICKS); if(conv_gsf_frame_hook) conv_gsf_frame_hook();")
    if(NOT text MATCHES "{ CONV_GSF_PSG_HOOK")
      message(FATAL_ERROR "in_xsf's in_gsf/vbam/gba/Sound.cpp changed; update gsf.cmake")
    endif()
    set(text "#include \"gsf_hook.h\"\n${text}
void (*conv_gsf_psg_hook)(uint32_t, uint8_t) = nullptr;
void (*conv_gsf_pcm_hook)(int, int) = nullptr;
void (*conv_gsf_frame_hook)() = nullptr;
Gb_Apu *conv_gsf_apu() { return gb_apu.get(); }
int conv_gsf_blip_time() { return blip_time(); }
")
  elseif(f STREQUAL "gba/GBA.cpp")
    gsf_replace("static int timer0Reload = 0;" "static int timer0Reload = 0;")
    set(text "${text}
int conv_gsf_timer_period(int timer)
{
	return (0x10000 - (timer ? timer1Reload : timer0Reload)) << (timer ? timer1ClockReload : timer0ClockReload);
}
")
  elseif(f STREQUAL "apu/Gb_Apu.h")
    gsf_replace("int read_status();" "int read_status();
	friend struct ConvGsfAccess;")
  elseif(f STREQUAL "apu/Gb_Oscs.h")
    gsf_replace("friend class Gb_Apu;" "friend class Gb_Apu;
	friend struct ConvGsfAccess;")
  endif()
  file(WRITE "${gsf_gen}/${f}.tmp" "${text}")
  configure_file("${gsf_gen}/${f}.tmp" "${gsf_gen}/${f}" COPYONLY)
  if(f MATCHES "\\.cpp$")
    list(APPEND gsf_sources "${gsf_gen}/${f}")
  endif()
endforeach()
add_library(vbam-gsf STATIC ${gsf_sources})
target_include_directories(vbam-gsf PUBLIC ${CMAKE_CURRENT_BINARY_DIR}/gsf ${xsf}/in_xsf_framework
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
if(NOT WIN32)
  # in_xsf's framework headers include <windows.h>; ds.cmake's stub has what they need.
  target_include_directories(vbam-gsf BEFORE PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/ds_compat)
endif()
target_compile_features(vbam-gsf PUBLIC cxx_std_17)
if(MSVC)
  set_property(TARGET vbam-gsf PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  target_compile_options(vbam-gsf PRIVATE /w /utf-8)
  target_compile_definitions(vbam-gsf PUBLIC NOMINMAX PRIVATE _SBCS _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(vbam-gsf PRIVATE -w)
endif()
# Keep VBA-M's blargg classes apart from game-music-emu's (gsf_rename.h).
if(MSVC)
  set(gsf_rename /FI${CMAKE_CURRENT_SOURCE_DIR}/gsf_rename.h)
else()
  set(gsf_rename -include ${CMAKE_CURRENT_SOURCE_DIR}/gsf_rename.h)
endif()
target_compile_options(vbam-gsf PRIVATE ${gsf_rename})
set_source_files_properties(gsf_in.cpp PROPERTIES COMPILE_OPTIONS "${gsf_rename}")
target_link_libraries(openmpt-conv PRIVATE vbam-gsf)
