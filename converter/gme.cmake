# game-music-emu (LGPL-2.1) plays SPC files with blargg's SPC-700 and S-DSP
# emulation and SAP files with its 6502 and POKEY emulation. spc_in.cpp records
# the DSP register writes through gme's SPC_DSP_WRITE_HOOK, which
# spc_cpu_hook.cpp points at the converter. sap_in.cpp records POKEY writes
# through GME_APU_HOOK in a copy of Sap_Emu.cpp that also reports the length of
# each emulated frame. The checkout remains unchanged.
set(gme "${CMAKE_CURRENT_SOURCE_DIR}/game-music-emu/gme")
if(NOT EXISTS "${gme}/Snes_Spc.cpp")
  message(FATAL_ERROR "Run git submodule update --init converter/game-music-emu")
endif()
set(gme_gen "${CMAKE_CURRENT_BINARY_DIR}/gme")

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${gme}/Sap_Emu.cpp")
file(READ "${gme}/Sap_Emu.cpp" sap)
string(REPLACE "duration = time();" "duration = time();\n\t::conv::sap::EndFrame( duration );" sap "${sap}")
if(NOT sap MATCHES "conv::sap::EndFrame")
  message(FATAL_ERROR "game-music-emu's Sap_Emu.cpp changed; update the frame hook in gme.cmake")
endif()
set(sap "namespace conv { namespace sap { void Write( long time, int addr, int data ); void EndFrame( long duration ); } }
#define GME_APU_HOOK( emu, addr, data ) ::conv::sap::Write( (emu)->time(), addr, data )
${sap}")
file(WRITE "${gme_gen}/Sap_Emu.cpp.tmp" "${sap}")
configure_file("${gme_gen}/Sap_Emu.cpp.tmp" "${gme_gen}/Sap_Emu.cpp" COPYONLY)

add_library(gme-spc STATIC
  ${gme}/Snes_Spc.cpp ${gme}/Spc_Dsp.cpp ${CMAKE_CURRENT_SOURCE_DIR}/spc_cpu_hook.cpp
  ${gme_gen}/Sap_Emu.cpp ${gme}/Sap_Apu.cpp ${gme}/Sap_Cpu.cpp ${gme}/Classic_Emu.cpp ${gme}/Music_Emu.cpp
  ${gme}/Gme_File.cpp ${gme}/Data_Reader.cpp ${gme}/M3u_Playlist.cpp ${gme}/Multi_Buffer.cpp ${gme}/Blip_Buffer.cpp)
target_include_directories(gme-spc PUBLIC ${gme})
if(CMAKE_CXX_BYTE_ORDER STREQUAL "BIG_ENDIAN")
  target_compile_definitions(gme-spc PUBLIC BLARGG_BIG_ENDIAN=1)
else()
  target_compile_definitions(gme-spc PUBLIC BLARGG_LITTLE_ENDIAN=1)
endif()
target_compile_features(gme-spc PRIVATE cxx_std_11)
if(MSVC)
  set_property(TARGET gme-spc PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  target_compile_options(gme-spc PRIVATE /w)
  target_compile_definitions(gme-spc PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(gme-spc PRIVATE -w)
endif()
target_link_libraries(openmpt-conv PRIVATE gme-spc)
