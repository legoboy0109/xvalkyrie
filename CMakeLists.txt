cmake_minimum_required(VERSION 3.25)
project(XValkyrie VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "XValkyrie requires a 64-bit target architecture")
endif()

option(XV_VULKAN "Build the Vulkan graphics backend and pixel check" ON)
option(XV_DXVK "Build Direct3D 11 on Vulkan for the vulkan backend (requires meson and glslang)" OFF)
option(XV_PCH "Enable precompiled headers for heavy targets" ON)
option(XV_CCACHE "Use sccache or ccache when available" ON)

# The MinGW cross-build (proton/build.sh sets it): where the C++/WinRT headers it generated
# are. The Windows SDK has them for MSVC, mingw-w64 has none.
set(XV_WINRT_INCLUDE_DIR "" CACHE PATH
    "Directory with generated C++/WinRT headers (winrt/), for the MinGW cross-build")

if(XV_CCACHE AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
  find_program(XV_COMPILER_LAUNCHER NAMES sccache ccache)
  if(XV_COMPILER_LAUNCHER)
    set(CMAKE_C_COMPILER_LAUNCHER "${XV_COMPILER_LAUNCHER}")
    set(CMAKE_CXX_COMPILER_LAUNCHER "${XV_COMPILER_LAUNCHER}")
  endif()
endif()

if(WIN32)
  set(xv_default_platform "windows")
elseif(APPLE)
  set(xv_default_platform "macos")
elseif(UNIX)
  set(xv_default_platform "linux")
else()
  string(TOLOWER "${CMAKE_SYSTEM_NAME}" xv_default_platform)
endif()

set(XV_OUTPUT_DIR "${PROJECT_SOURCE_DIR}/build/${xv_default_platform}"
    CACHE PATH "Output directory for runnable XValkyrie binaries")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${XV_OUTPUT_DIR}")
foreach(cfg DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
  set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_${cfg} "${XV_OUTPUT_DIR}")
endforeach()

include(CTest)
include(cmake/Dependencies.cmake)
find_package(Threads REQUIRED)

add_library(xv_options INTERFACE)
target_include_directories(xv_options INTERFACE "${PROJECT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(xv_options INTERFACE /W4 /permissive- /utf-8)
  target_compile_definitions(xv_options INTERFACE WIN32_LEAN_AND_MEAN NOMINMAX)
else()
  target_compile_options(xv_options INTERFACE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
  if(WIN32)
    target_compile_definitions(xv_options INTERFACE WIN32_LEAN_AND_MEAN NOMINMAX)
  endif()
endif()

set(xv_version_header "${PROJECT_BINARY_DIR}/generated/app/version.hpp")
add_custom_target(xv_version_header
  COMMAND ${CMAKE_COMMAND} "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}" "-DOUTPUT=${xv_version_header}"
    -DVERSION=${PROJECT_VERSION} -P "${PROJECT_SOURCE_DIR}/cmake/Version.cmake"
  BYPRODUCTS "${xv_version_header}" VERBATIM)
add_library(xv_version INTERFACE)
target_include_directories(xv_version INTERFACE "${PROJECT_BINARY_DIR}/generated")
add_dependencies(xv_version xv_version_header)

set(xv_compat_header "${PROJECT_BINARY_DIR}/generated/launcher/compat_builtin.hpp")
add_custom_command(
  OUTPUT "${xv_compat_header}"
  COMMAND ${CMAKE_COMMAND} "-DINPUT=${PROJECT_SOURCE_DIR}/docs/compatibility.csv"
    "-DOUTPUT=${xv_compat_header}" -P "${PROJECT_SOURCE_DIR}/cmake/CompatCsv.cmake"
  DEPENDS "${PROJECT_SOURCE_DIR}/docs/compatibility.csv" "${PROJECT_SOURCE_DIR}/cmake/CompatCsv.cmake"
  VERBATIM)
add_custom_target(xv_compat_header DEPENDS "${xv_compat_header}")
add_library(xv_compat_data INTERFACE)
target_include_directories(xv_compat_data INTERFACE "${PROJECT_BINARY_DIR}/generated")
add_dependencies(xv_compat_data xv_compat_header)

if(WIN32 AND XV_DXVK)
  include(cmake/Dxvk.cmake)
endif()

add_subdirectory(src)
if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
