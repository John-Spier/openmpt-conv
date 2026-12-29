# PSF SPU Player (GPL-2.0-or-later; John-Spier/PSF-SPU-Player) plays PSF1 and
# PSF2 files with the Audacious PSF plugin (Audio Overload's HLE BIOS and IOP,
# BSD) and the PeOPS SPU/SPU2 plugins (GPL). No console BIOS is needed. Its
# provider reports every SPU register write and voice snapshots, which
# psf_in.cpp turns into a Timeline. The checkout remains unchanged.
set(pspu "${CMAKE_CURRENT_SOURCE_DIR}/PSF-SPU-Player/source")
if(NOT EXISTS "${pspu}/src/providers/psf2_provider_audacious.cc")
  message(FATAL_ERROR "Run git submodule update --init converter/PSF-SPU-Player")
endif()
set(ao "${pspu}/third_party/psf2_core/upstream/audacious-plugins-master/src/psf")

add_library(psf-spu STATIC
  ${pspu}/src/providers/psf2_provider_audacious.cc ${pspu}/src/providers/psf1_track_scan.cc
  ${pspu}/src/providers/ps_stream_decoder.cc ${pspu}/src/spu2log_audacious_hooks.c
  ${ao}/corlett.cc ${ao}/eng_psf.cc ${ao}/eng_psf2.cc ${ao}/psx.cc ${ao}/psx_hw.cc
  ${ao}/peops/spu.cc ${ao}/peops2/dma.cc ${ao}/peops2/registers.cc ${ao}/peops2/spu.cc)
target_include_directories(psf-spu PUBLIC ${pspu}/include
  PRIVATE ${ao} ${pspu}/third_party/audacious_compat/include ${root}/include/zlib)
target_compile_definitions(psf-spu PRIVATE PSF2LOG_IMPORTED_PROVIDER_LICENSE="GPL-2.0-or-later")
if(CMAKE_CXX_BYTE_ORDER STREQUAL "BIG_ENDIAN")
  target_compile_definitions(psf-spu PRIVATE LSB_FIRST=0)
else()
  target_compile_definitions(psf-spu PRIVATE LSB_FIRST=1)
endif()
target_compile_features(psf-spu PRIVATE cxx_std_17)
if(MSVC)
  set_property(TARGET psf-spu PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  target_compile_options(psf-spu PRIVATE /w /utf-8)
  target_compile_definitions(psf-spu PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_DEPRECATE NOMINMAX)
else()
  target_compile_options(psf-spu PRIVATE -w)
endif()
if(NOT WIN32)
  # PSF SPU Player is built for Windows; its PS1 trace log (peops/registers.cc)
  # needs MAX_PATH and <cstdarg> elsewhere.
  target_compile_definitions(psf-spu PRIVATE MAX_PATH=4096)
  target_compile_options(psf-spu PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include cstdarg>")
endif()
target_link_libraries(psf-spu PRIVATE zlibstatic)
target_link_libraries(openmpt-conv PRIVATE psf-spu)

# PSF SPU Player's SPU dump converter (src/spudump_convert.c, unchanged) for
# PSF input with .spd output: spd_psf.c includes it and calls its single-song
# path. Its command line code uses Windows; elsewhere spd_compat stands in.
add_library(psf-spd STATIC spd_psf.c ${pspu}/src/psf_file.c)
target_include_directories(psf-spd PRIVATE ${pspu}/include)
if(WIN32)
  target_link_libraries(psf-spd PRIVATE shell32)
else()
  target_include_directories(psf-spd BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/spd_compat)
endif()
if(MSVC)
  set_property(TARGET psf-spd PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  target_compile_options(psf-spd PRIVATE /w /utf-8)
  target_compile_definitions(psf-spd PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_DEPRECATE)
else()
  target_compile_options(psf-spd PRIVATE -w)
endif()
target_link_libraries(psf-spd PRIVATE psf-spu)
target_link_libraries(openmpt-conv PRIVATE psf-spd)