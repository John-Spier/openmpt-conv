cmake_minimum_required(VERSION 3.20)
project(openmpt-conv LANGUAGES C CXX)

set(root "${CMAKE_CURRENT_SOURCE_DIR}/..")
file(GLOB engine CONFIGURE_DEPENDS
  ${root}/common/*.cpp ${root}/soundlib/*.cpp ${root}/sounddsp/*.cpp
  ${root}/soundlib/plugins/*.cpp ${root}/soundlib/plugins/dmo/*.cpp
  ${root}/src/openmpt/soundfile_write/*.cpp ${root}/unarchiver/*.cpp)
add_executable(openmpt-conv main.cpp opl.cpp capture.cpp chips.cpp midi_out.cpp furnace_in.cpp tracker_out.cpp vgm_in.cpp vgm_pcm.cpp spc_in.cpp sid_in.cpp gym_in.cpp sap_in.cpp psf_in.cpp ssf_in.cpp ds_in.cpp ncsf_in.cpp gsf_in.cpp usf_in.cpp seq_model.cpp seq_out.cpp spu_seq.cpp sdat_out.cpp saturn_out.cpp mp2k_out.cpp manatee_out.cpp amk_out.cpp n64_out.cpp nugget_psm.cpp nugget_spd.cpp voice_log.cpp music_in.cpp ${root}/mptrack/ModConvert.cpp ${root}/tracklib/SampleEdit.cpp ${engine}
  ${root}/include/r8brain/r8bbase.cpp
  ${root}/include/miniz/miniz.c ${root}/include/minimp3/minimp3.c
  ${root}/include/stb_vorbis/stb_vorbis.c)
target_compile_features(openmpt-conv PRIVATE cxx_std_20)
target_include_directories(openmpt-conv PRIVATE ${root} ${root}/src ${root}/common ${root}/include)
target_compile_definitions(openmpt-conv PRIVATE LIBOPENMPT_BUILD MPT_BUILD_CONVERTER
  MPT_BUILD_HACK_ARCHIVE_SUPPORT MPT_ENABLE_FILEIO MPT_WITH_MINIZ MPT_WITH_MINIMP3
  MPT_WITH_STBVORBIS STB_VORBIS_NO_PULLDATA_API STB_VORBIS_NO_STDIO)
target_precompile_headers(openmpt-conv PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${root}/common/stdafx.h>")
# chips.cpp and furnace_in.cpp include only Furnace headers, so keep OpenMPT's headers out of it.
set_source_files_properties(chips.cpp furnace_in.cpp vgm_in.cpp vgm_pcm.cpp spc_in.cpp sid_in.cpp gym_in.cpp sap_in.cpp psf_in.cpp ssf_in.cpp ds_in.cpp ncsf_in.cpp gsf_in.cpp usf_in.cpp seq_model.cpp seq_out.cpp spu_seq.cpp sdat_out.cpp saturn_out.cpp mp2k_out.cpp manatee_out.cpp amk_out.cpp n64_out.cpp nugget_psm.cpp nugget_spd.cpp voice_log.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
if(MSVC)
  set_property(TARGET openmpt-conv PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  target_compile_options(openmpt-conv PRIVATE /utf-8 /bigobj)
  # _SBCS stops the Visual Studio generator defining _MBCS, which in_xsf's headers reject.
  target_compile_definitions(openmpt-conv PRIVATE NOMINMAX _SBCS _CRT_SECURE_NO_WARNINGS)
  target_link_libraries(openmpt-conv PRIVATE winmm rpcrt4)
  # A map file turns the offset a crash prints into a function.
  target_link_options(openmpt-conv PRIVATE /MAP)
endif()
include(psx.cmake)
include(dls.cmake)

# Furnace's vendored libraries must share the static MSVC runtime.
set(CMAKE_POLICY_DEFAULT_CMP0091 NEW)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
if(NOT DEFINED CMAKE_POLICY_VERSION_MINIMUM)
  set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
endif()
include(furnace.cmake)
target_link_libraries(openmpt-conv PRIVATE furnace-engine)
include(nsf2vgm.cmake)
include(gme.cmake)
include(sidplayfp.cmake)
include(psfspu.cmake)
include(ht.cmake)
include(ds.cmake)
include(gsf.cmake)
include(usf.cmake)
include(n64.cmake)
include(vgmtrans.cmake)
