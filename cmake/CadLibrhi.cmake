# librhi -- the user's own RHI (github.com/developer180527/librhi; Metal 4, Vulkan 1.3, D3D12), which
# the librhi renderer draws through (ADR 0012). MIT OR Apache-2.0.
#
# PINNED to a commit: librhi is pre-1.0 and every minor ABI version is breaking. Moving it is a
# deliberate act: re-vendor (third_party/librhi/VENDORED.md says how), build, run the renderer tests.
#
# Shaders are Slang, compiled ahead of time by slangc 2026.19 (librhi's pinned compiler). Found on
# PATH, or at $SLANGC, or at CAD_SLANGC. Without it the renderer cannot have shaders, so it is not
# built -- said at configure, never silently missing. CAD_RENDERER_LIBRHI=OFF leaves it out on purpose.
#
# Sets CAD_HAVE_LIBRHI and, when ON, CAD_SLANGC.
include_guard(GLOBAL)

option(CAD_RENDERER_LIBRHI "Build the librhi renderer (ADR 0012)" ON)
set(CAD_HAVE_LIBRHI OFF)
if(NOT CAD_RENDERER_LIBRHI)
  message(STATUS "librhi renderer: off (CAD_RENDERER_LIBRHI=OFF)")
  return()
endif()
if(IOS)
  # The iPad bridge is built by Xcode against its own copies of the libraries; librhi joins it when
  # the bridge is next built and tested on a device.
  message(STATUS "librhi renderer: not built for iOS yet")
  return()
endif()

find_program(CAD_SLANGC slangc HINTS ENV SLANGC DOC "slangc 2026.19, for the librhi renderer's shaders")
if(NOT CAD_SLANGC)
  message(STATUS "librhi renderer: not built -- slangc 2026.19 was not found (PATH, $SLANGC or "
                 "-DCAD_SLANGC=...). Get it from github.com/shader-slang/slang/releases/tag/v2026.19")
  return()
endif()

# VENDORED in third_party/librhi -- only what building it needs -- at the commit in
# third_party/librhi/VENDORED.md. librhi is a private repository, and a copy here means no build and
# no CI job needs a token to read it. While co-developing the two, build a live checkout instead:
#
#     cmake -DCAD_LIBRHI_DIR=/path/to/librhi ...    (or -DFETCHCONTENT_SOURCE_DIR_LIBRHI=..., as before)
set(LIBRHI_PIN 70b1c09e3d7431a481c4a84a8ac07a7af5faa840)   # what third_party/librhi is a copy of
set(_librhi_default "${CMAKE_SOURCE_DIR}/third_party/librhi")
if(FETCHCONTENT_SOURCE_DIR_LIBRHI)
  set(_librhi_default "${FETCHCONTENT_SOURCE_DIR_LIBRHI}")
endif()
set(CAD_LIBRHI_DIR "${_librhi_default}" CACHE PATH "librhi's source: the vendored copy, or a live checkout")
if(NOT EXISTS "${CAD_LIBRHI_DIR}/CMakeLists.txt")
  message(FATAL_ERROR "librhi is not at ${CAD_LIBRHI_DIR}: the vendored copy is third_party/librhi")
endif()

# Only the library and its presentation module: none of librhi's own tests or examples.
set(RHI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(RHI_BUILD_PRESENT ON CACHE BOOL "" FORCE)
set(RHI_SLANGC "${CAD_SLANGC}" CACHE FILEPATH "" FORCE)
add_subdirectory("${CAD_LIBRHI_DIR}" "${CMAKE_BINARY_DIR}/_deps/librhi-build" EXCLUDE_FROM_ALL)

if(NOT TARGET rhi::rhi)
  message(FATAL_ERROR "librhi at ${CAD_LIBRHI_DIR} did not define rhi::rhi -- its CMake changed")
endif()
set(CAD_HAVE_LIBRHI ON)
set(CAD_LIBRHI_SHADERS "${CAD_LIBRHI_DIR}/shaders" CACHE INTERNAL "librhi's Slang modules (rhi.bindless, ...)")
message(STATUS "librhi renderer: on (librhi from ${CAD_LIBRHI_DIR}, slangc ${CAD_SLANGC})")
