# SPDX-License-Identifier: MIT OR Apache-2.0
# Copyright (c) 2026 Venu Gopal
# Cross-compiles for Windows with MinGW-w64 (tools/docker/d3d12-compile.Dockerfile):
# a compile check for the D3D12 backend on a machine without Windows. The
# DirectX-Headers' d3d12.h (newer than MinGW's) comes first, as system headers
# so their own warnings are not ours.
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(CMAKE_C_COMPILER x86_64-w64-mingw32-gcc-posix)
set(CMAKE_CXX_COMPILER x86_64-w64-mingw32-g++-posix)
set(CMAKE_RC_COMPILER x86_64-w64-mingw32-windres)
set(CMAKE_FIND_ROOT_PATH /usr/x86_64-w64-mingw32)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
if(DEFINED ENV{DIRECTX_HEADERS})
    set(RHI_DIRECTX_HEADERS $ENV{DIRECTX_HEADERS} CACHE PATH "Microsoft DirectX-Headers checkout")
endif()
