# libsidplayfp (GPL-2.0-or-later) plays PSID and RSID tunes on its C64
# emulation with the bundled SIDLite engine. sid_in.cpp records every SID
# register write through a hook added to a copy of sidemu.cpp. The checkout
# remains unchanged. psiddrv.bin and sidplayer1/2.bin are generated from 6502
# sources with xa65; converter/sidplayfp holds the copies from the v3.3.0
# release tarball.
set(lsp "${CMAKE_CURRENT_SOURCE_DIR}/libsidplayfp/src")
if(NOT EXISTS "${lsp}/player.cpp")
  message(FATAL_ERROR "Run git submodule update --init converter/libsidplayfp")
endif()
set(lsp_gen "${CMAKE_CURRENT_BINARY_DIR}/sidplayfp")

set(lsp_sources
  EventScheduler.cpp player.cpp psiddrv.cpp reloc65.cpp simpleMixer.cpp
  c64/CIA/interrupt.cpp c64/CIA/mos652x.cpp c64/CIA/SerialPort.cpp c64/CIA/timer.cpp c64/CIA/tod.cpp
  c64/CPU/mos6510.cpp c64/CPU/mos6510debug.cpp c64/VIC_II/mos656x.cpp c64/c64.cpp c64/mmu.cpp
  sidplayfp/sidbuilder.cpp sidplayfp/SidConfig.cpp sidplayfp/SidInfo.cpp sidplayfp/sidplayfp.cpp
  sidplayfp/SidTune.cpp sidplayfp/SidTuneInfo.cpp
  sidtune/MUS.cpp sidtune/p00.cpp sidtune/prg.cpp sidtune/PSID.cpp sidtune/SidTuneBase.cpp sidtune/SidTuneTools.cpp
  builders/sidlite-builder/sidlite-builder.cpp builders/sidlite-builder/sidlite-emu.cpp
  builders/sidlite-builder/sidlite/ADSR.cpp builders/sidlite-builder/sidlite/Filter.cpp
  builders/sidlite-builder/sidlite/SID.cpp builders/sidlite-builder/sidlite/WavGen.cpp
  libs/emu8950/emu8950.c libs/emu8950/emuadpcm.c)
list(TRANSFORM lsp_sources PREPEND "${lsp}/")

# sidemu::writeReg reports each write with the CPU cycle it happens on.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${lsp}/sidemu.cpp")
file(READ "${lsp}/sidemu.cpp" sidemu)
string(REGEX REPLACE "(void sidemu::writeReg\\(uint_least8_t addr, uint8_t data\\)[\r\n]+{)"
  "\\1\n    ::conv::sid::Write(this, eventScheduler ? static_cast<long long>(eventScheduler->getTime(EVENT_CLOCK_PHI1)) : 0, addr, data);"
  sidemu "${sidemu}")
string(REPLACE "#include \"sidemu.h\""
  "#include \"sidemu.h\"\nnamespace conv { namespace sid { void Write(const void *emu, long long cycles, int addr, int data); } }"
  sidemu "${sidemu}")
if(NOT sidemu MATCHES "conv::sid::Write\\(this")
  message(FATAL_ERROR "libsidplayfp's sidemu.cpp changed; update the write hook in sidplayfp.cmake")
endif()
file(WRITE "${lsp_gen}/sidemu.cpp.tmp" "${sidemu}")
configure_file("${lsp_gen}/sidemu.cpp.tmp" "${lsp_gen}/sidemu.cpp" COPYONLY)
list(APPEND lsp_sources "${lsp_gen}/sidemu.cpp")

set(LIB_MAJOR 3)
set(LIB_MINOR 3)
set(LIB_LEVEL 0)
configure_file("${lsp}/sidplayfp/sidversion.h.in" "${lsp_gen}/sidplayfp/sidversion.h" @ONLY)
if(MSVC)
  set(HAVE_BUILTIN_EXPECT 0)
else()
  set(HAVE_BUILTIN_EXPECT 1)
endif()
configure_file("${lsp}/builders/sidlite-builder/sidlite/sl_defs.h.in" "${lsp_gen}/sl_defs.h" @ONLY)

add_library(sidplayfp STATIC ${lsp_sources})
target_include_directories(sidplayfp PRIVATE ${lsp} ${lsp}/sidplayfp ${lsp}/builders/sidlite-builder
  ${lsp}/builders/sidlite-builder/sidlite ${lsp_gen} ${CMAKE_CURRENT_SOURCE_DIR}/sidplayfp)
target_include_directories(sidplayfp PUBLIC ${lsp} ${lsp}/builders/sidlite-builder ${lsp_gen})
target_compile_features(sidplayfp PRIVATE cxx_std_17)
target_compile_definitions(sidplayfp PRIVATE HAVE_CXX11=1 HAVE_CXX14=1 HAVE_CXX17=1
  PACKAGE_NAME="libsidplayfp" PACKAGE_VERSION="3.3.0" VERSION="3.3.0" PACKAGE_URL="https://github.com/libsidplayfp/libsidplayfp")
if(MSVC)
  set_property(TARGET sidplayfp PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  target_compile_options(sidplayfp PRIVATE /w /utf-8)
  target_compile_definitions(sidplayfp PRIVATE _CRT_SECURE_NO_WARNINGS _USE_MATH_DEFINES)
else()
  target_compile_options(sidplayfp PRIVATE -w)
endif()
target_link_libraries(openmpt-conv PRIVATE sidplayfp)
