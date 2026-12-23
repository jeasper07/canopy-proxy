cmake_minimum_required(VERSION 3.21)
# One self-contained exe: the C/C++ runtime is linked in (/MT), so the
# release needs no Visual C++ Redistributable. Needs a static OpenSSL
# (vcpkg triplet x64-windows-static, set in CMakePresets.json).
cmake_policy(SET CMP0091 NEW)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
project(CanopyProxy LANGUAGES C CXX)

# The original solution targets the Visual Studio 2026 (v145) toolset with
# /std:c++latest. The code only needs C++20/23 library facilities that the
# Visual Studio 2022 (v143) toolset also ships, so this build is pinned to
# whatever MSVC is installed and lets the compiler decide.
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 17)

if(NOT WIN32)
  message(FATAL_ERROR "GrowtopiaProxy is Windows-only (hosts file, certutil, Win32 APIs).")
endif()

if(MSVC)
  add_compile_options(/utf-8 /W3 /Zc:__cplusplus /Zc:preprocessor)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

# OpenSSL is consumed through vcpkg (manifest mode: see vcpkg.json).
find_package(OpenSSL REQUIRED)

# @important: Library/enet.lib is NOT upstream ENet. Growtopia ships a patched
# fork (ENetAddressType parameter on enet_host_create, usingNewPacketForClient /
# usingNewPacketForServer, enet_crc32 hook). It cannot be replaced by the vcpkg
# "enet" port -- only the prebuilt import library matches Library/ENET/*.h.
add_library(enet_fork STATIC IMPORTED)
set_target_properties(enet_fork PROPERTIES
  IMPORTED_LOCATION "${CMAKE_CURRENT_SOURCE_DIR}/Library/enet.lib"
  INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/Library"
)

add_executable(GrowtopiaProxy
  Source/Functions/Functions.cpp
  Source/Http/Certificate.cpp
  Source/Http/Http.cpp
  Source/Items/Items.cpp
  Source/Logger/Logger.cpp
  Source/Main/Main.cpp
  Source/Network/Handler.cpp
  Source/Network/Network.cpp
  Source/Packets/Packets.cpp
  Source/Player/Player.cpp
)

target_include_directories(GrowtopiaProxy PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/Source"
  "${CMAKE_CURRENT_SOURCE_DIR}/Library"
)

target_compile_definitions(GrowtopiaProxy PRIVATE CPPHTTPLIB_OPENSSL_SUPPORT)

# Library/enet.lib was built against the DLL runtime: keep that one out.
target_link_options(GrowtopiaProxy PRIVATE /NODEFAULTLIB:MSVCRT /NODEFAULTLIB:MSVCPRT)

target_link_libraries(GrowtopiaProxy PRIVATE
  enet_fork
  OpenSSL::SSL
  OpenSSL::Crypto
  winmm
  dnsapi
  crypt32
  ws2_32
)

set_target_properties(GrowtopiaProxy PROPERTIES
  OUTPUT_NAME "CanopyProxy"
  VS_DEBUGGER_UAC_EXECUTION_LEVEL "RequireAdministrator"
)
