# nsf2vgm (NEZplug++ based) records NSF, NSFE, GBS, HES, KSS, NSD, SGC and
# ZXAY music as VGM. Build its conversion code as a library; the converter
# then reads the VGM it writes. The checkout remains unchanged.
set(nsf "${CMAKE_CURRENT_SOURCE_DIR}/nsf2vgm/v1.0")
if(NOT EXISTS "${nsf}/src/converter.c")
  message(FATAL_ERROR "Run git submodule update --init converter/nsf2vgm")
endif()

set(nsf_sources
  src/converter.c vgmwrite.c
  src/format/nezplug.c src/format/audiosys.c src/format/songinfo.c src/format/nsf6502.c
  src/format/handler.c src/format/m_nsf.c src/format/m_gbr.c src/format/m_hes.c
  src/format/m_kss.c src/format/m_nsd.c src/format/m_sgc.c src/format/m_zxay.c
  src/cpu/kmz80/kmevent.c src/cpu/kmz80/kmz80.c src/cpu/kmz80/kmz80c.c src/cpu/kmz80/kmz80t.c
  src/device/nes/s_apu.c src/device/nes/s_fds.c src/device/nes/s_fds1.c src/device/nes/s_fds2.c
  src/device/nes/s_fds3.c src/device/nes/s_fme7.c src/device/nes/s_mmc5.c src/device/nes/s_n106.c
  src/device/nes/s_vrc6.c src/device/nes/s_vrc7.c src/device/nes/logtable.c
  src/device/s_psg.c src/device/s_dmg.c src/device/s_hes.c src/device/s_hesad.c src/device/s_scc.c
  src/device/s_sng.c src/device/s_logtbl.c
  src/device/opl/s_opl.c src/device/opl/s_opltbl.c src/device/opl/s_deltat.c
  src/zlib/nez.c src/zlib/memzip.c)
list(TRANSFORM nsf_sources PREPEND "${nsf}/")

# The DMG CPU core assigns through cast expressions, which are not lvalues in
# standard C. Compile a corrected copy, as nsf2vgm's Makefile does.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${nsf}/src/cpu/kmz80/kmdmg.c")
file(READ "${nsf}/src/cpu/kmz80/kmdmg.c" kmdmg)
foreach(field OPT OPTCB OPTED CYT)
  string(TOLOWER "${field}" lower)
  string(REPLACE "${field} =" "context->${lower} =" kmdmg "${kmdmg}")
endforeach()
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/nsf2vgm/kmdmg.c" CONTENT "${kmdmg}" @ONLY)
list(APPEND nsf_sources "${CMAKE_CURRENT_BINARY_DIR}/nsf2vgm/kmdmg.c")

add_library(nsf2vgm STATIC ${nsf_sources})
target_include_directories(nsf2vgm PRIVATE ${nsf} ${nsf}/src ${nsf}/src/format ${nsf}/src/device ${nsf}/src/cpu
  ${nsf}/src/cpu/kmz80 ${nsf}/src/common ${nsf}/src/zlib)
target_include_directories(nsf2vgm INTERFACE ${nsf}/src)
if(MSVC)
  set_property(TARGET nsf2vgm PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  target_compile_options(nsf2vgm PRIVATE /w /utf-8)
  target_compile_definitions(nsf2vgm PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_DEPRECATE)
else()
  target_compile_options(nsf2vgm PRIVATE -w -fcommon)
endif()
# zlib comes from Furnace's build so that only one copy is linked.
target_link_libraries(nsf2vgm PRIVATE zlibstatic)
target_link_libraries(openmpt-conv PRIVATE nsf2vgm)
