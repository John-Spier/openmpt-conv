# in_xsf (CyberBotX; the plugins BSD-style, its DeSmuME core GPL-2.0-or-later)
# plays 2SF files on DeSmuME's ARM9/ARM7, HLE BIOS and SPU. ds_in.cpp records
# the SPU through hooks added to a copy of SPU.cpp: channel key-ons, register
# stores and the samples produced each scanline. Only the emulator core is
# built (no Winamp or wxWidgets parts), from a copy of the desmume and spu
# folders without the x86 JIT (it hangs in this use, and the interpreter runs
# about ten times faster than real time); the checkout remains unchanged.
set(xsf "${CMAKE_CURRENT_SOURCE_DIR}/in_xsf/src")
set(ds "${xsf}/in_2sf")
if(NOT EXISTS "${ds}/desmume/SPU.cpp")
  message(FATAL_ERROR "Run git submodule update --init converter/in_xsf")
endif()
set(ds_gen "${CMAKE_CURRENT_BINARY_DIR}/ds")

file(GLOB_RECURSE ds_files RELATIVE "${ds}" CONFIGURE_DEPENDS "${ds}/desmume/*" "${ds}/spu/*")
list(FILTER ds_files EXCLUDE REGEX "utils/AsmJit|arm_jit\\.cpp$")
foreach(f IN LISTS ds_files)
  file(READ "${ds}/${f}" text)
  if(f STREQUAL "desmume/types.h")
    string(REPLACE "# define HAVE_JIT" "// HAVE_JIT left out by ds.cmake" text "${text}")
    if(text MATCHES "define HAVE_JIT")
      message(FATAL_ERROR "in_xsf's types.h changed; update ds.cmake")
    endif()
  elseif(f STREQUAL "desmume/SPU.cpp")
    set(hooked 0)
    foreach(fn "KeyOn(int channel)" "WriteByte(u32 addr, u8 val)" "WriteWord(u32 addr, u16 val)" "WriteLong(u32 addr, u32 val)")
      string(REPLACE "(" "\\(" pattern "${fn}")
      string(REPLACE ")" "\\)" pattern "${pattern}")
      if(fn MATCHES "^KeyOn")
        set(call "if(conv_ds_keyon_hook) conv_ds_keyon_hook(channel);")
      else()
        set(call "if(conv_ds_store_hook) conv_ds_store_hook(addr);")
      endif()
      string(REGEX REPLACE "(void SPU_struct::${pattern}[\r\n]+{)" "\\1 ${call}" text "${text}")
      if(text MATCHES "${pattern}[\r\n]+{ if\\(conv_ds")
        math(EXPR hooked "${hooked} + 1")
      endif()
    endforeach()
    string(REPLACE "void SPU_Emulate_core()" "static void conv_SPU_Emulate_core()" text "${text}")
    if(NOT hooked EQUAL 4 OR NOT text MATCHES "static void conv_SPU_Emulate_core\\(\\)")
      message(FATAL_ERROR "in_xsf's SPU.cpp changed; update the hooks in ds.cmake")
    endif()
    set(text "#include \"ds_spu_hook.h\"\n${text}
void (*conv_ds_keyon_hook)(int) = nullptr;
void (*conv_ds_store_hook)(unsigned) = nullptr;
void (*conv_ds_core_hook)(int) = nullptr;
void SPU_Emulate_core()
{
	conv_SPU_Emulate_core();
	if(conv_ds_core_hook) conv_ds_core_hook(spu_core_samples);
}
")
  endif()
  file(WRITE "${ds_gen}/${f}.tmp" "${text}")
  configure_file("${ds_gen}/${f}.tmp" "${ds_gen}/${f}" COPYONLY)
endforeach()

set(ds_sources
  desmume/addons/slot1_retail.cpp desmume/arm_instructions.cpp desmume/armcpu.cpp desmume/bios.cpp
  desmume/cp15.cpp desmume/emufile.cpp desmume/FIFO.cpp desmume/firmware.cpp desmume/mc.cpp
  desmume/metaspu/metaspu.cpp desmume/MMU.cpp desmume/NDSSystem.cpp desmume/readwrite.cpp
  desmume/slot1.cpp desmume/SPU.cpp desmume/thumb_instructions.cpp desmume/version.cpp
  spu/adpcmdecoder.cpp spu/interpolator.cpp spu/samplecache.cpp spu/sampledata.cpp)
list(TRANSFORM ds_sources PREPEND "${ds_gen}/")
add_library(desmume-2sf STATIC ${ds_sources})
target_include_directories(desmume-2sf PUBLIC ${ds_gen} ${ds_gen}/desmume ${xsf}/in_xsf_framework
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${root}/include/zlib)
if(NOT WIN32)
  # The core includes <windows.h> everywhere; this stub has what it needs.
  target_include_directories(desmume-2sf BEFORE PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/ds_compat)
endif()
target_compile_features(desmume-2sf PUBLIC cxx_std_17)
if(MSVC)
  set_property(TARGET desmume-2sf PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  target_compile_options(desmume-2sf PRIVATE /w /utf-8 /bigobj)
  target_compile_definitions(desmume-2sf PUBLIC _WINDOWS NOMINMAX PRIVATE _SBCS _CRT_SECURE_NO_WARNINGS HAVE_LIBZ)
else()
  target_compile_options(desmume-2sf PRIVATE -w)
  target_compile_definitions(desmume-2sf PRIVATE HAVE_LIBZ)
endif()
target_link_libraries(desmume-2sf PRIVATE zlibstatic)
target_link_libraries(openmpt-conv PRIVATE desmume-2sf)

# NCSF: in_xsf's SSEQ player (an SDAT sequencer modelled on FeOS Sound
# System with the DS channel registers), built from a copy with these changes:
# - Channel.cpp: std::min of size_t and uint32_t gets the type (64-bit builds);
# - common.h: reads past the end of the SDAT throw instead of overrunning;
#   the LFO sine's quarter period is 32 steps, not 33;
# - SDAT.cpp: a missing bank or wave archive, or a file ID outside the FAT,
#   throws (before, the entry was made up and the read crashed); a wave
#   archive's file ID is its low 24 bits (NitroSDK's SNDArcWaveArcInfo keeps
#   flags in the top byte, such as single-wave loading);
# - Track.cpp: a note whose instrument or sample is missing is not played.
set(sseq "${xsf}/in_ncsf/SSEQPlayer")
function(sseq_replace from to)
  string(FIND "${text}" "${from}" at)
  if(at EQUAL -1)
    message(FATAL_ERROR "in_xsf's SSEQPlayer/${f} changed; update ds.cmake")
  endif()
  string(REPLACE "${from}" "${to}" out "${text}")
  set(text "${out}" PARENT_SCOPE)
endfunction()
file(GLOB sseq_files RELATIVE "${sseq}" CONFIGURE_DEPENDS "${sseq}/*.cpp" "${sseq}/*.h")
set(sseq_sources)
foreach(f IN LISTS sseq_files)
  file(READ "${sseq}/${f}" text)
  if(f STREQUAL "Channel.cpp")
    sseq_replace("std::min(samplesLeft, this->reg.length)" "std::min<std::size_t>(samplesLeft, this->reg.length)")
  elseif(f STREQUAL "common.h")
    sseq_replace("#include <vector>" "#include <stdexcept>\n#include <vector>")
    sseq_replace("std::uint32_t pos;" "std::uint32_t pos;

	void ConvCheck(std::size_t at, std::size_t n) const // added by ds.cmake
	{
		if (at > this->data->size() || n > this->data->size() - at)
			throw std::range_error(\"the data ends early\");
	}")
    sseq_replace("finalVal |= (*this->data)[this->pos++] << (i * 8);" "{ this->ConvCheck(this->pos, 1); finalVal |= (*this->data)[this->pos++] << (i * 8); }")
    sseq_replace("std::copy_n(&(*this->data)[this->pos], N," "this->ConvCheck(this->pos, N); std::copy_n(&(*this->data)[this->pos], N,")
    sseq_replace("std::copy_n(&(*this->data)[this->pos], arr.size()," "this->ConvCheck(this->pos, arr.size()); std::copy_n(&(*this->data)[this->pos], arr.size(),")
    # The LFO's argument runs 0-127, a quarter period is 32 steps (NitroSDK's
    # SND_SinIdx); with 33 the table was read one past its end.
    sseq_replace("static const int lut_size = sizeof(lut) / sizeof(std::int8_t);" "static const int lut_size = sizeof(lut) / sizeof(std::int8_t) - 1;")
  elseif(f STREQUAL "SDAT.cpp")
    sseq_replace("fileID = infoSection.BANKrecord.entries[bank].fileID;" "if (!infoSection.BANKrecord.entries.count(bank)) throw std::range_error(\"SBNK of \" + std::to_string(bank) + \" is not found\"); fileID = infoSection.BANKrecord.entries[bank].fileID;")
    sseq_replace("fileID = infoSection.WAVEARCrecord.entries[waveArc].fileID;" "if (!infoSection.WAVEARCrecord.entries.count(waveArc)) throw std::range_error(\"SWAR of \" + std::to_string(waveArc) + \" is not found\"); fileID = infoSection.WAVEARCrecord.entries[waveArc].fileID & 0xFFFFFF;")
    sseq_replace("file.pos = fatSection.records[fileID].offset;" "if (fileID >= fatSection.records.size()) throw std::range_error(\"file \" + std::to_string(fileID) + \" is not in the FAT\"); file.pos = fatSection.records[fileID].offset;")
  elseif(f STREQUAL "Track.cpp")
    sseq_replace("auto &entry = sbnk->entries[this->patch];" "auto &entry = sbnk->entries[this->patch]; if (entry.record && entry.instruments.empty()) return -1;")
    sseq_replace("nCh = this->ply->ChannelAlloc(ChannelAllocateType::PCM, this->prio);" "if (!noteDef || noteDef->swar >= 4 || !sbnk->waveArc[noteDef->swar] || !sbnk->waveArc[noteDef->swar]->swavs.count(noteDef->swav)) return -1; nCh = this->ply->ChannelAlloc(ChannelAllocateType::PCM, this->prio);")
  endif()
  file(WRITE "${ds_gen}/SSEQPlayer/${f}.tmp" "${text}")
  configure_file("${ds_gen}/SSEQPlayer/${f}.tmp" "${ds_gen}/SSEQPlayer/${f}" COPYONLY)
  if(f MATCHES "\\.cpp$")
    list(APPEND sseq_sources "${ds_gen}/SSEQPlayer/${f}")
  endif()
endforeach()
add_library(sseqplayer STATIC ${sseq_sources})
target_include_directories(sseqplayer PUBLIC ${ds_gen} ${xsf}/in_xsf_framework)
if(NOT WIN32)
  target_include_directories(sseqplayer BEFORE PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/ds_compat)
endif()
target_compile_features(sseqplayer PUBLIC cxx_std_17)
if(MSVC)
  set_property(TARGET sseqplayer PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  target_compile_options(sseqplayer PRIVATE /w /utf-8)
  target_compile_definitions(sseqplayer PUBLIC NOMINMAX PRIVATE _SBCS _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(sseqplayer PRIVATE -w)
endif()
target_link_libraries(openmpt-conv PRIVATE sseqplayer)
