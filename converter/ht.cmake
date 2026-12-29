# Highly Theoretical (kode54; GPL-3.0) plays SSF (Saturn: Musashi 68000 and
# the SCSP) and DSF (Dreamcast: ARM7 and the AICA); both chips are its "yam"
# emulation. psflib (kode54; MIT-style) loads the PSF containers and their
# _lib files. ssf_in.cpp records key-ons through a hook added to a copy of
# yam.c, which also gets functions that read the slot state and decode a slot's
# sample from sound RAM the way yam.c plays it. The checkouts remain unchanged.
set(ht "${CMAKE_CURRENT_SOURCE_DIR}/Highly_Theoretical/Core")
set(psflib "${CMAKE_CURRENT_SOURCE_DIR}/psflib")
if(NOT EXISTS "${ht}/yam.c" OR NOT EXISTS "${psflib}/psflib.c")
  message(FATAL_ERROR "Run git submodule update --init converter/Highly_Theoretical converter/psflib")
endif()
set(ht_gen "${CMAKE_CURRENT_BINARY_DIR}/ht")

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ht}/yam.c" "${CMAKE_CURRENT_SOURCE_DIR}/ht_yam_hook.c")
file(READ "${ht}/yam.c" yam)
string(REPLACE "keyon(state->chan + ch);" "conv_yam_keyon(state, ch);" yam "${yam}")
string(REGEX MATCHALL "conv_yam_keyon\\(state, ch\\)" calls "${yam}")
list(LENGTH calls count)
if(NOT count EQUAL 2)
  message(FATAL_ERROR "Highly_Theoretical's yam.c changed; update the key-on hook in ht.cmake")
endif()
# Register stores give the driver's tick rate.
string(REGEX REPLACE "(void EMU_CALL yam_(scsp|aica)_store_reg\\(void \\*state, uint32 a, uint32 d, uint32 mask, uint8 \\*breakcpu\\) {)" "\\1 conv_yam_store(state, a);" yam "${yam}")
string(REGEX MATCHALL "conv_yam_store\\(state, a\\)" calls "${yam}")
list(LENGTH calls count)
if(NOT count EQUAL 2)
  message(FATAL_ERROR "Highly_Theoretical's yam.c changed; update the store hook in ht.cmake")
endif()
# Muted slots (debugging) leave the dry mix.
string(REPLACE "if(!chan->disdl) { directout = NULL; }" "if(!chan->disdl || conv_yam_muted(state, chan)) { directout = NULL; }" yam "${yam}")
if(NOT yam MATCHES "conv_yam_muted")
  message(FATAL_ERROR "Highly_Theoretical's yam.c changed; update the mute hook in ht.cmake")
endif()
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/ht_yam_hook.c" hook)
set(yam "struct YAM_STATE;\nstatic void conv_yam_keyon(struct YAM_STATE *state, int ch);\nstatic void conv_yam_store(void *state, unsigned int a);\nstruct YAM_CHAN;\nstatic int conv_yam_muted(struct YAM_STATE *state, struct YAM_CHAN *chan);\n${yam}\n${hook}")
file(WRITE "${ht_gen}/yam.c.tmp" "${yam}")
configure_file("${ht_gen}/yam.c.tmp" "${ht_gen}/yam.c" COPYONLY)

add_library(highly-theoretical STATIC
  ${ht}/sega.c ${ht}/dcsound.c ${ht}/satsound.c ${ht}/arm.c ${ht_gen}/yam.c
  ${ht}/m68k/m68kops.c ${ht}/m68k/m68kcpu.c
  ${psflib}/psflib.c ${psflib}/psf2fs.c)
target_include_directories(highly-theoretical PUBLIC ${ht} ${psflib} PRIVATE ${ht}/m68k ${root}/include/zlib ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(highly-theoretical PRIVATE EMU_COMPILE HAVE_STDINT_H USE_M68K)
if(CMAKE_C_BYTE_ORDER STREQUAL "BIG_ENDIAN")
  target_compile_definitions(highly-theoretical PRIVATE EMU_BIG_ENDIAN)
else()
  target_compile_definitions(highly-theoretical PRIVATE EMU_LITTLE_ENDIAN LSB_FIRST)
endif()
if(MSVC)
  set_property(TARGET highly-theoretical PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  target_compile_options(highly-theoretical PRIVATE /w /utf-8)
  target_compile_definitions(highly-theoretical PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_DEPRECATE)
else()
  target_compile_options(highly-theoretical PRIVATE -w)
endif()
target_link_libraries(highly-theoretical PRIVATE zlibstatic)
target_link_libraries(openmpt-conv PRIVATE highly-theoretical)
