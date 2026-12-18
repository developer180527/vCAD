# render/ — tessellation, scene assembly, and the backend seam.
#
# May include bgfx. May NOT include Qt (tools/check_layering.py enforces it), and must never
# be a route for GPU types to reach core/ — that would end the iPad port.
find_package(bgfx CONFIG REQUIRED)

set(CAD_RENDER_SOURCES
  src/Tessellate.cpp
  src/MeshCache.cpp
  src/Scene.cpp
  src/Camera.cpp
  src/NullBackend.cpp
  src/BgfxBackend.cpp
  src/BgfxUiPass.cpp
  src/Renderers.cpp
  src/StartupMarker.cpp
)
# Objective-C++, and only on Apple platforms: bgfx's Metal backend cannot initialise without a
# CAMetalLayer, so headless rendering has to create one. See src/MetalSurface.mm.
# Two files, one per windowing system, rather than one file full of #ifdefs: MetalSurface.mm is
# written against AppKit's NSView and MetalSurfaceIOS.mm against UIKit's UIView, and the difference
# between them is real (UIKit fixes a view's layer class; AppKit lets a view adopt one). Keeping
# them apart means neither accumulates conditionals about the other's platform.
if(APPLE AND NOT IOS)
  list(APPEND CAD_RENDER_SOURCES src/MetalSurface.mm)
elseif(IOS)
  list(APPEND CAD_RENDER_SOURCES src/MetalSurfaceIOS.mm)
endif()

cad_core_library(cad_render ${CAD_RENDER_SOURCES})

if(APPLE)
  # QuartzCore and Metal exist on both; AppKit is macOS-only and is needed only by
  # MetalSurface.mm, which iOS does not build. Linking it there fails with
  # "framework 'AppKit' not found" — a confusing error for a file that is not in the target.
  target_link_libraries(cad_render PRIVATE "-framework QuartzCore" "-framework Metal")
  if(NOT IOS)
    target_link_libraries(cad_render PRIVATE "-framework AppKit")
  else()
    target_link_libraries(cad_render PRIVATE "-framework UIKit")
  endif()
endif()

# Shaders land next to the build's binaries; BgfxBackend looks for them under CAD_SHADER_DIR,
# defaulting to ./shaders relative to the working directory.
if(CAD_SHADERS_AVAILABLE)
  cad_compile_shaders(cad_shaders
    SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/shaders"
    OUTPUT_DIR "${CMAKE_BINARY_DIR}/shaders"
    SHADERS vs_shaded fs_shaded vs_edge fs_edge fs_pick)
  add_dependencies(cad_render cad_shaders)
  # The interface pass. Its own directory, because a directory has one varying.def.sc.
  cad_compile_shaders(cad_ui_shaders
    SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/shaders/ui"
    OUTPUT_DIR "${CMAKE_BINARY_DIR}/shaders"
    SHADERS vs_ui fs_ui)
  add_dependencies(cad_render cad_ui_shaders)
endif()

target_include_directories(cad_render PUBLIC include)

# The librhi renderer (ADR 0012): its own library, because it alone is C++23 (librhi's C++ wrapper
# uses std::expected) and alone links librhi. Its header names no librhi type, so cad_render's
# registry (src/Renderers.cpp) stays C++20 and constructs it like any other renderer.
include(CadLibrhi)
if(CAD_HAVE_LIBRHI)
  add_library(cad_render_librhi STATIC src/librhi/LibrhiRenderer.cpp)
  cad_set_warnings(cad_render_librhi)
  set_target_properties(cad_render_librhi PROPERTIES CAD_LAYER core)
  target_compile_features(cad_render_librhi PRIVATE cxx_std_23)
  target_include_directories(cad_render_librhi PRIVATE include)
  # cad_render's own public dependencies, for its headers; not cad_render itself, which links this.
  target_link_libraries(cad_render_librhi PRIVATE rhi::rhi rhi::present cad::kernel cad::naming cad::document cad::recompute cad::log)
  # The window's CAMetalLayer comes from render/src/MetalSurface.mm, as the bgfx renderer's does:
  # one place that knows how a view gets a layer. cad_render owns it and links this library, so the
  # two depend on each other, which CMake resolves for static libraries declared both ways.
  if(APPLE)
    target_link_libraries(cad_render_librhi PRIVATE cad_render)
  endif()
  target_link_libraries(cad_render PRIVATE cad_render_librhi)
  target_compile_definitions(cad_render PRIVATE CAD_HAVE_LIBRHI=1)

  # Its shaders: Slang, compiled ahead of time beside bgfx's, into shaders/librhi/. A metallib on
  # Apple, the only platform the renderer has run on; SPIR-V and DXIL join when it is built where
  # Vulkan and D3D12 are (the renderer names the file it could not find).
  set(_librhi_src "${CMAKE_CURRENT_SOURCE_DIR}/shaders/librhi/scene.slang")
  set(_librhi_out "${CMAKE_BINARY_DIR}/shaders/librhi")
  if(APPLE)
    add_custom_command(OUTPUT "${_librhi_out}/scene.metallib"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${_librhi_out}"
      COMMAND "${CAD_SLANGC}" "${_librhi_src}" -I "${CAD_LIBRHI_SHADERS}" -warnings-disable 39029
              -target metallib -o "${_librhi_out}/scene.metallib"
      DEPENDS "${_librhi_src}" "${CAD_LIBRHI_SHADERS}/rhi/bindless.slang" "${CAD_LIBRHI_SHADERS}/rhi/indirect.slang"
      COMMENT "Slang -> metallib: librhi scene shaders")
    # The interface (librhi phase 5): a port of libgui's ui.wgsl, held to libgui's reference renderer.
    set(_librhi_ui "${CMAKE_CURRENT_SOURCE_DIR}/shaders/librhi/ui.slang")
    add_custom_command(OUTPUT "${_librhi_out}/ui.metallib"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${_librhi_out}"
      COMMAND "${CAD_SLANGC}" "${_librhi_ui}" -I "${CAD_LIBRHI_SHADERS}" -warnings-disable 39029
              -target metallib -o "${_librhi_out}/ui.metallib"
      DEPENDS "${_librhi_ui}" "${CAD_LIBRHI_SHADERS}/rhi/bindless.slang" "${CAD_LIBRHI_SHADERS}/rhi/indirect.slang"
      COMMENT "Slang -> metallib: librhi interface shaders")
    add_custom_target(cad_librhi_shaders DEPENDS "${_librhi_out}/scene.metallib" "${_librhi_out}/ui.metallib")
    # As cad_shaders publishes its outputs: a shell copies shaders beside its binary when these
    # change. Without it the copy ran only for bgfx's, and librhi's never reached any shell.
    set_target_properties(cad_librhi_shaders PROPERTIES
      CAD_SHADER_OUTPUTS "${_librhi_out}/scene.metallib;${_librhi_out}/ui.metallib")
    add_dependencies(cad_render_librhi cad_librhi_shaders)
  endif()
endif()
target_link_libraries(cad_render PUBLIC cad::kernel cad::naming cad::document cad::recompute)
target_link_libraries(cad_render PRIVATE bgfx::bgfx bgfx::bx)
target_include_directories(cad_render PRIVATE ${OpenCASCADE_INCLUDE_DIR})
target_link_libraries(cad_render PRIVATE
  TKernel TKMath TKG2d TKG3d TKGeomBase TKBRep TKTopAlgo TKGeomAlgo TKMesh)
