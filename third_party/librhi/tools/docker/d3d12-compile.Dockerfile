# SPDX-License-Identifier: MIT OR Apache-2.0
# Copyright (c) 2026 Venu Gopal
# Compiles the D3D12 backend for Windows on any machine with Docker: MinGW-w64
# (Ubuntu 24.04's, posix threads) with Microsoft's DirectX-Headers, pinned. It
# only COMPILES: D3D12 runs on Windows alone, so the backend's tests run in CI
# (lane-d3d12, WARP). This catches the compile errors before a CI round does.
#
#   docker build -t librhi-d3d12 -f tools/docker/d3d12-compile.Dockerfile tools/docker
#   docker run --rm -v "$PWD":/src -w /src librhi-d3d12 \
#     cmake -S . -B build-mingw -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64.cmake
#   docker run --rm -v "$PWD":/src -w /src librhi-d3d12 cmake --build build-mingw
FROM ubuntu:24.04
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        cmake ninja-build git ca-certificates g++-mingw-w64-x86-64-posix \
    && rm -rf /var/lib/apt/lists/*
# The headers' d3d12.h is newer than MinGW's (Enhanced Barriers, SM 6.6).
RUN git clone --depth 1 --branch v1.619.5 https://github.com/microsoft/DirectX-Headers.git /opt/DirectX-Headers
ENV DIRECTX_HEADERS=/opt/DirectX-Headers
