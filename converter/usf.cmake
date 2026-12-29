# USF: lazyusf2 (kode54's Mupen64Plus-based USF core, GPL-2.0-or-later) plays
# the ROM pieces and save state, with the RSP's audio lists run high level.
# Built as its Makefile lists the sources, with the cached interpreter
# (empty_dynarec.c, no DYNAREC), so every host builds the same core.
set(lazyusf "${CMAKE_CURRENT_SOURCE_DIR}/lazyusf2")
if(NOT EXISTS "${lazyusf}/usf/usf.c")
  message(FATAL_ERROR "Run git submodule update --init converter/lazyusf2")
endif()
set(lazyusf_sources
  ai/ai_controller.c api/callbacks.c debugger/dbg_decoder.c main/main.c main/rom.c main/savestates.c
  main/util.c memory/memory.c pi/cart_rom.c pi/pi_controller.c r4300/cached_interp.c r4300/cp0.c
  r4300/cp1.c r4300/exception.c r4300/instr_counters.c r4300/interupt.c r4300/mi_controller.c
  r4300/pure_interp.c r4300/r4300.c r4300/r4300_core.c r4300/recomp.c r4300/reset.c r4300/tlb.c
  r4300/empty_dynarec.c rdp/rdp_core.c ri/rdram.c ri/rdram_detection_hack.c ri/ri_controller.c
  rsp/rsp_core.c rsp_hle/alist.c rsp_hle/alist_audio.c rsp_hle/alist_naudio.c rsp_hle/alist_nead.c
  rsp_hle/audio.c rsp_hle/cicx105.c rsp_hle/hle.c rsp_hle/hvqm.c rsp_hle/jpeg.c rsp_hle/memory.c
  rsp_hle/mp3.c rsp_hle/musyx.c rsp_hle/plugin.c rsp_hle/re2.c rsp_lle/rsp.c si/cic.c
  si/game_controller.c si/n64_cic_nus_6105.c si/pif.c si/si_controller.c usf/usf.c usf/barray.c
  usf/resampler.c vi/vi_controller.c)
list(TRANSFORM lazyusf_sources PREPEND "${lazyusf}/")
add_library(lazyusf2 STATIC ${lazyusf_sources})
target_include_directories(lazyusf2 PUBLIC ${lazyusf} PRIVATE ${root}/include/zlib)
target_link_libraries(lazyusf2 PRIVATE zlibstatic)
if(MSVC)
  set_property(TARGET lazyusf2 PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  target_include_directories(lazyusf2 PRIVATE ${lazyusf}/rsp_hle/msvc-compat)
  target_compile_options(lazyusf2 PRIVATE /w)
  target_compile_definitions(lazyusf2 PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(lazyusf2 PRIVATE -w)
endif()
# SSE2 vector code for the low-level RSP (a macOS universal build also targets arm64).
if(NOT APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|i.86|x86)$")
  set_source_files_properties(${lazyusf}/rsp_lle/rsp.c PROPERTIES COMPILE_DEFINITIONS ARCH_MIN_SSE2)
endif()
if(NOT MSVC)
  target_link_libraries(lazyusf2 PRIVATE m)
endif()
target_link_libraries(openmpt-conv PRIVATE lazyusf2)
