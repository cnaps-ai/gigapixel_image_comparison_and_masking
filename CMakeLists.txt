cmake_minimum_required(VERSION 3.20)
project(gigapixel_image_compare LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# Source files contain UTF-8 comments; tell MSVC to read/emit UTF-8 so it does
# not warn (C4819) under a non-UTF-8 system code page.
if(MSVC)
  add_compile_options(/utf-8)
endif()

# On Windows, <windows.h> defines min()/max() macros that break std::min/std::max.
if(WIN32)
  add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

# --- Dependencies -----------------------------------------------------------
# All third-party libraries are expected from vcpkg (see vcpkg.json). Configure
# with:  -DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake
#
# libvips is the C++ image engine that replaces Python's pyvips: it streams
# gigapixel sources with low memory and builds tiled pyramidal BigTIFFs.
#
# libvips ships no CMake config — it is discovered via pkg-config (vips-cpp.pc).
# When building through vcpkg, use the vcpkg-provided pkgconf executable and
# point it at the installed .pc files (there is usually no system pkg-config on
# Windows).
if(DEFINED _VCPKG_INSTALLED_DIR AND DEFINED VCPKG_TARGET_TRIPLET)
  set(_vcpkg_pc_root "${_VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}")
  if(NOT PKG_CONFIG_EXECUTABLE)
    file(GLOB _vcpkg_pkgconf
      "${_vcpkg_pc_root}/tools/pkgconf/pkgconf.exe"
      "${_vcpkg_pc_root}/tools/pkgconf/pkgconf"
      "${_VCPKG_INSTALLED_DIR}/x64-windows/tools/pkgconf/pkgconf.exe")
    if(_vcpkg_pkgconf)
      list(GET _vcpkg_pkgconf 0 PKG_CONFIG_EXECUTABLE)
      set(PKG_CONFIG_EXECUTABLE "${PKG_CONFIG_EXECUTABLE}" CACHE FILEPATH "" FORCE)
    endif()
  endif()
  # Search both release and debug .pc directories.
  set(ENV{PKG_CONFIG_PATH}
    "${_vcpkg_pc_root}/lib/pkgconfig;${_vcpkg_pc_root}/debug/lib/pkgconfig;$ENV{PKG_CONFIG_PATH}")
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(VIPS REQUIRED IMPORTED_TARGET vips-cpp)

find_package(imgui CONFIG REQUIRED)
find_package(glfw3 CONFIG REQUIRED)
find_package(OpenGL REQUIRED)

# tinyfiledialogs (native open/save dialogs) is vendored in third_party/ — its
# upstream download (SourceForge) is unreliable through vcpkg on some networks,
# so we compile the single .c directly. It is a self-contained C file.
add_library(tinyfiledialogs STATIC third_party/tinyfiledialogs.c)
target_include_directories(tinyfiledialogs PUBLIC third_party)
if(WIN32)
  target_link_libraries(tinyfiledialogs PUBLIC comdlg32 ole32 user32 shell32)
endif()

# --- Shared engine library --------------------------------------------------
add_library(gigacore STATIC
  src/sha256.cpp
  src/prepare.cpp
  src/compare_core.cpp
)
target_include_directories(gigacore PUBLIC src)
target_link_libraries(gigacore PUBLIC PkgConfig::VIPS)

# --- prepare CLI (equivalent of `python prepare.py`) ------------------------
add_executable(prepare src/prepare_main.cpp)
target_link_libraries(prepare PRIVATE gigacore)

# --- viewer GUI (equivalent of `python viewer.py`) --------------------------
add_executable(viewer WIN32 src/viewer.cpp)
target_link_libraries(viewer PRIVATE
  gigacore
  imgui::imgui
  glfw
  OpenGL::GL
  tinyfiledialogs
)

if(WIN32)
  # WIN32 above builds a windowed app (no console). We use a standard main(),
  # so point the GUI-subsystem entry at the CRT's main startup.
  target_link_options(viewer PRIVATE /ENTRY:mainCRTStartup)
  set_target_properties(viewer PROPERTIES
    VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
endif()
