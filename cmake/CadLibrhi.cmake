# librhi -- the user's own RHI (github.com/developer180527/librhi; Metal 4, Vulkan 1.3, D3D12), which
# the librhi renderer draws through (ADR 0012). MIT OR Apache-2.0.
#
# PINNED to a commit, like libgui (cmake/CadLibgui.cmake): librhi is pre-1.0 and every minor ABI
# version is breaking. Moving the pin is a deliberate act: bump LIBRHI_PIN, build, run the renderer
# tests, and note what moved. While co-developing the two, build a local checkout instead:
#
#     cmake -DFETCHCONTENT_SOURCE_DIR_LIBRHI=/path/to/librhi ...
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

include(FetchContent)
# A plain variable, not a cache entry: see CadLibgui.cmake for what a cached pin cost.
set(LIBRHI_PIN 70b1c09e3d7431a481c4a84a8ac07a7af5faa840)
set(LIBRHI_PIN_OVERRIDE "" CACHE STRING "Build this librhi commit instead of the pinned one")
if(LIBRHI_PIN_OVERRIDE)
  message(WARNING "librhi: building ${LIBRHI_PIN_OVERRIDE}, not the pinned ${LIBRHI_PIN}")
  set(LIBRHI_PIN "${LIBRHI_PIN_OVERRIDE}")
endif()

# Only the library and its presentation module: none of librhi's own tests or examples.
set(RHI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(RHI_BUILD_PRESENT ON CACHE BOOL "" FORCE)
set(RHI_SLANGC "${CAD_SLANGC}" CACHE FILEPATH "" FORCE)
FetchContent_Declare(librhi
  GIT_REPOSITORY https://github.com/developer180527/librhi.git
  GIT_TAG        ${LIBRHI_PIN}
  GIT_SHALLOW    FALSE)
FetchContent_MakeAvailable(librhi)

if(NOT TARGET rhi::rhi)
  message(FATAL_ERROR "librhi was fetched but did not define rhi::rhi -- its CMake changed; see ${librhi_SOURCE_DIR}")
endif()
set(CAD_HAVE_LIBRHI ON)
set(CAD_LIBRHI_SHADERS "${librhi_SOURCE_DIR}/shaders" CACHE INTERNAL "librhi's Slang modules (rhi.bindless, ...)")
message(STATUS "librhi renderer: on (librhi ${LIBRHI_PIN}, slangc ${CAD_SLANGC})")
