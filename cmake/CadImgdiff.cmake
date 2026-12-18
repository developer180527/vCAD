# imgdiff -- image comparison for the renderer conformance tests (~/Developer/imgdiff; its own repo,
# MIT OR Apache-2.0). Test-only: nothing that ships links it, and check_layering keeps it out of every
# product layer.
#
# Found beside this checkout (../imgdiff) or wherever CAD_IMGDIFF_DIR points. When it is published,
# this becomes a pinned FetchContent like cmake/CadLibgui.cmake.
include_guard(GLOBAL)

#
# Optional until then: without it, CAD_HAVE_IMGDIFF is OFF and the image tests are left out, said out
# loud, so a checkout without it (CI, a fresh clone) still configures and runs everything else.
set(CAD_IMGDIFF_DIR "${CMAKE_SOURCE_DIR}/../imgdiff" CACHE PATH "imgdiff's source folder")
if(NOT TARGET imgdiff::imgdiff AND EXISTS "${CAD_IMGDIFF_DIR}/CMakeLists.txt")
  add_subdirectory("${CAD_IMGDIFF_DIR}" "${CMAKE_BINARY_DIR}/_deps/imgdiff-build" EXCLUDE_FROM_ALL)
endif()
if(TARGET imgdiff::imgdiff)
  set(CAD_HAVE_IMGDIFF ON)
else()
  set(CAD_HAVE_IMGDIFF OFF)
  message(STATUS "imgdiff not found at ${CAD_IMGDIFF_DIR}: the image-comparison tests are not built. "
                 "Clone it there, or set CAD_IMGDIFF_DIR.")
endif()
