cmake_minimum_required(VERSION 3.20)
project(TheCrewOnlineRadio C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")   # no VC++ runtime DLL needed

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "The Crew is 64-bit: configure with -A x64")
endif()

add_library(minhook STATIC
  third_party/minhook/src/buffer.c
  third_party/minhook/src/hook.c
  third_party/minhook/src/trampoline.c
  third_party/minhook/src/hde/hde64.c)
target_include_directories(minhook PUBLIC third_party/minhook/include)

# Decoders (dr_mp3, dr_flac, dr_wav, stb_vorbis), as in GTA6 Custom Radio.
add_library(decoders STATIC src/decoders_impl.c src/vorbis_impl.c)

# The plugin. The radio engine (radio_engine, tags, youtube = ffmpeg download) comes from GTA6 Custom Radio.
add_library(TheCrewOnlineRadio MODULE src/main.cpp src/radio_engine.cpp src/tags.cpp src/youtube.cpp src/wheel_feed.cpp)
target_link_libraries(TheCrewOnlineRadio PRIVATE minhook decoders ntdll winmm winhttp ole32 shell32)
target_compile_definitions(TheCrewOnlineRadio PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
set_target_properties(TheCrewOnlineRadio PROPERTIES SUFFIX ".asi")

