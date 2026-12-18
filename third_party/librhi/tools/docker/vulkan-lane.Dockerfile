# SPDX-License-Identifier: MIT OR Apache-2.0
# Copyright (c) 2026 Venu Gopal
# The CI Vulkan lane (lane-vulkan) on any machine with Docker: Ubuntu 26.04
# (validation layer 1.4.341: its GPU-assisted descriptor checks work here),
# Mesa's lavapipe (a CPU Vulkan driver), the Khronos validation layers and
# glslang. On a Mac this is the only way to run the Vulkan backend locally.
#
#   docker build -t librhi-vulkan -f tools/docker/vulkan-lane.Dockerfile tools/docker
#   docker run --rm -v "$PWD":/src -w /src librhi-vulkan bash scripts/ci.sh lane-vulkan
FROM ubuntu:26.04
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        build-essential cmake ninja-build python3 \
        libvulkan-dev mesa-vulkan-drivers vulkan-validationlayers vulkan-tools glslang-tools \
    && rm -rf /var/lib/apt/lists/*
ENV BUILD_DIR=/tmp/build
