# OpenMPT compiles its DLS and SoundFont reader only for the tracker. Build a
# copy without the tracker guard for MIDI instrument banks. The class is
# renamed so it cannot clash with the stub Load_mid.cpp uses in this build.
set(dls_dir "${CMAKE_CURRENT_BINARY_DIR}/dls")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${root}/soundlib/Dlsbank.h" "${root}/soundlib/Dlsbank.cpp")
foreach(file Dlsbank.h Dlsbank.cpp)
  file(READ "${root}/soundlib/${file}" text)
  string(REPLACE "#ifdef MODPLUG_TRACKER" "#if 1" text "${text}")
  string(REPLACE "#include \"../mptrack/Mptrack.h\"" "" text "${text}")
  string(REPLACE "CDLSBank" "ConvDLSBank" text "${text}")
  # Bank comparison uses a tracker-only path helper and is not needed here.
  string(REGEX REPLACE "bool operator==\\(const ConvDLSBank[^\n]*\n" "" text "${text}")
  # Tracker builds get these declarations from the precompiled header.
  string(REPLACE "#include \"Snd_defs.h\"" "#include \"soundlib/Snd_defs.h\"\n#include \"common/FileReaderFwd.h\"" text "${text}")
  string(REPLACE "#if 1\n\nclass CSoundFile;" "#if 1\n\nextern const char *szMidiPercussionNames[61];\nclass CSoundFile;" text "${text}")
  file(CONFIGURE OUTPUT "${dls_dir}/${file}" CONTENT "${text}" @ONLY)
endforeach()
target_sources(openmpt-conv PRIVATE "${dls_dir}/Dlsbank.cpp")
set_source_files_properties("${dls_dir}/Dlsbank.cpp" PROPERTIES INCLUDE_DIRECTORIES "${root}/soundlib")
target_include_directories(openmpt-conv PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
