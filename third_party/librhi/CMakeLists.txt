# SPDX-License-Identifier: MIT OR Apache-2.0
# Copyright (c) 2026 Venu Gopal
cmake_minimum_required(VERSION 3.25)

# No deployment target is forced. The Metal backend is compiled as macOS
# 26-only code (src/metal/metal_device.mm) and its symbols are weak-linked, so
# librhi built for an older macOS still LOADS there and reports Metal 4 as
# missing at runtime, instead of the app failing to launch (CI, macos-15 runner
# with Xcode 26: "dyld: Symbol not found: _OBJC_CLASS_$_MTL4...").

project(librhi VERSION 0.1.0 LANGUAGES C CXX)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# The validation device (docs/design-api.md §4.6): compiled in and on in dev
# builds; shipping builds turn this OFF and it is not compiled at all.
# RHI-017: the validation device is a development tool. A shipping
# (Release, MinSizeRel) build of librhi leaves it out unless asked; any other
# build has it. Either way RHI_VALIDATION=ON/OFF decides.
if(CMAKE_BUILD_TYPE MATCHES "^(Release|MinSizeRel)$")
    set(rhi_validation_default OFF)
else()
    set(rhi_validation_default ON)
endif()
option(RHI_VALIDATION "Compile the validation device (default: off in Release and MinSizeRel builds)" ${rhi_validation_default})
option(RHI_BUILD_TESTS "Build the headless tests" ON)
if(APPLE)
    enable_language(OBJCXX)
    # Metal 4 needs the macOS 26 SDK (Xcode 26). An older SDK builds without
    # the Metal backend; a lane that needs it sets RHI_REQUIRE_METAL and fails.
    # The SDK the Metal code is built against: iphoneos for an iOS/iPadOS build.
    if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
        set(RHI_METAL_SDK iphoneos)
    else()
        set(RHI_METAL_SDK macosx)
    endif()
    execute_process(COMMAND xcrun --sdk ${RHI_METAL_SDK} --show-sdk-path OUTPUT_VARIABLE rhi_sdk OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(EXISTS "${rhi_sdk}/System/Library/Frameworks/Metal.framework/Headers/MTL4CommandQueue.h")
        set(rhi_sdk_has_metal4 ON)
    else()
        set(rhi_sdk_has_metal4 OFF)
    endif()
    option(RHI_BACKEND_METAL "Build the Metal 4 backend" ${rhi_sdk_has_metal4})
    option(RHI_REQUIRE_METAL "Fail the configure if the Metal 4 backend cannot be built" OFF)
    if(RHI_BACKEND_METAL AND NOT rhi_sdk_has_metal4)
        message(FATAL_ERROR "RHI_BACKEND_METAL: the SDK at ${rhi_sdk} has no Metal 4 (needs Xcode 26 / the macOS 26 SDK)")
    endif()
    if(RHI_REQUIRE_METAL AND NOT RHI_BACKEND_METAL)
        message(FATAL_ERROR "RHI_REQUIRE_METAL: the Metal 4 backend is not being built (SDK: ${rhi_sdk})")
    endif()
    message(STATUS "librhi: Metal 4 backend ${RHI_BACKEND_METAL} (SDK: ${rhi_sdk})")
endif()

# STATIC by default; RHI_SHARED builds the dylib/DLL other languages load.
# Only the C ABI (include/rhi/rhi.h) is exported from a shared build.
option(RHI_SHARED "Build librhi as a shared library" OFF)
if(RHI_SHARED)
    set(rhi_kind SHARED)
else()
    set(rhi_kind STATIC)
endif()
add_library(rhi ${rhi_kind}
    src/c_api.cpp
    src/device.cpp
    src/null/null_device.cpp
    $<$<BOOL:${RHI_VALIDATION}>:src/common/validation_device.cpp>
)
add_library(rhi::rhi ALIAS rhi)
# Axiom 7: utilities built WITH the API, not part of it: GPU timing sections
# (rhi::GpuTimer) and the compute mip recipe (rhi::generateMips, rhi.mips).
# Header-only; a program that wants them links rhi_extras, librhi itself never
# includes them.
add_library(rhi_extras INTERFACE)
target_include_directories(rhi_extras INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/extras/include)
target_link_libraries(rhi_extras INTERFACE rhi)
add_library(rhi::extras ALIAS rhi_extras)
set(RHI_EXTRAS_SHADERS ${CMAKE_CURRENT_SOURCE_DIR}/extras/shaders)  # the Slang modules (-I)
target_include_directories(rhi PUBLIC include PRIVATE src)
set_target_properties(rhi PROPERTIES CXX_VISIBILITY_PRESET hidden OBJCXX_VISIBILITY_PRESET hidden
                                     VISIBILITY_INLINES_HIDDEN ON)
if(RHI_SHARED)
    target_compile_definitions(rhi PRIVATE RHI_BUILDING_SHARED INTERFACE RHI_USING_SHARED)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # Only rhi* leaves the .so. GCC's inline-variable "unique" symbols ignore
        # visibility; -fno-gnu-unique makes them ordinary weak symbols, which
        # the version script can then hide (cmake/rhi.map).
        target_link_options(rhi PRIVATE "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/cmake/rhi.map")
        set_property(TARGET rhi APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/cmake/rhi.map")
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            target_compile_options(rhi PRIVATE -fno-gnu-unique)
        endif()
    endif()
endif()
target_compile_definitions(rhi PRIVATE RHI_VALIDATION=$<BOOL:${RHI_VALIDATION}>)
if(RHI_BACKEND_METAL)
    # The backend's own kernels: compiled at build time, embedded as bytes.
    set(internal_lib ${CMAKE_CURRENT_BINARY_DIR}/generated/metal_internal.metallib)
    set(internal_hdr ${CMAKE_CURRENT_BINARY_DIR}/generated/metal_internal_lib.h)
    add_custom_command(
        OUTPUT ${internal_hdr}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/generated
        COMMAND xcrun -sdk ${RHI_METAL_SDK} metal -Wall -Werror -o ${internal_lib} ${CMAKE_CURRENT_SOURCE_DIR}/src/metal/internal.metal
        COMMAND ${CMAKE_COMMAND} -DINPUT=${internal_lib} -DOUTPUT=${internal_hdr} -DNAME=rhi_metal_internal_lib
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS src/metal/internal.metal cmake/embed.cmake
        COMMENT "Compiling and embedding the Metal backend's internal kernels")
    target_sources(rhi PRIVATE src/metal/metal_device.mm ${internal_hdr})
    target_include_directories(rhi PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
    set_source_files_properties(src/metal/metal_device.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_compile_definitions(rhi PRIVATE RHI_HAS_METAL=1)
    target_link_libraries(rhi PRIVATE "-framework Metal" "-framework Foundation")
endif()
# The Vulkan backend: built wherever a Vulkan loader and headers are found
# (Linux CI, the Docker lane, Windows with the SDK). Not on macOS: Metal 4 is
# the backend there, and MoltenVK is not a tier-2 target.
if(NOT APPLE)
    find_package(Vulkan QUIET)
    option(RHI_BACKEND_VULKAN "Build the Vulkan 1.3 backend" ${Vulkan_FOUND})
    if(RHI_BACKEND_VULKAN)
        find_package(Vulkan REQUIRED)
        target_sources(rhi PRIVATE src/vulkan/vulkan_device.cpp)
        # Vulkan structs are written `VkFoo info{VK_STRUCTURE_TYPE_FOO}`: the
        # type set, every other field zero, as the API intends. GCC's
        # -Wmissing-field-initializers rejects that idiom; nothing else is relaxed.
        if(NOT MSVC)
            set_source_files_properties(src/vulkan/vulkan_device.cpp PROPERTIES COMPILE_OPTIONS
                                        "-Wno-missing-field-initializers")
        endif()
        target_compile_definitions(rhi PRIVATE RHI_HAS_VULKAN=1)
        target_link_libraries(rhi PRIVATE Vulkan::Vulkan)
    endif()
    message(STATUS "librhi: Vulkan backend ${RHI_BACKEND_VULKAN}")
endif()
# The D3D12 backend: Windows, with the Windows SDK's headers, or MinGW-w64
# with Microsoft's DirectX-Headers (cmake/mingw-w64.cmake, a compile check).
if(WIN32)
    option(RHI_BACKEND_D3D12 "Build the D3D12 backend" ON)
    if(RHI_BACKEND_D3D12)
        target_sources(rhi PRIVATE src/d3d12/d3d12_device.cpp)
        target_compile_definitions(rhi PRIVATE RHI_HAS_D3D12=1)
        target_link_libraries(rhi PRIVATE d3d12 dxgi dxguid)
        if(RHI_DIRECTX_HEADERS)
            target_include_directories(rhi SYSTEM BEFORE PRIVATE ${RHI_DIRECTX_HEADERS}/include/directx
                                       ${RHI_DIRECTX_HEADERS}/include)
            target_compile_definitions(rhi PRIVATE RHI_DIRECTX_HEADERS=1)
        endif()
        if(NOT MSVC)  # D3D12 structs are zero-initialised and filled field by field
            set_source_files_properties(src/d3d12/d3d12_device.cpp PROPERTIES COMPILE_OPTIONS
                                        "-Wno-missing-field-initializers")
        endif()
    endif()
    message(STATUS "librhi: D3D12 backend ${RHI_BACKEND_D3D12}")
endif()
if(MSVC)
    target_compile_options(rhi PRIVATE /W4 /WX)
else()
    target_compile_options(rhi PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

# RHI-063: librhi_present, presentation as a separate library on librhi's
# public API (include/rhi/rhi_present.h). librhi itself has no window-system
# code; a program that presents links rhi_present as well.
option(RHI_BUILD_PRESENT "Build librhi_present (presentation); OFF builds the GPU library alone" ON)
if(RHI_BUILD_PRESENT)
add_library(rhi_present ${rhi_kind} src/present/present.cpp)
add_library(rhi::present ALIAS rhi_present)
target_include_directories(rhi_present PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include PRIVATE src)
target_link_libraries(rhi_present PUBLIC rhi)
set_target_properties(rhi_present PROPERTIES CXX_VISIBILITY_PRESET hidden OBJCXX_VISIBILITY_PRESET hidden
                                             VISIBILITY_INLINES_HIDDEN ON)
if(RHI_SHARED)
    target_compile_definitions(rhi_present PRIVATE RHI_PRESENT_BUILDING_SHARED INTERFACE RHI_PRESENT_USING_SHARED)
endif()
if(RHI_BACKEND_METAL)
    target_sources(rhi_present PRIVATE src/present/present_metal.mm)
    set_source_files_properties(src/present/present_metal.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_compile_definitions(rhi_present PRIVATE RHI_PRESENT_METAL=1)
    target_link_libraries(rhi_present PRIVATE "-framework Metal" "-framework Foundation" "-framework QuartzCore"
                                              "-framework CoreGraphics")  # CAMetalLayer; the HDR colour spaces
endif()
if(RHI_BACKEND_VULKAN)
    target_sources(rhi_present PRIVATE src/present/present_vulkan.cpp)
    target_compile_definitions(rhi_present PRIVATE RHI_PRESENT_VULKAN=1)
    target_link_libraries(rhi_present PRIVATE Vulkan::Headers)  # functions come from librhi's instance
endif()
if(RHI_BACKEND_D3D12)
    target_sources(rhi_present PRIVATE src/present/present_d3d12.cpp)
    target_compile_definitions(rhi_present PRIVATE RHI_PRESENT_D3D12=1)
    target_link_libraries(rhi_present PRIVATE dxgi dxguid)
    if(RHI_DIRECTX_HEADERS)
        target_include_directories(rhi_present SYSTEM BEFORE PRIVATE ${RHI_DIRECTX_HEADERS}/include/directx
                                   ${RHI_DIRECTX_HEADERS}/include)
        target_compile_definitions(rhi_present PRIVATE RHI_DIRECTX_HEADERS=1)
    endif()
endif()
if(MSVC)
    target_compile_options(rhi_present PRIVATE /W4 /WX)
else()
    target_compile_options(rhi_present PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
endif()  # RHI_BUILD_PRESENT

# RHI-009's lane probes: talk to D3D12 (WARP) and Vulkan (lavapipe) directly,
# so the CI lanes exist and are strict BEFORE those backends are written.
option(RHI_LANE_PROBES "Build the D3D12 / Vulkan lane probes" OFF)
if(RHI_LANE_PROBES)
    if(WIN32)
        add_executable(d3d12_lane_probe tests/lanes/d3d12_lane_probe.cpp)
        target_link_libraries(d3d12_lane_probe PRIVATE d3d12 dxgi d3dcompiler dxguid)
    else()
        find_package(Vulkan REQUIRED)
        find_program(GLSLANG glslangValidator REQUIRED)
        set(probe_spv ${CMAKE_CURRENT_BINARY_DIR}/generated/probe.spv)
        set(probe_hdr ${CMAKE_CURRENT_BINARY_DIR}/generated/vulkan_probe_spirv.h)
        add_custom_command(
            OUTPUT ${probe_hdr}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/generated
            COMMAND ${GLSLANG} --target-env vulkan1.3 -o ${probe_spv} ${CMAKE_CURRENT_SOURCE_DIR}/tests/lanes/probe.comp
            COMMAND ${CMAKE_COMMAND} -DINPUT=${probe_spv} -DOUTPUT=${probe_hdr} -DNAME=rhi_probe_spirv
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake
            DEPENDS tests/lanes/probe.comp cmake/embed.cmake
            COMMENT "Compiling the Vulkan lane probe's kernel")
        add_executable(vulkan_lane_probe tests/lanes/vulkan_lane_probe.cpp ${probe_hdr})
        target_include_directories(vulkan_lane_probe PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
        target_link_libraries(vulkan_lane_probe PRIVATE Vulkan::Vulkan)
    endif()
endif()

# RHI-037: thread-group sizes from compiled shaders; packs Slang metallibs
# with their sizes, since a metallib does not state them.
add_executable(rhi_threads tools/rhi_threads.cpp)
target_include_directories(rhi_threads PRIVATE src)
target_compile_features(rhi_threads PRIVATE cxx_std_23)
# A Slang metallib, packaged with the sizes of the same source compiled to
# SPIR-V (all entries in one module). The Metal backend reads the package.
# RHI_SLANG_DEFINES (the caller's, e.g. -DRHI_CHECKED) go to slangc as given.
function(rhi_slang_metallib out src)
    add_custom_command(OUTPUT ${out}
        COMMAND ${RHI_SLANGC} ${src} -I ${CMAKE_SOURCE_DIR}/shaders -I ${CMAKE_SOURCE_DIR}/extras/shaders -warnings-disable 39029 ${RHI_SLANG_DEFINES}
                -target metallib -o ${out}.bare
        COMMAND ${RHI_SLANGC} ${src} -I ${CMAKE_SOURCE_DIR}/shaders -I ${CMAKE_SOURCE_DIR}/extras/shaders -warnings-disable 39029 ${RHI_SLANG_DEFINES}
                -target spirv -fvk-use-entrypoint-name -o ${out}.spv
        COMMAND rhi_threads pack ${out} ${out}.bare ${out}.spv
        DEPENDS ${src} ${ARGN} rhi_threads
        COMMENT "Slang -> sized metallib: ${out}")
endfunction()


if(RHI_BUILD_TESTS)
    enable_testing()
    # RHI-039: a buffer and a timeline shared between devices and processes;
    # its lanes are added per backend below.
    add_executable(interop_test tests/interop_test.cpp)
    target_link_libraries(interop_test PRIVATE rhi)
    target_include_directories(interop_test PRIVATE tests)
    # RHI-063: the native-interop block (rhi.h), driven with the native API
    # itself; its tests are added per backend below.
    add_executable(native_interop_test tests/native_interop_test.cpp)
    target_link_libraries(native_interop_test PRIVATE rhi)
    target_include_directories(native_interop_test PRIVATE tests)
    if(APPLE)
        target_sources(native_interop_test PRIVATE tests/native_interop_metal.mm)
        set_source_files_properties(tests/native_interop_metal.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_link_libraries(native_interop_test PRIVATE "-framework Metal" "-framework Foundation")
    endif()
    if(RHI_BACKEND_VULKAN)
        target_compile_definitions(native_interop_test PRIVATE RHI_TEST_VULKAN=1)
        target_link_libraries(native_interop_test PRIVATE Vulkan::Headers)
        if(NOT MSVC)
            set_source_files_properties(tests/native_interop_test.cpp PROPERTIES COMPILE_OPTIONS
                                        "-Wno-missing-field-initializers")
        endif()
    endif()
    if(RHI_BACKEND_D3D12)
        target_compile_definitions(native_interop_test PRIVATE RHI_TEST_D3D12=1)
        if(RHI_DIRECTX_HEADERS)
            target_include_directories(native_interop_test SYSTEM BEFORE PRIVATE ${RHI_DIRECTX_HEADERS}/include/directx
                                       ${RHI_DIRECTX_HEADERS}/include)
            target_compile_definitions(native_interop_test PRIVATE RHI_DIRECTX_HEADERS=1)
        endif()
    endif()
    foreach(t handle_pool memory_pool shader_reflect shader_reflect_fuzz null_device validation device_select wrapper_defaults wrapper_objects threading)
        add_executable(${t}_test tests/${t}_test.cpp)
        target_link_libraries(${t}_test PRIVATE rhi)
        target_include_directories(${t}_test PRIVATE src)
        target_compile_definitions(${t}_test PRIVATE RHI_VALIDATION=$<BOOL:${RHI_VALIDATION}>)
        add_test(NAME ${t} COMMAND ${t}_test)
        set_tests_properties(${t} PROPERTIES LABELS unit)
    endforeach()
    # RHI-063: their swapchain checks are the present module's now (when built).
    if(TARGET rhi_present)
        foreach(t validation_test wrapper_defaults_test)
            target_link_libraries(${t} PRIVATE rhi_present)
            target_compile_definitions(${t} PRIVATE RHI_TEST_PRESENT=1)
        endforeach()
    endif()
    # A race that corrupts a pool can deadlock instead of crashing; a hang is a
    # failure, never a stalled CI job.
    set_tests_properties(threading PROPERTIES TIMEOUT 120)
    # The C ABI, used from C, with its layouts pinned.
    add_executable(c_abi_test tests/c_abi_test.c tests/c99_header_check.c)
    target_compile_definitions(c_abi_test PRIVATE RHI_VALIDATION=$<BOOL:${RHI_VALIDATION}>)  # RHI-061
    # c_abi_test.c is C11 (it uses _Static_assert); c99_header_check.c stays at
    # the project's C99, which is the point of it. Flags per compiler: MSVC
    # rejects the GCC spellings (CI, windows-2025: "invalid numeric argument
    # '/Wextra'").
    target_link_libraries(c_abi_test PRIVATE rhi)
    if(MSVC)
        set_source_files_properties(tests/c_abi_test.c PROPERTIES COMPILE_OPTIONS "/std:c11")
        target_compile_options(c_abi_test PRIVATE /W4 /WX)
    else()
        set_source_files_properties(tests/c_abi_test.c PROPERTIES COMPILE_OPTIONS "-std=c11")
        target_compile_options(c_abi_test PRIVATE -Wall -Wextra -Werror -pedantic)
    endif()
    add_test(NAME c_abi COMMAND c_abi_test)
    set_tests_properties(c_abi PROPERTIES LABELS unit)
    # RHI-063: the present module's C ABI, the same way.
    if(TARGET rhi_present)
        add_executable(present_abi_test tests/present_abi_test.c)
        target_compile_definitions(present_abi_test PRIVATE RHI_VALIDATION=$<BOOL:${RHI_VALIDATION}>)
        target_link_libraries(present_abi_test PRIVATE rhi_present)
        if(MSVC)
            set_source_files_properties(tests/present_abi_test.c PROPERTIES COMPILE_OPTIONS "/std:c11")
            target_compile_options(present_abi_test PRIVATE /W4 /WX)
        else()
            set_source_files_properties(tests/present_abi_test.c PROPERTIES COMPILE_OPTIONS "-std=c11")
            target_compile_options(present_abi_test PRIVATE -Wall -Wextra -Werror -pedantic)
        endif()
        add_test(NAME present_abi COMMAND present_abi_test)
        set_tests_properties(present_abi PROPERTIES LABELS unit)
    endif()
    # Axiom 7: the library never reaches for its extras (they are built WITH
    # the API, separately). Fails if src/, include/ or shaders/ name one.
    add_test(NAME axiom7_core_has_no_extras COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/axiom7_check.sh)
    set_tests_properties(axiom7_core_has_no_extras PROPERTIES LABELS unit)
    # RHI-063: nor any window-system or presentation code (librhi_present's).
    add_test(NAME core_has_no_presentation COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/core_has_no_presentation.sh)
    set_tests_properties(core_has_no_presentation PROPERTIES LABELS unit)
    # RHI-061: random malformed calls through the C ABI, on Null (CI runs the
    # unit label under AddressSanitizer, which makes any stray access fatal).
    add_executable(c_abi_fuzz_test tests/c_abi_fuzz_test.cpp)
    target_link_libraries(c_abi_fuzz_test PRIVATE rhi)
    if(TARGET rhi_present)  # RHI-063: the module's C ABI too
        target_link_libraries(c_abi_fuzz_test PRIVATE rhi_present)
        target_compile_definitions(c_abi_fuzz_test PRIVATE RHI_TEST_PRESENT=1)
    endif()
    add_test(NAME c_abi_fuzz COMMAND c_abi_fuzz_test)
    set_tests_properties(c_abi_fuzz PROPERTIES LABELS unit TIMEOUT 300)

    # RHI-044: error messages are static by construction. The file must
    # compile as is (so a failure below is the check, not a broken include)
    # and must not compile with any message built at run time.
    if(MSVC)
        set(cf_flags /nologo /std:c++latest /EHsc /Zs)
        set(cf_define /D)
    else()
        set(cf_flags -std=c++23 -fsyntax-only)
        set(cf_define -D)
    endif()
    set(cf_src ${CMAKE_CURRENT_SOURCE_DIR}/tests/compile_fail/message.cpp)
    set(cf_inc -I${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_test(NAME message_static_ok COMMAND ${CMAKE_CXX_COMPILER} ${cf_flags} ${cf_inc} ${cf_src})
    set_tests_properties(message_static_ok PROPERTIES LABELS unit)
    foreach(bad STRING POINTER BUFFER)
        add_test(NAME message_static_rejects_${bad}
                 COMMAND ${CMAKE_CXX_COMPILER} ${cf_flags} ${cf_inc} ${cf_define}RHI_BAD_${bad} ${cf_src})
        set_tests_properties(message_static_rejects_${bad} PROPERTIES LABELS unit WILL_FAIL TRUE)
    endforeach()
    target_compile_definitions(device_select_test PRIVATE RHI_HAS_METAL=$<BOOL:${RHI_BACKEND_METAL}>
                               RHI_HAS_VULKAN=$<BOOL:${RHI_BACKEND_VULKAN}>
                               RHI_HAS_D3D12=$<BOOL:${RHI_BACKEND_D3D12}>)

    # GPU lane: needs a real device, so it is labelled `gpu`, not `unit`.
    if(RHI_BACKEND_METAL)
        set(metallib ${CMAKE_CURRENT_BINARY_DIR}/gpu_test.metallib)
        add_custom_command(
            OUTPUT ${metallib}
            COMMAND xcrun -sdk macosx metal -Wall -Werror -o ${metallib} ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/shaders.metal
            DEPENDS tests/gpu/shaders.metal
            COMMENT "Compiling GPU test shaders (MSL -> metallib)")
        add_custom_target(gpu_test_shaders DEPENDS ${metallib})
        add_executable(gpu_test tests/gpu/gpu_test.cpp)
        target_link_libraries(gpu_test PRIVATE rhi)
        add_dependencies(gpu_test gpu_test_shaders)
        # Validation lanes (RHI-002): a warning is a failure, never a log line.
        set(mtl_api "MTL_DEBUG_LAYER=1;MTL_DEBUG_LAYER_WARNING_MODE=assert")
        add_test(NAME gpu_metal COMMAND gpu_test ${metallib})  # shipping config: no layers
        add_test(NAME gpu_metal_api COMMAND gpu_test ${metallib})  # every test, GPU-driven path included
        add_test(NAME gpu_metal_shader COMMAND gpu_test ${metallib})  # + shader validation; skips ICB draws
        set_tests_properties(gpu_metal PROPERTIES LABELS gpu)
        set_tests_properties(gpu_metal_api PROPERTIES LABELS gpu ENVIRONMENT "${mtl_api}")
        set_tests_properties(gpu_metal_shader PROPERTIES LABELS gpu ENVIRONMENT "${mtl_api};MTL_SHADER_VALIDATION=1")
        add_test(NAME threading_metal COMMAND threading_test metal ${metallib})
        set_tests_properties(threading_metal PROPERTIES LABELS gpu ENVIRONMENT "${mtl_api}" TIMEOUT 120)
        # RHI-039: two devices in one process (a Metal shared event crosses
        # processes only through XPC, which is the application's).
        add_test(NAME interop_metal COMMAND interop_test metal)
        set_tests_properties(interop_metal PROPERTIES LABELS gpu ENVIRONMENT "${mtl_api}" TIMEOUT 120)
        add_test(NAME native_interop_metal COMMAND native_interop_test metal)  # RHI-063
        set_tests_properties(native_interop_metal PROPERTIES LABELS gpu ENVIRONMENT "${mtl_api}" TIMEOUT 120)
        add_dependencies(threading_test gpu_test_shaders)
        if(TARGET rhi_present)  # RHI-063
            add_executable(swapchain_test tests/gpu/swapchain_test.cpp tests/gpu/test_surface_apple.mm)
            set_source_files_properties(tests/gpu/test_surface_apple.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
            target_link_libraries(swapchain_test PRIVATE rhi_present "-framework QuartzCore" "-framework Foundation")
            add_test(NAME swapchain_metal COMMAND swapchain_test ${metallib})
            add_dependencies(swapchain_test gpu_test_shaders)
            set_tests_properties(swapchain_metal PROPERTIES LABELS gpu ENVIRONMENT "${mtl_api}")
        endif()

        # RHI-010: the same tests on Slang's output. The shaders are
        # tests/gpu/shaders.slang through the library's own modules
        # (shaders/rhi/), compiled by the pinned slangc (study 008: 2026.19).
        # Set SLANGC or RHI_SLANGC to point at it; without it these lanes are
        # absent and the configure log says so.
        find_program(RHI_SLANGC slangc
            HINTS ENV SLANGC $ENV{HOME}/Developer/tools/slang-2026.19/bin
            DOC "slangc used to compile the GPU tests' Slang shaders")
        if(RHI_SLANGC)
            set(slang_metallib ${CMAKE_CURRENT_BINARY_DIR}/gpu_test_slang.metallib)
            # 39029: register() without a Vulkan binding is deliberate (Metal
            # slots; Vulkan uses push constants and Slang's descriptor array).
            set(slang_flags -I ${CMAKE_CURRENT_SOURCE_DIR}/shaders -I ${CMAKE_CURRENT_SOURCE_DIR}/extras/shaders -warnings-disable 39029)
            set(RHI_SLANG_DEFINES -DRHI_NO_FLOAT64)  # RHI-070: Metal has no doubles
            rhi_slang_metallib(${slang_metallib} ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/shaders.slang
                ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/bindless.slang ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/indirect.slang ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/raytracing.slang
                ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/pointers.slang)
            # RHI-031: the same shaders with bounds checks, for one lane.
            set(slang_checked ${CMAKE_CURRENT_BINARY_DIR}/gpu_test_slang_checked.metallib)
            set(RHI_SLANG_DEFINES -DRHI_CHECKED -DRHI_NO_FLOAT64)
            rhi_slang_metallib(${slang_checked} ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/shaders.slang
                ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/bindless.slang ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/indirect.slang ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/raytracing.slang
                ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/pointers.slang)
            unset(RHI_SLANG_DEFINES)
            add_custom_target(gpu_test_shaders_slang ALL DEPENDS ${slang_metallib} ${slang_checked})
            add_dependencies(gpu_test gpu_test_shaders_slang)
            add_test(NAME gpu_metal_slang_checked COMMAND gpu_test ${slang_checked} slang)
            set_tests_properties(gpu_metal_slang_checked PROPERTIES LABELS "gpu;slang"
                ENVIRONMENT "${mtl_api};RHI_CHECKED_SHADERS=1")
            # RHI-038: prepared count draws never split a pass; the one-step
            # calls do (which proves the trace sees a split).
            set(metal_passes ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/metal_passes.sh)
            add_test(NAME metal_prepare_no_split COMMAND sh ${metal_passes} none any
                     $<TARGET_FILE:gpu_test> ${slang_metallib} slang)
            set_tests_properties(metal_prepare_no_split PROPERTIES LABELS "gpu;slang"
                ENVIRONMENT "RHI_GPU_TESTS=testPrepareExecute,testMeshShaders")
            add_test(NAME metal_one_step_splits COMMAND sh ${metal_passes} some any $<TARGET_FILE:gpu_test> ${metallib})
            set_tests_properties(metal_one_step_splits PROPERTIES LABELS gpu ENVIRONMENT "RHI_GPU_TESTS=testIndirectCount")
            add_test(NAME gpu_metal_slang COMMAND gpu_test ${slang_metallib} slang)
            add_test(NAME gpu_metal_slang_api COMMAND gpu_test ${slang_metallib} slang)
            add_test(NAME gpu_metal_slang_shader COMMAND gpu_test ${slang_metallib} slang)
            set_tests_properties(gpu_metal_slang PROPERTIES LABELS "gpu;slang")
            set_tests_properties(gpu_metal_slang_api PROPERTIES LABELS "gpu;slang" ENVIRONMENT "${mtl_api}")
            set_tests_properties(gpu_metal_slang_shader PROPERTIES LABELS "gpu;slang"
                ENVIRONMENT "${mtl_api};MTL_SHADER_VALIDATION=1")
            # The same source must also produce valid SPIR-V (Slang validates
            # it), for the Vulkan backend RHI-009's lavapipe lane will run.
            add_test(NAME slang_spirv
                COMMAND ${RHI_SLANGC} ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/shaders.slang ${slang_flags}
                        -target spirv -o ${CMAKE_CURRENT_BINARY_DIR}/gpu_test_slang.spv)
            set_tests_properties(slang_spirv PROPERTIES LABELS "unit;slang")
            # Bindless on Vulkan is only correct with NonUniform where the index
            # can vary: the lit shader's divergent material fetch must carry it
            # (study 008: wrapped in a helper, the decoration silently vanishes).
            add_test(NAME slang_spirv_nonuniform
                COMMAND sh -c "'${RHI_SLANGC}' '${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/shaders.slang' -I '${CMAKE_CURRENT_SOURCE_DIR}/shaders' -I '${CMAKE_CURRENT_SOURCE_DIR}/extras/shaders' -warnings-disable 39029 -target spirv-asm -entry lit_fs -stage fragment -o - | grep -q 'OpDecorate.*NonUniform'")
            set_tests_properties(slang_spirv_nonuniform PROPERTIES LABELS "unit;slang")
        else()
            message(STATUS "librhi: slangc not found; the Slang GPU lanes (RHI-010) are not built")
        endif()

        if(TARGET rhi_present)  # RHI-063
            add_executable(window_triangles examples/window_triangles.mm)
            set_source_files_properties(examples/window_triangles.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
            target_link_libraries(window_triangles PRIVATE rhi_present "-framework AppKit" "-framework QuartzCore")
            add_dependencies(window_triangles gpu_test_shaders)
        endif()

    endif()

    # The GPU tests' entry points, one compiled module each (Vulkan's GPU-
    # assisted validation cannot instrument a module that mixes stages).
    set(gpu_entries fill:compute user_struct:compute user_layout:compute rq_hits:compute write_records:compute mip_box:compute dual_fs:fragment sampler_level:compute sampler_compare:compute view_load_2d:compute view_load_array:compute view_sample_cube:compute view_store:compute fmt_store_f:compute fmt_store_i:compute fmt_load_i:compute
        fmt_store_u:compute fmt_load_f:compute fmt_load_u:compute copy_words:compute append_ids:compute vis_max:compute vis_read:compute f64_mul:compute
                    mesh_low_ms:mesh mesh_rows_ts:amplification mesh_rows_ms:mesh hzb_reduce:compute hzb_flatten:compute
                    tri_vs:vertex quad_vs:vertex tri4_vs:vertex
                    tri_fs:fragment tex_fs:fragment buf_fs:fragment lit_fs:fragment
                    spec_fill:compute wave_sum:compute id_vs:vertex overread_ms:mesh image_rw_cs:compute
                    state_vs:vertex state_fs:fragment state2_fs:fragment inst_vs:vertex
                    ms_read:compute heaptri_vs:vertex slow_fs:fragment slow_shift:compute record_fs:fragment
                    perf_noop:compute)

    # The Vulkan GPU lanes: the same gpu_test on Slang's SPIR-V, with the
    # Khronos layer off, on (warnings fatal), and with GPU-assisted plus
    # synchronization validation. RHI_VULKAN_GPU_TESTS can narrow the tests
    # (the backend was built in stages); empty runs them all.
    if(RHI_BACKEND_VULKAN)
        # Empty: every test (stage 3 built the last of them).
        set(RHI_VULKAN_GPU_TESTS ""
            CACHE STRING "gpu_test tests the Vulkan backend runs (RHI_GPU_TESTS); empty means all" FORCE)
        set(RHI_GPU_SPIRV "" CACHE PATH "A directory of prebuilt <entry>.spv for the GPU tests, when slangc is not here")
        find_program(RHI_SLANGC slangc HINTS ENV SLANGC $ENV{HOME}/Developer/tools/slang-2026.19/bin)
        # One SPIR-V module per entry point: GPU-assisted validation cannot
        # instrument a module that mixes stages (found running the lanes).
        set(gpu_spirv "")
        if(RHI_SLANGC)
            set(gpu_spirv ${CMAKE_CURRENT_BINARY_DIR}/spirv)
            set(spv_outputs "")
            # Plus the pointer test (RHI-034): Vulkan and Metal only.
            foreach(e ${gpu_entries} walk_list:compute)
                string(REPLACE ":" ";" pair ${e})
                list(GET pair 0 entry)
                list(GET pair 1 stage)
                add_custom_command(
                    OUTPUT ${gpu_spirv}/${entry}.spv
                    COMMAND ${CMAKE_COMMAND} -E make_directory ${gpu_spirv}
                    COMMAND ${RHI_SLANGC} ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/shaders.slang
                            -I ${CMAKE_CURRENT_SOURCE_DIR}/shaders -I ${CMAKE_CURRENT_SOURCE_DIR}/extras/shaders -warnings-disable 39029 -target spirv
                            -entry ${entry} -stage ${stage} -fvk-use-entrypoint-name -o ${gpu_spirv}/${entry}.spv
                    DEPENDS tests/gpu/shaders.slang shaders/rhi/bindless.slang shaders/rhi/indirect.slang shaders/rhi/raytracing.slang
                            shaders/rhi/pointers.slang
                    COMMENT "Slang -> SPIR-V: ${entry}")
                list(APPEND spv_outputs ${gpu_spirv}/${entry}.spv)
            endforeach()
            # RHI-031: the same entries with bounds checks, for the checked lane.
            set(gpu_spirv_checked ${CMAKE_CURRENT_BINARY_DIR}/spirv-checked)
            foreach(e ${gpu_entries} walk_list:compute)
                string(REPLACE ":" ";" pair ${e})
                list(GET pair 0 entry)
                list(GET pair 1 stage)
                add_custom_command(
                    OUTPUT ${gpu_spirv_checked}/${entry}.spv
                    COMMAND ${CMAKE_COMMAND} -E make_directory ${gpu_spirv_checked}
                    COMMAND ${RHI_SLANGC} ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/shaders.slang
                            -I ${CMAKE_CURRENT_SOURCE_DIR}/shaders -I ${CMAKE_CURRENT_SOURCE_DIR}/extras/shaders -warnings-disable 39029 -target spirv -DRHI_CHECKED
                            -entry ${entry} -stage ${stage} -fvk-use-entrypoint-name -o ${gpu_spirv_checked}/${entry}.spv
                    DEPENDS tests/gpu/shaders.slang shaders/rhi/bindless.slang shaders/rhi/indirect.slang shaders/rhi/raytracing.slang
                            shaders/rhi/pointers.slang
                    COMMENT "Slang -> SPIR-V (checked): ${entry}")
                list(APPEND spv_outputs ${gpu_spirv_checked}/${entry}.spv)
            endforeach()
            add_custom_target(gpu_test_spirv ALL DEPENDS ${spv_outputs})
            # RHI-070: the float64 reader on Slang's real SPIR-V.
            add_test(NAME shader_reflect_spirv COMMAND shader_reflect_test ${gpu_spirv} spv)
            set_tests_properties(shader_reflect_spirv PROPERTIES LABELS "unit;slang")
        elseif(RHI_GPU_SPIRV)
            set(gpu_spirv ${RHI_GPU_SPIRV})
            if(EXISTS ${RHI_GPU_SPIRV}-checked)  # scripts/spirv-entries.sh makes both
                set(gpu_spirv_checked ${RHI_GPU_SPIRV}-checked)
            endif()
        endif()
        if(gpu_spirv)
            if(NOT TARGET gpu_test)
                add_executable(gpu_test tests/gpu/gpu_test.cpp)
                target_link_libraries(gpu_test PRIVATE rhi)
            endif()
            if(TARGET gpu_test_spirv)
                add_dependencies(gpu_test gpu_test_spirv)
            endif()
            # Commas are not CMake list separators: no escaping (escaping them
            # once made the filter match nothing, so every lane passed empty).
            # Implicit layers (Steam, OBS and other overlays a real PC has) off:
            # the lanes test this library on the driver, nothing injected.
            set(vk_only "RHI_GPU_TESTS=${RHI_VULKAN_GPU_TESTS};RHI_BACKEND=vulkan;VK_LOADER_LAYERS_DISABLE=~implicit~")
            add_test(NAME gpu_vulkan COMMAND gpu_test ${gpu_spirv} slang)
            add_test(NAME gpu_vulkan_api COMMAND gpu_test ${gpu_spirv} slang)
            add_test(NAME gpu_vulkan_sync COMMAND gpu_test ${gpu_spirv} slang)
            add_test(NAME gpu_vulkan_gpuav COMMAND gpu_test ${gpu_spirv} slang)
            set_tests_properties(gpu_vulkan PROPERTIES LABELS gpu ENVIRONMENT "${vk_only}")
            # RHI-036: recording on 16 threads while others create and destroy,
            # on this backend's own lock-free lookups (core validation on).
            add_test(NAME threading_vulkan COMMAND threading_test vulkan ${gpu_spirv})
            set_tests_properties(threading_vulkan PROPERTIES LABELS gpu TIMEOUT 600 ENVIRONMENT
                "RHI_BACKEND=vulkan;VK_LOADER_LAYERS_DISABLE=~implicit~;RHI_VULKAN_VALIDATION=1")
            # RHI-039: interop between two devices, then two processes.
            add_test(NAME interop_vulkan COMMAND interop_test vulkan)
            add_test(NAME interop_vulkan_process COMMAND interop_test vulkan process)
            set_tests_properties(interop_vulkan interop_vulkan_process PROPERTIES LABELS gpu TIMEOUT 120 ENVIRONMENT
                "VK_LOADER_LAYERS_DISABLE=~implicit~;RHI_VULKAN_VALIDATION=1")
            add_test(NAME native_interop_vulkan COMMAND native_interop_test vulkan)  # RHI-063
            set_tests_properties(native_interop_vulkan PROPERTIES LABELS gpu TIMEOUT 120 ENVIRONMENT
                "VK_LOADER_LAYERS_DISABLE=~implicit~;RHI_VULKAN_VALIDATION=sync")
            # RHI-039: this lane also flushes and invalidates as if no memory were
            # coherent, so core validation checks those ranges on any GPU.
            set_tests_properties(gpu_vulkan_api PROPERTIES LABELS gpu
                ENVIRONMENT "${vk_only};RHI_VULKAN_VALIDATION=1;RHI_VULKAN_HOST_NONCOHERENT=1")
            set_tests_properties(gpu_vulkan_sync PROPERTIES LABELS gpu ENVIRONMENT "${vk_only};RHI_VULKAN_VALIDATION=sync")
            # RHI-041: the optimal-layout path too, on drivers with unified
            # layouts (where it would otherwise never run), under sync validation.
            add_test(NAME gpu_vulkan_sync_optimal COMMAND gpu_test ${gpu_spirv} slang)
            set_tests_properties(gpu_vulkan_sync_optimal PROPERTIES LABELS gpu
                ENVIRONMENT "${vk_only};RHI_VULKAN_VALIDATION=sync;RHI_VULKAN_UNIFIED_LAYOUTS=0")
            # GPU-assisted validation alone (the layer's advice), descriptor
            # checks on: they need a 1.4 layer (Ubuntu 26.04's, the Vulkan SDK's;
            # 24.04's 1.3.275 misread the MUTABLE binding, design-api §4.6f).
            # Ray-tracing checks off: no ray tracing yet (G7), and the 1.4 layer
            # warns when they are requested without it.
            set(gpuav_env "${vk_only};RHI_VULKAN_VALIDATION=gpu;VK_KHRONOS_VALIDATION_GPUAV_VALIDATE_TRACE_RAY=false")
            set_tests_properties(gpu_vulkan_gpuav PROPERTIES LABELS gpu ENVIRONMENT "${gpuav_env}")
            # RHI-031: every test on bounds-checked shaders, plus the planted
            # over-reads, under GPU-assisted validation.
            if(gpu_spirv_checked)
                add_test(NAME gpu_vulkan_gpuav_checked COMMAND gpu_test ${gpu_spirv_checked} slang)
                set_tests_properties(gpu_vulkan_gpuav_checked PROPERTIES LABELS gpu
                    ENVIRONMENT "${gpuav_env};RHI_CHECKED_SHADERS=1")
            endif()
            # Presentation without a display: the headless window system
            # (VK_EXT_headless_surface), under the layer and under GPU-assisted
            # plus synchronization validation (acquire and present semaphores).
            if(TARGET rhi_present)  # RHI-063
                if(NOT TARGET swapchain_test)
                    add_executable(swapchain_test tests/gpu/swapchain_test.cpp)
                    target_link_libraries(swapchain_test PRIVATE rhi_present)
                    if(TARGET gpu_test_spirv)
                        add_dependencies(swapchain_test gpu_test_spirv)
                    endif()
                endif()
                add_test(NAME swapchain_vulkan_api COMMAND swapchain_test ${gpu_spirv})
                add_test(NAME swapchain_vulkan_sync COMMAND swapchain_test ${gpu_spirv})
                set_tests_properties(swapchain_vulkan_api PROPERTIES LABELS gpu ENVIRONMENT
                    "RHI_BACKEND=vulkan;VK_LOADER_LAYERS_DISABLE=~implicit~;RHI_VULKAN_VALIDATION=1")
                set_tests_properties(swapchain_vulkan_sync PROPERTIES LABELS gpu ENVIRONMENT
                    "RHI_BACKEND=vulkan;VK_LOADER_LAYERS_DISABLE=~implicit~;RHI_VULKAN_VALIDATION=sync")
            endif()
        else()
            message(STATUS "librhi: no slangc and no RHI_GPU_SPIRV; the Vulkan GPU lanes are not built")
        endif()
    endif()

    # The D3D12 GPU lanes: gpu_test on Slang's DXIL (Shader Model 6.6), with
    # no debug layer, the debug layer (warnings fatal), and GPU-based
    # validation. slangc needs dxcompiler.dll and dxil.dll (the Windows SDK's
    # bin directory) on PATH. RHI_D3D12_WARP runs them on WARP (CI).
    if(RHI_BACKEND_D3D12)
        set(RHI_D3D12_GPU_TESTS "" CACHE STRING "gpu_test tests the D3D12 backend runs (RHI_GPU_TESTS); empty means all")
        option(RHI_D3D12_WARP "Run the D3D12 GPU lanes on WARP" OFF)
        find_program(RHI_SLANGC slangc)
        if(RHI_SLANGC)
            set(gpu_dxil ${CMAKE_CURRENT_BINARY_DIR}/dxil)
            set(dxil_outputs "")
            foreach(e ${gpu_entries})
                string(REPLACE ":" ";" pair ${e})
                list(GET pair 0 entry)
                list(GET pair 1 stage)
                add_custom_command(
                    OUTPUT ${gpu_dxil}/${entry}.dxil
                    COMMAND ${CMAKE_COMMAND} -E make_directory ${gpu_dxil}
                    COMMAND ${RHI_SLANGC} ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/shaders.slang
                            -I ${CMAKE_CURRENT_SOURCE_DIR}/shaders -I ${CMAKE_CURRENT_SOURCE_DIR}/extras/shaders -warnings-disable 39029 -target dxil
                            -profile sm_6_6 -DRHI_NO_POINTERS -entry ${entry} -stage ${stage}
                            -o ${gpu_dxil}/${entry}.dxil
                    DEPENDS tests/gpu/shaders.slang shaders/rhi/bindless.slang shaders/rhi/indirect.slang shaders/rhi/raytracing.slang
                    COMMENT "Slang -> DXIL: ${entry}")
                list(APPEND dxil_outputs ${gpu_dxil}/${entry}.dxil)
            endforeach()
            # RHI-031: the same entries with bounds checks, for the checked lane.
            set(gpu_dxil_checked ${CMAKE_CURRENT_BINARY_DIR}/dxil-checked)
            foreach(e ${gpu_entries})
                string(REPLACE ":" ";" pair ${e})
                list(GET pair 0 entry)
                list(GET pair 1 stage)
                add_custom_command(
                    OUTPUT ${gpu_dxil_checked}/${entry}.dxil
                    COMMAND ${CMAKE_COMMAND} -E make_directory ${gpu_dxil_checked}
                    COMMAND ${RHI_SLANGC} ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/shaders.slang
                            -I ${CMAKE_CURRENT_SOURCE_DIR}/shaders -I ${CMAKE_CURRENT_SOURCE_DIR}/extras/shaders -warnings-disable 39029 -target dxil
                            -profile sm_6_6 -DRHI_NO_POINTERS -DRHI_CHECKED -entry ${entry} -stage ${stage}
                            -o ${gpu_dxil_checked}/${entry}.dxil
                    DEPENDS tests/gpu/shaders.slang shaders/rhi/bindless.slang shaders/rhi/indirect.slang shaders/rhi/raytracing.slang
                    COMMENT "Slang -> DXIL (checked): ${entry}")
                list(APPEND dxil_outputs ${gpu_dxil_checked}/${entry}.dxil)
            endforeach()
            add_custom_target(gpu_test_dxil ALL DEPENDS ${dxil_outputs})
            # RHI-070: the float64 reader on Slang's real DXIL.
            add_test(NAME shader_reflect_dxil COMMAND shader_reflect_test ${gpu_dxil} dxil)
            set_tests_properties(shader_reflect_dxil PROPERTIES LABELS "unit;slang")
            if(NOT TARGET gpu_test)
                add_executable(gpu_test tests/gpu/gpu_test.cpp)
                target_link_libraries(gpu_test PRIVATE rhi)
            endif()
            add_dependencies(gpu_test gpu_test_dxil)
            set(d3d_swapchain_tests "")
            if(TARGET rhi_present)  # RHI-063
                if(NOT TARGET swapchain_test)
                    add_executable(swapchain_test tests/gpu/swapchain_test.cpp)
                    target_link_libraries(swapchain_test PRIVATE rhi_present)
                endif()
                add_dependencies(swapchain_test gpu_test_dxil)
                set(d3d_swapchain_tests swapchain_d3d12_debug)
            endif()
            set(d3d_env "RHI_GPU_TESTS=${RHI_D3D12_GPU_TESTS};RHI_BACKEND=d3d12")
            if(RHI_D3D12_WARP)
                list(APPEND d3d_env "RHI_D3D12_ADAPTER=warp")
            endif()
            add_test(NAME gpu_d3d12 COMMAND gpu_test ${gpu_dxil} slang)
            add_test(NAME gpu_d3d12_debug COMMAND gpu_test ${gpu_dxil} slang)
            add_test(NAME gpu_d3d12_gbv COMMAND gpu_test ${gpu_dxil} slang)
            if(TARGET rhi_present)
                add_test(NAME swapchain_d3d12_debug COMMAND swapchain_test ${gpu_dxil})
            endif()
            set_tests_properties(gpu_d3d12 PROPERTIES LABELS gpu ENVIRONMENT "${d3d_env}")
            add_test(NAME threading_d3d12 COMMAND threading_test d3d12 ${gpu_dxil})  # RHI-036
            add_test(NAME interop_d3d12 COMMAND interop_test d3d12)  # RHI-039
            add_test(NAME interop_d3d12_process COMMAND interop_test d3d12 process)
            set_tests_properties(interop_d3d12 interop_d3d12_process PROPERTIES LABELS gpu TIMEOUT 120
                                 ENVIRONMENT "${d3d_env};RHI_D3D12_VALIDATION=1")
            add_test(NAME native_interop_d3d12 COMMAND native_interop_test d3d12)  # RHI-063
            set_tests_properties(native_interop_d3d12 PROPERTIES LABELS gpu TIMEOUT 120
                                 ENVIRONMENT "${d3d_env};RHI_D3D12_VALIDATION=1")
            set_tests_properties(threading_d3d12 PROPERTIES LABELS gpu TIMEOUT 600
                                 ENVIRONMENT "${d3d_env};RHI_D3D12_VALIDATION=1")
            set_tests_properties(gpu_d3d12_debug ${d3d_swapchain_tests} PROPERTIES LABELS gpu
                                 ENVIRONMENT "${d3d_env};RHI_D3D12_VALIDATION=1")
            # Under GPU-based validation WARP finishes each submission before
            # the CPU can look, so the two in-flight tests cannot create the
            # state they check; the other two lanes run them.
            # The two measurement tests (study 010, RHI-040) make extra devices
            # and hundreds of MB of buffers; under GBV's shadow resources that
            # ran the GTX 1660 out of memory once (2026-10-17). They measure
            # nothing under GBV, and ci.sh runs them on their own.
            # The live window demo (examples/window_demo.cpp): D3D12 and, with
            # the Vulkan backend, Vulkan, presenting to a real Win32 window.
            if(TARGET rhi_present)  # RHI-063
                add_executable(window_demo examples/window_demo.cpp)
                target_link_libraries(window_demo PRIVATE rhi_present user32)
                add_dependencies(window_demo gpu_test_dxil)
                if(TARGET gpu_test_spirv)
                    add_dependencies(window_demo gpu_test_spirv)
                endif()
            endif()
            set_tests_properties(gpu_d3d12_gbv PROPERTIES LABELS gpu ENVIRONMENT
                "${d3d_env};RHI_D3D12_VALIDATION=gpu;RHI_GPU_SKIP=testDeferredRetirement,testDestroyWhileInFlight,testArenaStudy,testCreateCost")
            # RHI-031: every test on bounds-checked shaders, plus the planted
            # over-reads, under GPU-based validation.
            add_test(NAME gpu_d3d12_gbv_checked COMMAND gpu_test ${gpu_dxil_checked} slang)
            set_tests_properties(gpu_d3d12_gbv_checked PROPERTIES LABELS gpu TIMEOUT 1200 ENVIRONMENT
                "${d3d_env};RHI_D3D12_VALIDATION=gpu;RHI_GPU_SKIP=testDeferredRetirement,testDestroyWhileInFlight,testArenaStudy,testCreateCost;RHI_CHECKED_SHADERS=1")
            # A hang is a failure with its output, never a stalled CI job.
            # WARP renders on the CPU: the busy tests take minutes there.
            set_tests_properties(gpu_d3d12 gpu_d3d12_debug gpu_d3d12_gbv ${d3d_swapchain_tests} PROPERTIES TIMEOUT 1200)
        else()
            message(STATUS "librhi: no slangc; the D3D12 GPU lanes are not built")
        endif()
    endif()

    # RHI-025: what librhi costs the CPU against each native API, in one
    # process (tests/perf/). Meaningful only in Release; labelled `perf`, so
    # the Debug lanes leave it alone and `scripts/ci.sh perf` runs it.
    set(perf_sources tests/perf/perf_cpu.cpp)
    if(RHI_BACKEND_METAL)
        list(APPEND perf_sources tests/perf/native_metal.mm)
    endif()
    if(RHI_BACKEND_VULKAN)
        list(APPEND perf_sources tests/perf/native_vulkan.cpp)
    endif()
    if(RHI_BACKEND_D3D12)
        list(APPEND perf_sources tests/perf/native_d3d12.cpp)
    endif()
    # RHI-025: the gate compares against Release baselines, so only a Release
# build is gated; a Debug build measures and reports.
    set(perf_gate "")
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        set(perf_gate --gate ${CMAKE_CURRENT_SOURCE_DIR}/tests/perf/baselines)
    endif()
    add_executable(perf_cpu ${perf_sources})
    target_link_libraries(perf_cpu PRIVATE rhi)
    # RHI-025: cycle probes along a call (src/common/probes.h), for the perf
    # investigation only; off in every gated build.
    option(RHI_PERF_PROBES "Compile the perf investigation's cycle probes into librhi and perf_cpu" OFF)
    if(RHI_PERF_PROBES)
        target_compile_definitions(rhi PRIVATE RHI_PERF_PROBES=1)
        target_compile_definitions(perf_cpu PRIVATE RHI_PERF_PROBES=1)
    endif()
    # RHI-025, measuring only: the C boundary's wrapper (guard) bypassed.
    option(RHI_ABLATE_GUARD "Measuring only: rhi C calls without their guard" OFF)
    if(RHI_ABLATE_GUARD)
        target_compile_definitions(rhi PRIVATE RHI_ABLATE_GUARD=1)
    endif()
    if(RHI_BACKEND_METAL)
        set_source_files_properties(tests/perf/native_metal.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_compile_definitions(perf_cpu PRIVATE RHI_PERF_METAL=1)
        target_link_libraries(perf_cpu PRIVATE "-framework Metal" "-framework Foundation")
        if(TARGET gpu_test_shaders_slang)
            add_dependencies(perf_cpu gpu_test_shaders_slang)
            add_test(NAME perf_cpu_metal COMMAND perf_cpu metal ${slang_metallib} --json perf_cpu_metal.json ${perf_gate})
            set_tests_properties(perf_cpu_metal PROPERTIES LABELS perf TIMEOUT 600 SKIP_RETURN_CODE 2)  # 2: no baseline for this device
        endif()
    endif()
    if(RHI_BACKEND_VULKAN)
        target_compile_definitions(perf_cpu PRIVATE RHI_PERF_VULKAN=1)
        target_link_libraries(perf_cpu PRIVATE Vulkan::Vulkan)
        if(NOT MSVC)
            set_source_files_properties(tests/perf/native_vulkan.cpp PROPERTIES COMPILE_OPTIONS
                                        "-Wno-missing-field-initializers")
        endif()
        if(TARGET gpu_test_spirv)
            add_dependencies(perf_cpu gpu_test_spirv)
        endif()
        if(gpu_spirv)
            add_test(NAME perf_cpu_vulkan COMMAND perf_cpu vulkan ${gpu_spirv} --json perf_cpu_vulkan.json ${perf_gate})
            set_tests_properties(perf_cpu_vulkan PROPERTIES LABELS perf TIMEOUT 600 SKIP_RETURN_CODE 2)  # 2: no baseline for this device
        endif()
    endif()
    if(RHI_BACKEND_D3D12)
        target_compile_definitions(perf_cpu PRIVATE RHI_PERF_D3D12=1)
        target_link_libraries(perf_cpu PRIVATE d3d12 dxgi dxguid)
        if(RHI_DIRECTX_HEADERS)
            target_include_directories(perf_cpu SYSTEM BEFORE PRIVATE ${RHI_DIRECTX_HEADERS}/include/directx
                                       ${RHI_DIRECTX_HEADERS}/include)
            target_compile_definitions(perf_cpu PRIVATE RHI_DIRECTX_HEADERS=1)
        endif()
        if(NOT MSVC)
            set_source_files_properties(tests/perf/native_d3d12.cpp PROPERTIES COMPILE_OPTIONS
                                        "-Wno-missing-field-initializers")
        endif()
        if(TARGET gpu_test_dxil)
            add_dependencies(perf_cpu gpu_test_dxil)
            add_test(NAME perf_cpu_d3d12 COMMAND perf_cpu d3d12 ${gpu_dxil} --json perf_cpu_d3d12.json ${perf_gate})
            set_tests_properties(perf_cpu_d3d12 PROPERTIES LABELS perf TIMEOUT 600 ENVIRONMENT "RHI_BACKEND=d3d12")
        endif()
    endif()

    # The Nanite-style example (examples/nanite/): its shaders for each built
    # backend, an offscreen program every GPU lane runs (a small grid, under
    # validation), and the window programs.
    set(nanite_entries nanite_clear:compute nanite_cull:compute nanite_args:compute nanite_cluster_ms:mesh
                       nanite_vis_fs:fragment nanite_shade_vs:vertex nanite_shade_fs:fragment
                       nanite_vis_fs_empty:fragment nanite_vis_fs_buffer:fragment nanite_vis_fs_none:fragment
                       nanite_cluster_ms_zero:mesh nanite_cluster_ms_noid:mesh nanite_cluster_ms_32:mesh
                       nanite_cluster_ms_attr:mesh)  # RHI-025: measuring variants
    set(nanite_src ${CMAKE_CURRENT_SOURCE_DIR}/examples/nanite/nanite.slang)
    set(nanite_deps examples/nanite/nanite.slang shaders/rhi/bindless.slang shaders/rhi/indirect.slang)
    add_executable(nanite_offscreen examples/nanite/main_offscreen.cpp)
    target_link_libraries(nanite_offscreen PRIVATE rhi)
    # RHI-024: the soak (scripts/ci.sh soak; an hour per backend by default).
    # RHI-018: cold against warm pipeline creation, one process each (scripts/ci.sh perf).
    add_executable(pipeline_cache_bench tests/perf/pipeline_cache_bench.cpp)
    target_link_libraries(pipeline_cache_bench PRIVATE rhi)
    add_executable(soak tests/soak/soak.cpp)
    target_link_libraries(soak PRIVATE rhi)
    if(WIN32)
        target_link_libraries(soak PRIVATE psapi)
    endif()
    set(nanite_outputs "")
    function(nanite_per_entry dir target ext extra)
        foreach(e ${nanite_entries})
            string(REPLACE ":" ";" pair ${e})
            list(GET pair 0 entry)
            list(GET pair 1 stage)
            add_custom_command(
                OUTPUT ${dir}/${entry}.${ext}
                COMMAND ${CMAKE_COMMAND} -E make_directory ${dir}
                COMMAND ${RHI_SLANGC} ${nanite_src} -I ${CMAKE_CURRENT_SOURCE_DIR}/shaders -I ${CMAKE_CURRENT_SOURCE_DIR}/extras/shaders -warnings-disable 39029
                        -target ${target} ${extra} -entry ${entry} -stage ${stage} -o ${dir}/${entry}.${ext}
                DEPENDS ${nanite_deps}
                COMMENT "Slang -> ${target}: ${entry}")
            list(APPEND nanite_outputs ${dir}/${entry}.${ext})
        endforeach()
        set(nanite_outputs ${nanite_outputs} PARENT_SCOPE)
    endfunction()
    if(RHI_SLANGC)
        if(RHI_BACKEND_METAL)
            set(nanite_metallib ${CMAKE_CURRENT_BINARY_DIR}/nanite.metallib)
            rhi_slang_metallib(${nanite_metallib} ${nanite_src} ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/bindless.slang
                ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/indirect.slang)
            list(APPEND nanite_outputs ${nanite_metallib})
            # RHI-031: the unmutated frame on bounds-checked shaders reports nothing.
            set(nanite_checked ${CMAKE_CURRENT_BINARY_DIR}/nanite_checked.metallib)
            set(RHI_SLANG_DEFINES -DRHI_CHECKED)
            rhi_slang_metallib(${nanite_checked} ${nanite_src} ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/bindless.slang
                ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/indirect.slang)
            unset(RHI_SLANG_DEFINES)
            list(APPEND nanite_outputs ${nanite_checked})
            add_test(NAME nanite_metal_checked COMMAND nanite_offscreen ${nanite_checked} --grid 8)
            set_tests_properties(nanite_metal_checked PROPERTIES LABELS gpu ENVIRONMENT "${mtl_api};RHI_BACKEND=metal")
            add_test(NAME nanite_metal_api COMMAND nanite_offscreen ${nanite_metallib} --grid 8)
            # Two passes a frame (visibility, shading), neither split (RHI-038).
            add_test(NAME nanite_metal_passes COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/metal_passes.sh none 8
                     $<TARGET_FILE:nanite_offscreen> ${nanite_metallib} --grid 8 --frames 4)
            set_tests_properties(nanite_metal_passes PROPERTIES LABELS gpu ENVIRONMENT "RHI_BACKEND=metal")
            set_tests_properties(nanite_metal_api PROPERTIES LABELS gpu ENVIRONMENT "${mtl_api};RHI_BACKEND=metal")
        endif()
        if(RHI_BACKEND_VULKAN)
            nanite_per_entry(${CMAKE_CURRENT_BINARY_DIR}/nanite-spirv spirv spv "-fvk-use-entrypoint-name")
            nanite_per_entry(${CMAKE_CURRENT_BINARY_DIR}/nanite-spirv-checked spirv spv "-fvk-use-entrypoint-name;-DRHI_CHECKED")
            add_test(NAME nanite_vulkan_checked COMMAND nanite_offscreen ${CMAKE_CURRENT_BINARY_DIR}/nanite-spirv-checked --grid 8)
            set_tests_properties(nanite_vulkan_checked PROPERTIES LABELS gpu ENVIRONMENT
                "RHI_BACKEND=vulkan;VK_LOADER_LAYERS_DISABLE=~implicit~;RHI_VULKAN_VALIDATION=1")
            foreach(v api sync gpuav)
                set(mode ${v})
                if(v STREQUAL api)
                    set(mode 1)
                elseif(v STREQUAL gpuav)
                    set(mode gpu)
                endif()
                add_test(NAME nanite_vulkan_${v} COMMAND nanite_offscreen ${CMAKE_CURRENT_BINARY_DIR}/nanite-spirv --grid 8)
                set_tests_properties(nanite_vulkan_${v} PROPERTIES LABELS gpu ENVIRONMENT
                    "RHI_BACKEND=vulkan;VK_LOADER_LAYERS_DISABLE=~implicit~;RHI_VULKAN_VALIDATION=${mode};VK_KHRONOS_VALIDATION_GPUAV_VALIDATE_TRACE_RAY=false")
            endforeach()
            # RHI-030: proof that GPU-AV still instruments the GPU-driven mesh
            # path. The probe build reads through an empty heap slot in the
            # mesh shader; the test passes only on GPU-AV's report of it.
            nanite_per_entry(${CMAKE_CURRENT_BINARY_DIR}/nanite-spirv-probe spirv spv
                             "-fvk-use-entrypoint-name;-DNANITE_GPUAV_PROBE")
            # The report aborts the program (validation is fatal), and CTest
            # fails a crashed test whatever its output: the shell turns the
            # abort into an exit, so only the report decides. Not on Windows,
            # whose lane skips GPU-AV for the Nanite frame (design-api §4.6l).
            if(NOT WIN32)
            add_test(NAME nanite_vulkan_gpuav_probe
                     COMMAND sh -c "\"$<TARGET_FILE:nanite_offscreen>\" \"${CMAKE_CURRENT_BINARY_DIR}/nanite-spirv-probe\" --grid 2 --frames 1; exit 0")
            set_tests_properties(nanite_vulkan_gpuav_probe PROPERTIES LABELS gpu
                PASS_REGULAR_EXPRESSION "Descriptor index 9[0-9]+ is uninitialized[^S]*Stage = MeshEXT"
                ENVIRONMENT "RHI_BACKEND=vulkan;VK_LOADER_LAYERS_DISABLE=~implicit~;RHI_VULKAN_VALIDATION=gpu;VK_KHRONOS_VALIDATION_GPUAV_VALIDATE_TRACE_RAY=false")
            endif()
        endif()
        if(RHI_BACKEND_D3D12)
            nanite_per_entry(${CMAKE_CURRENT_BINARY_DIR}/nanite-dxil dxil dxil "-profile;sm_6_6")
            nanite_per_entry(${CMAKE_CURRENT_BINARY_DIR}/nanite-dxil-checked dxil dxil "-profile;sm_6_6;-DRHI_CHECKED")
            add_test(NAME nanite_d3d12_gbv_checked COMMAND nanite_offscreen ${CMAKE_CURRENT_BINARY_DIR}/nanite-dxil-checked --grid 8)
            set(ncenv "RHI_BACKEND=d3d12;RHI_D3D12_VALIDATION=gpu")
            if(RHI_D3D12_WARP)
                string(APPEND ncenv ";RHI_D3D12_ADAPTER=warp")
            endif()
            set_tests_properties(nanite_d3d12_gbv_checked PROPERTIES LABELS gpu ENVIRONMENT "${ncenv}" TIMEOUT 1200)
            foreach(v debug gbv)
                set(mode 1)
                if(v STREQUAL gbv)
                    set(mode gpu)
                endif()
                add_test(NAME nanite_d3d12_${v} COMMAND nanite_offscreen ${CMAKE_CURRENT_BINARY_DIR}/nanite-dxil --grid 8)
                set(nenv "RHI_BACKEND=d3d12;RHI_D3D12_VALIDATION=${mode}")
                if(RHI_D3D12_WARP)
                    string(APPEND nenv ";RHI_D3D12_ADAPTER=warp")
                endif()
                set_tests_properties(nanite_d3d12_${v} PROPERTIES LABELS gpu ENVIRONMENT "${nenv}" TIMEOUT 1200)
            endforeach()
        endif()
        add_custom_target(nanite_shaders ALL DEPENDS ${nanite_outputs})
        add_dependencies(pipeline_cache_bench nanite_shaders)
        # RHI-057: where an idle device's memory goes (tools/footprint). On
        # every GPU lane: a tiny program on a 4,096-slot device holds at most
        # 32 MB of librhi's own memory (blocks + internal), validation on
        # (D3D12 takes 24: its arenas are per writing queue, RHI-040).
        add_executable(rhi_footprint tools/footprint/footprint.cpp)
        target_link_libraries(rhi_footprint PRIVATE rhi)
        foreach(be metal vulkan d3d12)
            string(TOUPPER ${be} BE)
            if(RHI_BACKEND_${BE})
                add_test(NAME footprint_${be} COMMAND rhi_footprint --max-resources 4096 --check-under 32)
                set_tests_properties(footprint_${be} PROPERTIES LABELS gpu ENVIRONMENT "RHI_BACKEND=${be}")
            endif()
        endforeach()

        # RHI-045: the CAD-style viewer, offscreen, as an acceptance test on
        # every GPU lane (a small grid under validation).
        set(cad_entries cad_vs:vertex cad_face_fs:fragment cad_edge_fs:fragment cad_cut_fs:fragment
                        cad_cap_vs:vertex cad_cap_fs:fragment cad_id_fs:fragment cad_wide_vs:vertex
                        cad_wide_fs:fragment cad_pick_cs:compute)
        set(cad_src ${CMAKE_CURRENT_SOURCE_DIR}/examples/cad_viewer/cad.slang)
        set(cad_deps examples/cad_viewer/cad.slang shaders/rhi/bindless.slang shaders/rhi/indirect.slang)
        add_executable(cad_viewer_offscreen examples/cad_viewer/main_offscreen.cpp)
        target_link_libraries(cad_viewer_offscreen PRIVATE rhi)
        set(cad_outputs "")
        function(cad_per_entry dir target ext extra)
            foreach(e ${cad_entries})
                string(REPLACE ":" ";" pair ${e})
                list(GET pair 0 entry)
                list(GET pair 1 stage)
                add_custom_command(
                    OUTPUT ${dir}/${entry}.${ext}
                    COMMAND ${CMAKE_COMMAND} -E make_directory ${dir}
                    COMMAND ${RHI_SLANGC} ${cad_src} -I ${CMAKE_CURRENT_SOURCE_DIR}/shaders -I ${CMAKE_CURRENT_SOURCE_DIR}/extras/shaders -warnings-disable 39029
                            -target ${target} ${extra} -entry ${entry} -stage ${stage} -o ${dir}/${entry}.${ext}
                    DEPENDS ${cad_deps}
                    COMMENT "Slang -> ${target}: ${entry}")
                list(APPEND cad_outputs ${dir}/${entry}.${ext})
            endforeach()
            set(cad_outputs ${cad_outputs} PARENT_SCOPE)
        endfunction()
        set(cad_small --grid 9 --segments 64 --frames 4)
        if(RHI_BACKEND_METAL)
            set(cad_metallib ${CMAKE_CURRENT_BINARY_DIR}/cad_viewer.metallib)
            rhi_slang_metallib(${cad_metallib} ${cad_src} ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/bindless.slang
                ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/indirect.slang)
            list(APPEND cad_outputs ${cad_metallib})
            add_test(NAME cad_viewer_metal_api COMMAND cad_viewer_offscreen ${cad_metallib} ${cad_small})
            set_tests_properties(cad_viewer_metal_api PROPERTIES LABELS gpu ENVIRONMENT "${mtl_api};RHI_BACKEND=metal")
        endif()
        if(RHI_BACKEND_VULKAN)
            cad_per_entry(${CMAKE_CURRENT_BINARY_DIR}/cad-spirv spirv spv "-fvk-use-entrypoint-name")
            foreach(v sync gpuav)
                set(mode ${v})
                if(v STREQUAL gpuav)
                    set(mode gpu)
                endif()
                add_test(NAME cad_viewer_vulkan_${v} COMMAND cad_viewer_offscreen ${CMAKE_CURRENT_BINARY_DIR}/cad-spirv ${cad_small})
                set_tests_properties(cad_viewer_vulkan_${v} PROPERTIES LABELS gpu ENVIRONMENT
                    "RHI_BACKEND=vulkan;VK_LOADER_LAYERS_DISABLE=~implicit~;RHI_VULKAN_VALIDATION=${mode};VK_KHRONOS_VALIDATION_GPUAV_VALIDATE_TRACE_RAY=false")
            endforeach()
        endif()
        if(RHI_BACKEND_D3D12)
            cad_per_entry(${CMAKE_CURRENT_BINARY_DIR}/cad-dxil dxil dxil "-profile;sm_6_6")
            add_test(NAME cad_viewer_d3d12_gbv COMMAND cad_viewer_offscreen ${CMAKE_CURRENT_BINARY_DIR}/cad-dxil ${cad_small})
            set(cenv "RHI_BACKEND=d3d12;RHI_D3D12_VALIDATION=gpu")
            if(RHI_D3D12_WARP)
                string(APPEND cenv ";RHI_D3D12_ADAPTER=warp")
            endif()
            set_tests_properties(cad_viewer_d3d12_gbv PROPERTIES LABELS gpu ENVIRONMENT "${cenv}" TIMEOUT 1200)
        endif()
        # RHI-046: the compute acceptance program, a 3D SPH fluid on three
        # queues with no render pass, on every GPU lane under its strictest
        # validation (a small fluid there; examples/compute_fluid/main.cpp).
        set(fluid_entries emit:compute prepare_live:compute clear_cells:compute histogram:compute scan_blocks:compute
                          add_block_sums:compute finish_scan:compute scatter:compute density:compute forces:compute
                          stats_clear:compute stats_partial:compute stats_final:compute stats_fastest:compute
                          splat_clear:compute splat:compute draw_args:compute)
        set(fluid_view_entries fluid_vs:vertex fluid_fs:fragment)  # view.slang, the window programs'
        set(fluid_src ${CMAKE_CURRENT_SOURCE_DIR}/examples/compute_fluid/sph.slang)
        set(fluid_view_src ${CMAKE_CURRENT_SOURCE_DIR}/examples/compute_fluid/view.slang)
        set(fluid_deps examples/compute_fluid/sph.slang examples/compute_fluid/view.slang shaders/rhi/bindless.slang
                       shaders/rhi/indirect.slang)
        add_executable(compute_fluid examples/compute_fluid/main.cpp)
        target_link_libraries(compute_fluid PRIVATE rhi)
        set(fluid_outputs "")
        function(fluid_per_entry dir target ext extra)
            foreach(e ${fluid_entries} ${fluid_view_entries})
                string(REPLACE ":" ";" pair ${e})
                list(GET pair 0 entry)
                list(GET pair 1 stage)
                set(src ${fluid_src})
                if(e IN_LIST fluid_view_entries)
                    set(src ${fluid_view_src})
                endif()
                add_custom_command(
                    OUTPUT ${dir}/${entry}.${ext}
                    COMMAND ${CMAKE_COMMAND} -E make_directory ${dir}
                    COMMAND ${RHI_SLANGC} ${src} -I ${CMAKE_CURRENT_SOURCE_DIR}/shaders -I ${CMAKE_CURRENT_SOURCE_DIR}/extras/shaders -warnings-disable 39029
                            -target ${target} ${extra} -entry ${entry} -stage ${stage} -o ${dir}/${entry}.${ext}
                    DEPENDS ${fluid_deps}
                    COMMENT "Slang -> ${target}: ${entry}")
                list(APPEND fluid_outputs ${dir}/${entry}.${ext})
            endforeach()
            set(fluid_outputs ${fluid_outputs} PARENT_SCOPE)
        endfunction()
        set(fluid_small --particles 16384 --emit 256 --steps 64 --check-every 24)
        if(RHI_BACKEND_METAL)
            set(fluid_metallib ${CMAKE_CURRENT_BINARY_DIR}/compute_fluid.metallib)
            rhi_slang_metallib(${fluid_metallib} ${fluid_src} ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/bindless.slang
                ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/indirect.slang)
            set(fluid_view_metallib ${CMAKE_CURRENT_BINARY_DIR}/fluid_view.metallib)
            rhi_slang_metallib(${fluid_view_metallib} ${fluid_view_src} ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/bindless.slang
                ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/indirect.slang)
            list(APPEND fluid_outputs ${fluid_metallib} ${fluid_view_metallib})
            add_test(NAME compute_fluid_metal_api COMMAND compute_fluid ${fluid_metallib} ${fluid_small})
            set_tests_properties(compute_fluid_metal_api PROPERTIES LABELS gpu ENVIRONMENT "${mtl_api};RHI_BACKEND=metal")
            add_test(NAME compute_fluid_metal_shader COMMAND compute_fluid ${fluid_metallib} ${fluid_small})
            set_tests_properties(compute_fluid_metal_shader PROPERTIES LABELS gpu ENVIRONMENT
                "${mtl_api};MTL_SHADER_VALIDATION=1;RHI_BACKEND=metal")
        endif()
        if(RHI_BACKEND_VULKAN)
            fluid_per_entry(${CMAKE_CURRENT_BINARY_DIR}/fluid-spirv spirv spv "-fvk-use-entrypoint-name")
            foreach(v sync gpuav)
                set(mode ${v})
                if(v STREQUAL gpuav)
                    set(mode gpu)
                endif()
                add_test(NAME compute_fluid_vulkan_${v} COMMAND compute_fluid ${CMAKE_CURRENT_BINARY_DIR}/fluid-spirv ${fluid_small})
                set_tests_properties(compute_fluid_vulkan_${v} PROPERTIES LABELS gpu ENVIRONMENT
                    "RHI_BACKEND=vulkan;VK_LOADER_LAYERS_DISABLE=~implicit~;RHI_VULKAN_VALIDATION=${mode}")
            endforeach()
        endif()
        if(RHI_BACKEND_D3D12)
            fluid_per_entry(${CMAKE_CURRENT_BINARY_DIR}/fluid-dxil dxil dxil "-profile;sm_6_6")
            add_test(NAME compute_fluid_d3d12_gbv COMMAND compute_fluid ${CMAKE_CURRENT_BINARY_DIR}/fluid-dxil ${fluid_small})
            set(fenv "RHI_BACKEND=d3d12;RHI_D3D12_VALIDATION=gpu")
            if(RHI_D3D12_WARP)
                string(APPEND fenv ";RHI_D3D12_ADAPTER=warp")
            endif()
            set_tests_properties(compute_fluid_d3d12_gbv PROPERTIES LABELS gpu ENVIRONMENT "${fenv}" TIMEOUT 1200)
        endif()
        add_custom_target(fluid_shaders ALL DEPENDS ${fluid_outputs})
        add_dependencies(compute_fluid fluid_shaders)

        # RHI-052: Life and Gray-Scott on storage textures, compute only,
        # checked against the CPU, on every GPU lane under its strictest
        # validation (examples/reaction_diffusion).
        set(rd_entries life_step:compute gray_scott:compute colorize:compute mip_box:compute show_vs:vertex show_fs:fragment)
        set(rd_src ${CMAKE_CURRENT_SOURCE_DIR}/examples/reaction_diffusion/rd.slang)
        set(rd_deps examples/reaction_diffusion/rd.slang shaders/rhi/bindless.slang shaders/rhi/indirect.slang
                    extras/shaders/rhi/mips.slang)
        add_executable(reaction_diffusion examples/reaction_diffusion/main.cpp)
        target_link_libraries(reaction_diffusion PRIVATE rhi)
        set(rd_outputs "")
        function(rd_per_entry dir target ext extra)
            foreach(e ${rd_entries})
                string(REPLACE ":" ";" pair ${e})
                list(GET pair 0 entry)
                list(GET pair 1 stage)
                add_custom_command(
                    OUTPUT ${dir}/${entry}.${ext}
                    COMMAND ${CMAKE_COMMAND} -E make_directory ${dir}
                    COMMAND ${RHI_SLANGC} ${rd_src} -I ${CMAKE_CURRENT_SOURCE_DIR}/shaders -I ${CMAKE_CURRENT_SOURCE_DIR}/extras/shaders -warnings-disable 39029
                            -target ${target} ${extra} -entry ${entry} -stage ${stage} -o ${dir}/${entry}.${ext}
                    DEPENDS ${rd_deps}
                    COMMENT "Slang -> ${target}: ${entry}")
                list(APPEND rd_outputs ${dir}/${entry}.${ext})
            endforeach()
            set(rd_outputs ${rd_outputs} PARENT_SCOPE)
        endfunction()
        set(rd_small --size 128 --steps 120)
        if(RHI_BACKEND_METAL)
            set(rd_metallib ${CMAKE_CURRENT_BINARY_DIR}/reaction_diffusion.metallib)
            rhi_slang_metallib(${rd_metallib} ${rd_src} ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/bindless.slang
                ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/indirect.slang ${CMAKE_CURRENT_SOURCE_DIR}/extras/shaders/rhi/mips.slang)
            list(APPEND rd_outputs ${rd_metallib})
            add_test(NAME reaction_diffusion_metal_api COMMAND reaction_diffusion ${rd_metallib} ${rd_small})
            set_tests_properties(reaction_diffusion_metal_api PROPERTIES LABELS gpu ENVIRONMENT "${mtl_api};RHI_BACKEND=metal")
            add_test(NAME reaction_diffusion_metal_shader COMMAND reaction_diffusion ${rd_metallib} ${rd_small})
            set_tests_properties(reaction_diffusion_metal_shader PROPERTIES LABELS gpu ENVIRONMENT
                "${mtl_api};MTL_SHADER_VALIDATION=1;RHI_BACKEND=metal")
        endif()
        if(RHI_BACKEND_VULKAN)
            rd_per_entry(${CMAKE_CURRENT_BINARY_DIR}/rd-spirv spirv spv "-fvk-use-entrypoint-name")
            foreach(v sync gpuav)
                set(mode ${v})
                if(v STREQUAL gpuav)
                    set(mode gpu)
                endif()
                add_test(NAME reaction_diffusion_vulkan_${v} COMMAND reaction_diffusion ${CMAKE_CURRENT_BINARY_DIR}/rd-spirv ${rd_small})
                set_tests_properties(reaction_diffusion_vulkan_${v} PROPERTIES LABELS gpu ENVIRONMENT
                    "RHI_BACKEND=vulkan;VK_LOADER_LAYERS_DISABLE=~implicit~;RHI_VULKAN_VALIDATION=${mode}")
            endforeach()
        endif()
        if(RHI_BACKEND_D3D12)
            rd_per_entry(${CMAKE_CURRENT_BINARY_DIR}/rd-dxil dxil dxil "-profile;sm_6_6")
            add_test(NAME reaction_diffusion_d3d12_gbv COMMAND reaction_diffusion ${CMAKE_CURRENT_BINARY_DIR}/rd-dxil ${rd_small})
            set(renv "RHI_BACKEND=d3d12;RHI_D3D12_VALIDATION=gpu")
            if(RHI_D3D12_WARP)
                string(APPEND renv ";RHI_D3D12_ADAPTER=warp")
            endif()
            set_tests_properties(reaction_diffusion_d3d12_gbv PROPERTIES LABELS gpu ENVIRONMENT "${renv}" TIMEOUT 1200)
        endif()
        # The examples' live windows (examples/common/window.h): one shell per
        # platform, linked into each <example>_window program.
        set(RHI_EXAMPLE_WINDOWS OFF)
        if(NOT TARGET rhi_present)  # RHI-063: no window without the present module
        elseif(RHI_BACKEND_METAL)
            add_library(example_window STATIC examples/common/window_mac.mm)
            set_source_files_properties(examples/common/window_mac.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
            target_link_libraries(example_window PUBLIC rhi_present rhi_extras "-framework AppKit" "-framework QuartzCore")
            set(RHI_EXAMPLE_WINDOWS ON)
        elseif(WIN32)
            add_library(example_window STATIC examples/common/window_win.cpp)
            target_link_libraries(example_window PUBLIC rhi_present rhi_extras user32)
            set(RHI_EXAMPLE_WINDOWS ON)
        elseif(RHI_BACKEND_VULKAN)
            find_library(RHI_XCB_LIB xcb)
            if(RHI_XCB_LIB)
                add_library(example_window STATIC examples/common/window_xcb.cpp)
                target_link_libraries(example_window PUBLIC rhi_present rhi_extras ${RHI_XCB_LIB})
                set(RHI_EXAMPLE_WINDOWS ON)
            endif()
        endif()

        add_custom_target(rd_shaders ALL DEPENDS ${rd_outputs})
        add_dependencies(reaction_diffusion rd_shaders)
        if(RHI_EXAMPLE_WINDOWS)
            add_executable(reaction_diffusion_window examples/reaction_diffusion/main_window.cpp)
            target_link_libraries(reaction_diffusion_window PRIVATE example_window)
            add_dependencies(reaction_diffusion_window rd_shaders)
        endif()

        # RHI-055: hydraulic erosion of a heightfield, then a grid mesh drawn
        # from the vertex index (examples/terrain), on every GPU lane.
        set(terrain_entries flow:compute update:compute normals:compute terrain_vs:vertex terrain_fs:fragment)
        set(terrain_src ${CMAKE_CURRENT_SOURCE_DIR}/examples/terrain/terrain.slang)
        set(terrain_deps examples/terrain/terrain.slang shaders/rhi/bindless.slang shaders/rhi/indirect.slang)
        add_executable(terrain examples/terrain/main.cpp)
        target_link_libraries(terrain PRIVATE rhi)
        set(terrain_outputs "")
        function(terrain_per_entry dir target ext extra)
            foreach(e ${terrain_entries})
                string(REPLACE ":" ";" pair ${e})
                list(GET pair 0 entry)
                list(GET pair 1 stage)
                add_custom_command(
                    OUTPUT ${dir}/${entry}.${ext}
                    COMMAND ${CMAKE_COMMAND} -E make_directory ${dir}
                    COMMAND ${RHI_SLANGC} ${terrain_src} -I ${CMAKE_CURRENT_SOURCE_DIR}/shaders -I ${CMAKE_CURRENT_SOURCE_DIR}/extras/shaders -warnings-disable 39029
                            -target ${target} ${extra} -entry ${entry} -stage ${stage} -o ${dir}/${entry}.${ext}
                    DEPENDS ${terrain_deps}
                    COMMENT "Slang -> ${target}: ${entry}")
                list(APPEND terrain_outputs ${dir}/${entry}.${ext})
            endforeach()
            set(terrain_outputs ${terrain_outputs} PARENT_SCOPE)
        endfunction()
        set(terrain_small --size 96 --iterations 150)
        if(RHI_BACKEND_METAL)
            set(terrain_metallib ${CMAKE_CURRENT_BINARY_DIR}/terrain.metallib)
            rhi_slang_metallib(${terrain_metallib} ${terrain_src} ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/bindless.slang
                ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/indirect.slang)
            list(APPEND terrain_outputs ${terrain_metallib})
            add_test(NAME terrain_metal_api COMMAND terrain ${terrain_metallib} ${terrain_small})
            set_tests_properties(terrain_metal_api PROPERTIES LABELS gpu ENVIRONMENT "${mtl_api};RHI_BACKEND=metal")
            add_test(NAME terrain_metal_shader COMMAND terrain ${terrain_metallib} ${terrain_small})
            set_tests_properties(terrain_metal_shader PROPERTIES LABELS gpu ENVIRONMENT
                "${mtl_api};MTL_SHADER_VALIDATION=1;RHI_BACKEND=metal")
        endif()
        if(RHI_BACKEND_VULKAN)
            terrain_per_entry(${CMAKE_CURRENT_BINARY_DIR}/terrain-spirv spirv spv "-fvk-use-entrypoint-name")
            foreach(v sync gpuav)
                set(mode ${v})
                if(v STREQUAL gpuav)
                    set(mode gpu)
                endif()
                add_test(NAME terrain_vulkan_${v} COMMAND terrain ${CMAKE_CURRENT_BINARY_DIR}/terrain-spirv ${terrain_small})
                set_tests_properties(terrain_vulkan_${v} PROPERTIES LABELS gpu ENVIRONMENT
                    "RHI_BACKEND=vulkan;VK_LOADER_LAYERS_DISABLE=~implicit~;RHI_VULKAN_VALIDATION=${mode}")
            endforeach()
        endif()
        if(RHI_BACKEND_D3D12)
            terrain_per_entry(${CMAKE_CURRENT_BINARY_DIR}/terrain-dxil dxil dxil "-profile;sm_6_6")
            add_test(NAME terrain_d3d12_gbv COMMAND terrain ${CMAKE_CURRENT_BINARY_DIR}/terrain-dxil ${terrain_small})
            set(tenv "RHI_BACKEND=d3d12;RHI_D3D12_VALIDATION=gpu")
            if(RHI_D3D12_WARP)
                string(APPEND tenv ";RHI_D3D12_ADAPTER=warp")
            endif()
            set_tests_properties(terrain_d3d12_gbv PROPERTIES LABELS gpu ENVIRONMENT "${tenv}" TIMEOUT 1200)
        endif()
        add_custom_target(terrain_shaders ALL DEPENDS ${terrain_outputs})
        add_dependencies(terrain terrain_shaders)
        if(RHI_EXAMPLE_WINDOWS)
            add_executable(terrain_window examples/terrain/main_window.cpp)
            target_link_libraries(terrain_window PRIVATE example_window)
            add_dependencies(terrain_window terrain_shaders)
        endif()

        # RHI-047: the sorting library (prefix sum, compaction, radix sort)
        # checked against the CPU on every GPU lane (examples/gpu_sort).
        set(sort_entries scan_blocks add_block_sums compact_flags compact_scatter radix_histogram radix_scatter)
        set(sort_src ${CMAKE_CURRENT_SOURCE_DIR}/examples/gpu_sort/sort.slang)
        set(sort_deps examples/gpu_sort/sort.slang shaders/rhi/bindless.slang shaders/rhi/indirect.slang)
        add_executable(gpu_sort examples/gpu_sort/main.cpp)
        target_link_libraries(gpu_sort PRIVATE rhi)
        set(sort_outputs "")
        # `dir` may be shared with another example's entries (N-body's).
        function(sort_per_entry dir target ext extra)
            foreach(entry ${sort_entries})
                add_custom_command(
                    OUTPUT ${dir}/${entry}.${ext}
                    COMMAND ${CMAKE_COMMAND} -E make_directory ${dir}
                    COMMAND ${RHI_SLANGC} ${sort_src} -I ${CMAKE_CURRENT_SOURCE_DIR}/shaders -I ${CMAKE_CURRENT_SOURCE_DIR}/extras/shaders -warnings-disable 39029
                            -target ${target} ${extra} -entry ${entry} -stage compute -o ${dir}/${entry}.${ext}
                    DEPENDS ${sort_deps}
                    COMMENT "Slang -> ${target}: ${entry}")
                list(APPEND sort_outputs ${dir}/${entry}.${ext})
            endforeach()
            set(sort_outputs ${sort_outputs} PARENT_SCOPE)
        endfunction()
        set(sort_small --max 262144)
        if(RHI_BACKEND_METAL)
            set(sort_metallib ${CMAKE_CURRENT_BINARY_DIR}/gpu_sort.metallib)
            rhi_slang_metallib(${sort_metallib} ${sort_src} ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/bindless.slang
                ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/indirect.slang)
            list(APPEND sort_outputs ${sort_metallib})
            add_test(NAME gpu_sort_metal_api COMMAND gpu_sort ${sort_metallib} ${sort_small})
            set_tests_properties(gpu_sort_metal_api PROPERTIES LABELS gpu ENVIRONMENT "${mtl_api};RHI_BACKEND=metal")
            add_test(NAME gpu_sort_metal_shader COMMAND gpu_sort ${sort_metallib} ${sort_small})
            set_tests_properties(gpu_sort_metal_shader PROPERTIES LABELS gpu ENVIRONMENT
                "${mtl_api};MTL_SHADER_VALIDATION=1;RHI_BACKEND=metal")
        endif()
        if(RHI_BACKEND_VULKAN)
            sort_per_entry(${CMAKE_CURRENT_BINARY_DIR}/sort-spirv spirv spv "-fvk-use-entrypoint-name")
            foreach(v sync gpuav)
                set(mode ${v})
                if(v STREQUAL gpuav)
                    set(mode gpu)
                endif()
                add_test(NAME gpu_sort_vulkan_${v} COMMAND gpu_sort ${CMAKE_CURRENT_BINARY_DIR}/sort-spirv ${sort_small})
                set_tests_properties(gpu_sort_vulkan_${v} PROPERTIES LABELS gpu ENVIRONMENT
                    "RHI_BACKEND=vulkan;VK_LOADER_LAYERS_DISABLE=~implicit~;RHI_VULKAN_VALIDATION=${mode}")
            endforeach()
        endif()
        if(RHI_BACKEND_D3D12)
            sort_per_entry(${CMAKE_CURRENT_BINARY_DIR}/sort-dxil dxil dxil "-profile;sm_6_6")
            add_test(NAME gpu_sort_d3d12_gbv COMMAND gpu_sort ${CMAKE_CURRENT_BINARY_DIR}/sort-dxil ${sort_small})
            set(senv "RHI_BACKEND=d3d12;RHI_D3D12_VALIDATION=gpu")
            if(RHI_D3D12_WARP)
                string(APPEND senv ";RHI_D3D12_ADAPTER=warp")
            endif()
            set_tests_properties(gpu_sort_d3d12_gbv PROPERTIES LABELS gpu ENVIRONMENT "${senv}" TIMEOUT 1200)
        endif()
        add_custom_target(sort_shaders ALL DEPENDS ${sort_outputs})
        add_dependencies(gpu_sort sort_shaders)

        # RHI-051: N-body gravity, boids sorted by cell (gpu_sort), GPU culling
        # into one instanced indirect draw (examples/nbody).
        set(nbody_entries gravity:compute boid_cells:compute cell_ranges:compute boid_step:compute cull:compute
                          draw_args:compute)
        set(nbody_draw_entries boid_vs:vertex boid_fs:fragment)
        set(nbody_src ${CMAKE_CURRENT_SOURCE_DIR}/examples/nbody/nbody.slang)
        set(nbody_draw_src ${CMAKE_CURRENT_SOURCE_DIR}/examples/nbody/nbody_draw.slang)
        set(nbody_deps examples/nbody/nbody.slang examples/nbody/nbody_draw.slang shaders/rhi/bindless.slang
                       shaders/rhi/indirect.slang)
        add_executable(nbody examples/nbody/main.cpp)
        target_link_libraries(nbody PRIVATE rhi)
        set(nbody_outputs "")
        function(nbody_per_entry dir target ext extra)
            foreach(e ${nbody_entries} ${nbody_draw_entries})
                string(REPLACE ":" ";" pair ${e})
                list(GET pair 0 entry)
                list(GET pair 1 stage)
                set(src ${nbody_src})
                if(e IN_LIST nbody_draw_entries)
                    set(src ${nbody_draw_src})
                endif()
                add_custom_command(
                    OUTPUT ${dir}/${entry}.${ext}
                    COMMAND ${CMAKE_COMMAND} -E make_directory ${dir}
                    COMMAND ${RHI_SLANGC} ${src} -I ${CMAKE_CURRENT_SOURCE_DIR}/shaders -I ${CMAKE_CURRENT_SOURCE_DIR}/extras/shaders -warnings-disable 39029
                            -target ${target} ${extra} -entry ${entry} -stage ${stage} -o ${dir}/${entry}.${ext}
                    DEPENDS ${nbody_deps}
                    COMMENT "Slang -> ${target}: ${entry}")
                list(APPEND nbody_outputs ${dir}/${entry}.${ext})
            endforeach()
            set(nbody_outputs ${nbody_outputs} PARENT_SCOPE)
        endfunction()
        set(nbody_small --bodies 2048 --boids 8192 --steps 3)
        if(RHI_BACKEND_METAL)
            set(nbody_metallib ${CMAKE_CURRENT_BINARY_DIR}/nbody.metallib)
            set(nbody_draw_metallib ${CMAKE_CURRENT_BINARY_DIR}/nbody_draw.metallib)
            rhi_slang_metallib(${nbody_metallib} ${nbody_src} ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/bindless.slang
                ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/indirect.slang)
            rhi_slang_metallib(${nbody_draw_metallib} ${nbody_draw_src} ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/bindless.slang
                ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/indirect.slang)
            list(APPEND nbody_outputs ${nbody_metallib} ${nbody_draw_metallib})
            foreach(lane api shader)
                add_test(NAME nbody_metal_${lane} COMMAND nbody ${nbody_metallib} ${nbody_draw_metallib} ${sort_metallib} ${nbody_small})
            endforeach()
            set_tests_properties(nbody_metal_api PROPERTIES LABELS gpu ENVIRONMENT "${mtl_api};RHI_BACKEND=metal")
            set_tests_properties(nbody_metal_shader PROPERTIES LABELS gpu ENVIRONMENT
                "${mtl_api};MTL_SHADER_VALIDATION=1;RHI_BACKEND=metal")
        endif()
        if(RHI_BACKEND_VULKAN)
            nbody_per_entry(${CMAKE_CURRENT_BINARY_DIR}/nbody-spirv spirv spv "-fvk-use-entrypoint-name")
            sort_per_entry(${CMAKE_CURRENT_BINARY_DIR}/nbody-spirv spirv spv "-fvk-use-entrypoint-name")
            list(APPEND nbody_outputs ${sort_outputs})
            foreach(v sync gpuav)
                set(mode ${v})
                if(v STREQUAL gpuav)
                    set(mode gpu)
                endif()
                add_test(NAME nbody_vulkan_${v} COMMAND nbody ${CMAKE_CURRENT_BINARY_DIR}/nbody-spirv ${nbody_small})
                set_tests_properties(nbody_vulkan_${v} PROPERTIES LABELS gpu ENVIRONMENT
                    "RHI_BACKEND=vulkan;VK_LOADER_LAYERS_DISABLE=~implicit~;RHI_VULKAN_VALIDATION=${mode}")
            endforeach()
        endif()
        if(RHI_BACKEND_D3D12)
            nbody_per_entry(${CMAKE_CURRENT_BINARY_DIR}/nbody-dxil dxil dxil "-profile;sm_6_6")
            sort_per_entry(${CMAKE_CURRENT_BINARY_DIR}/nbody-dxil dxil dxil "-profile;sm_6_6")
            list(APPEND nbody_outputs ${sort_outputs})
            add_test(NAME nbody_d3d12_gbv COMMAND nbody ${CMAKE_CURRENT_BINARY_DIR}/nbody-dxil ${nbody_small})
            set(nenv "RHI_BACKEND=d3d12;RHI_D3D12_VALIDATION=gpu")
            if(RHI_D3D12_WARP)
                string(APPEND nenv ";RHI_D3D12_ADAPTER=warp")
            endif()
            set_tests_properties(nbody_d3d12_gbv PROPERTIES LABELS gpu ENVIRONMENT "${nenv}" TIMEOUT 1200)
        endif()
        add_custom_target(nbody_shaders ALL DEPENDS ${nbody_outputs})
        add_dependencies(nbody nbody_shaders sort_shaders)
        # A self-checking example on every GPU lane, and its live window:
        #   rhi_example(<name> SOURCE <file.slang> ENTRIES <entry:stage>... [USES_SORT] [ARGS <test args>...])
        # builds examples/<name>/main.cpp (the checks; tests <name>_<lane>) and,
        # with a window shell, examples/<name>/main_window.cpp (<name>_window).
        # USES_SORT: examples/gpu_sort's kernels too (a second metallib on Metal,
        # the same directory elsewhere).
        function(rhi_example name)
            cmake_parse_arguments(EX "USES_SORT" "SOURCE" "ENTRIES;ARGS" ${ARGN})
            set(src ${CMAKE_CURRENT_SOURCE_DIR}/examples/${name}/${EX_SOURCE})
            set(deps ${src} ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/bindless.slang
                     ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/indirect.slang)
            add_executable(${name} examples/${name}/main.cpp)
            target_link_libraries(${name} PRIVATE rhi rhi_extras)  # examples may use the extras (axiom 7)
            set(outputs "")
            set(shaderArgs "")
            if(RHI_BACKEND_METAL)
                set(lib ${CMAKE_CURRENT_BINARY_DIR}/${name}.metallib)
                rhi_slang_metallib(${lib} ${src} ${deps})
                list(APPEND outputs ${lib})
                set(shaderArgs ${lib})
                if(EX_USES_SORT)
                    list(APPEND shaderArgs ${CMAKE_CURRENT_BINARY_DIR}/gpu_sort.metallib)
                endif()
                foreach(lane api shader)
                    add_test(NAME ${name}_metal_${lane} COMMAND ${name} ${shaderArgs} ${EX_ARGS})
                endforeach()
                set_tests_properties(${name}_metal_api PROPERTIES LABELS gpu ENVIRONMENT "${mtl_api};RHI_BACKEND=metal")
                set_tests_properties(${name}_metal_shader PROPERTIES LABELS gpu ENVIRONMENT
                    "${mtl_api};MTL_SHADER_VALIDATION=1;RHI_BACKEND=metal")
            endif()
            foreach(api vulkan d3d12)
                if(api STREQUAL vulkan AND NOT RHI_BACKEND_VULKAN)
                    continue()
                endif()
                if(api STREQUAL d3d12 AND NOT RHI_BACKEND_D3D12)
                    continue()
                endif()
                if(api STREQUAL vulkan)
                    set(dir ${CMAKE_CURRENT_BINARY_DIR}/${name}-spirv)
                    set(target spirv)
                    set(ext spv)
                    set(extra -fvk-use-entrypoint-name)
                else()
                    set(dir ${CMAKE_CURRENT_BINARY_DIR}/${name}-dxil)
                    set(target dxil)
                    set(ext dxil)
                    set(extra -profile sm_6_6)
                endif()
                set(all ${EX_ENTRIES})
                if(EX_USES_SORT)
                    foreach(e ${sort_entries})
                        list(APPEND all "SORT:${e}:compute")
                    endforeach()
                endif()
                foreach(e ${all})
                    string(REPLACE ":" ";" parts ${e})
                    list(LENGTH parts n)
                    set(esrc ${src})
                    if(n EQUAL 3)
                        list(GET parts 1 entry)
                        list(GET parts 2 stage)
                        set(esrc ${sort_src})
                    else()
                        list(GET parts 0 entry)
                        list(GET parts 1 stage)
                    endif()
                    add_custom_command(
                        OUTPUT ${dir}/${entry}.${ext}
                        COMMAND ${CMAKE_COMMAND} -E make_directory ${dir}
                        COMMAND ${RHI_SLANGC} ${esrc} -I ${CMAKE_CURRENT_SOURCE_DIR}/shaders -I ${CMAKE_CURRENT_SOURCE_DIR}/extras/shaders -warnings-disable 39029
                                -target ${target} ${extra} -entry ${entry} -stage ${stage} -o ${dir}/${entry}.${ext}
                        DEPENDS ${deps} ${sort_src}
                        COMMENT "Slang -> ${target}: ${entry}")
                    list(APPEND outputs ${dir}/${entry}.${ext})
                endforeach()
                if(api STREQUAL vulkan)
                    foreach(v sync gpuav)
                        set(mode ${v})
                        if(v STREQUAL gpuav)
                            set(mode gpu)
                        endif()
                        add_test(NAME ${name}_vulkan_${v} COMMAND ${name} ${dir} ${EX_ARGS})
                        set_tests_properties(${name}_vulkan_${v} PROPERTIES LABELS gpu ENVIRONMENT
                            "RHI_BACKEND=vulkan;VK_LOADER_LAYERS_DISABLE=~implicit~;RHI_VULKAN_VALIDATION=${mode}")
                    endforeach()
                else()
                    add_test(NAME ${name}_d3d12_gbv COMMAND ${name} ${dir} ${EX_ARGS})
                    set(env "RHI_BACKEND=d3d12;RHI_D3D12_VALIDATION=gpu")
                    if(RHI_D3D12_WARP)
                        string(APPEND env ";RHI_D3D12_ADAPTER=warp")
                    endif()
                    set_tests_properties(${name}_d3d12_gbv PROPERTIES LABELS gpu ENVIRONMENT "${env}" TIMEOUT 1200)
                endif()
            endforeach()
            add_custom_target(${name}_shaders ALL DEPENDS ${outputs})
            add_dependencies(${name} ${name}_shaders)
            if(EX_USES_SORT)
                add_dependencies(${name} sort_shaders)
            endif()
            if(RHI_EXAMPLE_WINDOWS AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/examples/${name}/main_window.cpp)
                add_executable(${name}_window examples/${name}/main_window.cpp)
                target_link_libraries(${name}_window PRIVATE example_window)
                add_dependencies(${name}_window ${name}_shaders)
                if(EX_USES_SORT)
                    add_dependencies(${name}_window sort_shaders)
                endif()
            endif()
        endfunction()

        rhi_example(particles SOURCE particles.slang USES_SORT
            ENTRIES emit:compute emit_count:compute integrate:compute compact:compute keys:compute draw_args:compute
                    spark_vs:vertex spark_fs:fragment
            ARGS --frames 120 --emit 1024 --capacity 131072)
        rhi_example(cloth SOURCE cloth.slang
            ENTRIES predict:compute solve:compute finalize:compute cloth_vs:vertex cloth_fs:fragment
                    sphere_vs:vertex sphere_fs:fragment
            ARGS --grid 32 --frames 45)
        rhi_example(sdf SOURCE sdf.slang
            ENTRIES sdf_vs:vertex sdf_fs:fragment pick:compute
            ARGS --width 320 --height 200 --frames 8)
        rhi_example(splats SOURCE splats.slang USES_SORT
            ENTRIES project:compute draw_args:compute splat_vs:vertex splat_fs:fragment tile_total:compute
                    tile_fill:compute tile_ranges:compute tile_raster:compute
            ARGS --splats 4096 --width 320 --height 200)

        if(RHI_EXAMPLE_WINDOWS)
            add_executable(nbody_window examples/nbody/main_window.cpp)
            target_link_libraries(nbody_window PRIVATE example_window)
            add_dependencies(nbody_window nbody_shaders sort_shaders)
        endif()
        # The fluid live, in a window: macOS (Metal), Windows (D3D12, Vulkan),
        # Linux (Vulkan through XCB, where libxcb is found).
        if(NOT TARGET rhi_present)  # RHI-063: no window without the present module
        elseif(RHI_BACKEND_METAL)
            add_executable(fluid examples/compute_fluid/main_mac.mm)
            set_source_files_properties(examples/compute_fluid/main_mac.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
            target_link_libraries(fluid PRIVATE rhi_present "-framework AppKit" "-framework QuartzCore")
            add_dependencies(fluid fluid_shaders)
        elseif(WIN32)
            add_executable(fluid examples/compute_fluid/main_win.cpp)
            target_link_libraries(fluid PRIVATE rhi_present user32)
            add_dependencies(fluid fluid_shaders)
        elseif(RHI_BACKEND_VULKAN)
            find_library(RHI_XCB xcb)
            if(RHI_XCB)
                add_executable(fluid examples/compute_fluid/main_xcb.cpp)
                target_link_libraries(fluid PRIVATE rhi_present ${RHI_XCB})
                add_dependencies(fluid fluid_shaders)
            endif()
        endif()

        add_custom_target(cad_shaders ALL DEPENDS ${cad_outputs})
        add_dependencies(cad_viewer_offscreen cad_shaders)
        add_dependencies(nanite_offscreen nanite_shaders)
        # The window programs: Metal on macOS, D3D12 and Vulkan on Windows.
        if(NOT TARGET rhi_present)  # RHI-063: no window without the present module
        elseif(RHI_BACKEND_METAL)
            add_executable(nanite examples/nanite/main_mac.mm)
            set_source_files_properties(examples/nanite/main_mac.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
            target_link_libraries(nanite PRIVATE rhi_present "-framework AppKit" "-framework QuartzCore")
            add_dependencies(nanite nanite_shaders)
        elseif(WIN32)
            add_executable(nanite examples/nanite/main_win.cpp)
            target_link_libraries(nanite PRIVATE rhi_present user32)
            add_dependencies(nanite nanite_shaders)
        endif()
    endif()

    # rhi_drawId() is for vertex, mesh and task shaders on every target: a
    # vertex shader using it compiles, a fragment shader using it must not.
    if(RHI_SLANGC)
        set(drawid_src ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/drawid_stage.slang)
        set(drawid_flags "-I '${CMAKE_CURRENT_SOURCE_DIR}/shaders' -I '${CMAKE_CURRENT_SOURCE_DIR}/extras/shaders' -warnings-disable 39029")
        set(drawid_out ${CMAKE_CURRENT_BINARY_DIR}/drawid_stage)
        add_test(NAME slang_drawid_stage COMMAND sh -c
            "for t in spirv metal; do '${RHI_SLANGC}' '${drawid_src}' ${drawid_flags} -target $t -entry good -stage vertex -o '${drawid_out}.good.'$t || exit 1; if '${RHI_SLANGC}' '${drawid_src}' ${drawid_flags} -target $t -entry bad -stage fragment -o '${drawid_out}.bad.'$t 2>/dev/null; then echo \"$t: a fragment shader compiled with rhi_drawId()\"; exit 1; fi; done")
        set_tests_properties(slang_drawid_stage PROPERTIES LABELS "unit;slang")
    endif()
endif()

# Axiom 7: the programs that use librhi's extras (GPU timing, the mip recipe)
# link them; librhi itself does not.
foreach(t compute_fluid fluid gpu_sort nbody nbody_window reaction_diffusion reaction_diffusion_window
          terrain terrain_window gpu_test)
    if(TARGET ${t})
        target_link_libraries(${t} PRIVATE rhi_extras)
    endif()
endforeach()

# RHI-017: losing the device for real, and what librhi reports about it
# (tests/fault). Metal's runs with the GPU tests (its failure is injected). On Windows a fault or a hang makes the OS
# reset the GPU (TDR), which other programs on the machine see: those run
# only in the `device-fault` lane (ctest -L fault), when asked.
if(RHI_BUILD_TESTS AND RHI_SLANGC)
    add_executable(device_fault_test tests/fault/device_fault_test.cpp)
    target_link_libraries(device_fault_test PRIVATE rhi)
    target_include_directories(device_fault_test PRIVATE tests)
    if(RHI_BACKEND_VULKAN)  # the driver's own word after the loss (printed)
        target_compile_definitions(device_fault_test PRIVATE RHI_TEST_VULKAN=1)
        target_link_libraries(device_fault_test PRIVATE Vulkan::Headers)
    endif()
    set(fault_src ${CMAKE_CURRENT_SOURCE_DIR}/tests/fault/device_fault.slang)
    set(fault_deps ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/bindless.slang ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/indirect.slang
                   ${CMAKE_CURRENT_SOURCE_DIR}/shaders/rhi/pointers.slang)
    set(fault_flags -I ${CMAKE_CURRENT_SOURCE_DIR}/shaders -I ${CMAKE_CURRENT_SOURCE_DIR}/extras/shaders -warnings-disable 39029)
    set(fault_outputs "")
    if(RHI_BACKEND_METAL)
        set(fault_metallib ${CMAKE_CURRENT_BINARY_DIR}/device_fault.metallib)
        rhi_slang_metallib(${fault_metallib} ${fault_src} ${fault_deps})
        list(APPEND fault_outputs ${fault_metallib})
        # The M4 Pro drops a wild write without an error and never times out
        # a spinning dispatch (measured: 90 s), so the GPU's failure is
        # injected at the commit's report; the rest of the path is real.
        add_test(NAME device_fault_metal COMMAND device_fault_test metal ${fault_metallib} fault)
        set_tests_properties(device_fault_metal PROPERTIES LABELS "gpu;fault" TIMEOUT 120
                             ENVIRONMENT "RHI_INJECT_FAILURE=commit.gpu")
    endif()
    if(RHI_BACKEND_VULKAN)
        set(fault_spirv ${CMAKE_CURRENT_BINARY_DIR}/fault-spirv)
        foreach(entry fault_write hang_spin)
            add_custom_command(OUTPUT ${fault_spirv}/${entry}.spv
                COMMAND ${CMAKE_COMMAND} -E make_directory ${fault_spirv}
                COMMAND ${RHI_SLANGC} ${fault_src} ${fault_flags} -target spirv -entry ${entry} -stage compute
                        -fvk-use-entrypoint-name -o ${fault_spirv}/${entry}.spv
                DEPENDS ${fault_src} ${fault_deps} COMMENT "Slang -> SPIR-V: ${entry}")
            list(APPEND fault_outputs ${fault_spirv}/${entry}.spv)
        endforeach()
        add_test(NAME device_fault_vulkan_fault COMMAND device_fault_test vulkan ${fault_spirv} fault)
        add_test(NAME device_fault_vulkan_hang COMMAND device_fault_test vulkan ${fault_spirv} hang)
        set_tests_properties(device_fault_vulkan_fault device_fault_vulkan_hang PROPERTIES LABELS fault TIMEOUT 300)
    endif()
    if(RHI_BACKEND_D3D12)
        set(fault_dxil ${CMAKE_CURRENT_BINARY_DIR}/fault-dxil)
        add_custom_command(OUTPUT ${fault_dxil}/hang_spin.dxil
            COMMAND ${CMAKE_COMMAND} -E make_directory ${fault_dxil}
            COMMAND ${RHI_SLANGC} ${fault_src} ${fault_flags} -target dxil -profile sm_6_6 -DRHI_NO_POINTERS
                    -entry hang_spin -stage compute -o ${fault_dxil}/hang_spin.dxil
            DEPENDS ${fault_src} ${fault_deps} COMMENT "Slang -> DXIL: hang_spin")
        list(APPEND fault_outputs ${fault_dxil}/hang_spin.dxil)
        add_test(NAME device_fault_d3d12_hang COMMAND device_fault_test d3d12 ${fault_dxil} hang)
        set_tests_properties(device_fault_d3d12_hang PROPERTIES LABELS fault TIMEOUT 300)
    endif()
    add_custom_target(device_fault_shaders ALL DEPENDS ${fault_outputs})
    add_dependencies(device_fault_test device_fault_shaders)
endif()
