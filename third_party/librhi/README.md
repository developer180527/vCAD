# librhi

A low-level GPU API in its own right, over **modern graphics APIs only**: Metal 4,
Vulkan 1.3 and D3D12 today, with a WebGPU-level tier planned. It is for any
program that needs the GPU: **compute is first-class**, and rendering is one use
among others. It offers the primitives a renderer is built from (pipelines,
passes, draws, barriers, resources), and it is **not a renderer**: culling,
materials, render graphs and frame loops belong to the programs built on it.
It has a **C ABI**, so a renderer or compute program can be written in Rust, Zig,
C or C++.

This is **not bgfx**. There are no legacy APIs and no lowest common denominator:
every backend is explicit, modern, and bindless-capable. Where the APIs agree,
the library is a thin layer over them; where they differ, it abstracts only
that  difference.

## Two tiers

```
   Your code: a renderer or a GPU compute program, in Rust, Zig, C or C++
                                   │
                         rhi.h  (the C ABI)
                    ┌──────────────┴──────────────┐
          TIER 1 (simple)                  TIER 2 (fast)
          WebGPU-style                     explicit, bindless,
          bind groups, automatic sync      GPU-driven
          not bindless                     │
                │                     ┌────┼────────┐
            WebGPU                  Metal 4  Vulkan 1.3  D3D12
      (runs in browsers, and natively
       on top of Metal/Vulkan/D3D12)

```

|               |Tier 1 (docs: "tier H")               |Tier 2 (docs: "tier L")                                      |
|---------------|--------------------------------------|-------------------------------------------------------------|
|For            |portability, the web, simpler programs|Nanite-class and fully GPU-driven renderers, heavy compute   |
|Resources      |bind groups                           |**bindless**: every buffer and texture handle *is* its shader index|
|Synchronisation|automatic                             |explicit barriers, queues and timelines                      |
|Memory         |managed for you                       |under your control                                           |
|Backends       |not decided: its own functions over the tier-2 backends, or over WebGPU (Dawn), or both ([open decision 10](docs/open-decisions.md))|Metal 4, Vulkan 1.3, D3D12                                   |

Shaders are written once in **Slang** and compiled ahead of time to each
backend's bytes (SPIR-V, DXIL, metallib, WGSL). The library never compiles
shaders at runtime.

## Status


|Piece                                                                                  |State                                                           |
|---------------------------------------------------------------------------------------|----------------------------------------------------------------|
|Tier 2 design: bindless heap, draw IDs, explicit barriers, timelines                   |done                                                            |
|Tier 2 on **Metal 4**: compute, draws, bindless textures, GPU-driven count draws, swapchain|working, tested on Apple M4 Pro (macOS) and on an iPhone 17 (A19) and an M5 iPad Pro (iOS / iPadOS 27, `scripts/ios.sh`), under fatal-warning validation |
|**C ABI** (`include/rhi/rhi.h`) with a C++ wrapper (`include/rhi/rhi.hpp`)             |done: every test runs through it; layouts pinned in CI ([DR-0015](docs/decisions/DR-0015-the-c-abi-is-the-boundary.md))|
|Tier 2 on **Vulkan**                                                                   |built: compute, textures, rendering, bindless, GPU-driven count draws, timestamps, swapchain (X11, Wayland, headless); every GPU test passes on an NVIDIA GTX 1660 (Windows) and on lavapipe, under core, synchronization and GPU-assisted validation ([design-api §4.6f](docs/design-api.md))|
|Tier 2 on **D3D12**                                                                    |built: every GPU test passes on an NVIDIA GTX 1660 and on WARP, under the debug layer and GPU-based validation, swapchain included ([design-api §4.6g](docs/design-api.md))|
|64-bit atomics (the visibility buffer's max/min, `Feature::Atomic64`)                  |all three backends; tested on the GTX 1660, the M4 Pro and lavapipe ([design-api §4.6i](docs/design-api.md))|
|Mesh shaders (task + mesh, CPU and GPU-driven draws, `Feature::MeshShaders`)          |all three backends; tested on the M4 Pro, lavapipe and WARP ([design-api §4.6j](docs/design-api.md))|
|Nanite-style proof (`examples/nanite/`): GPU culling, mesh shaders, a 64-bit visibility buffer|working on all three backends, offscreen in CI and in a live window ([design-api §4.6l](docs/design-api.md))|
|Example programs that check themselves against the CPU (below)|seven, each offscreen in CI on every GPU lane under that API's strictest validation|
|Memory: every resource a range of large driver allocations ([DR-0017](docs/decisions/DR-0017-resources-are-ranges-of-blocks.md))|all three backends; 100,000 buffers in 4 driver blocks on the M4 Pro|
|Memory the caller owns ([DR-0025](docs/decisions/DR-0025-memory-belongs-to-the-caller.md)): memory blocks, placement, aliasing barriers, budgets, CPU allocation callbacks, `placed_only`|all three backends; librhi's own memory counted and capped (`rhi_footprint`, [RHI-019](docs/work/RHI-019-memory-heaps-and-budget.md), [RHI-057](docs/work/RHI-057-device-footprint.md))|
|Robustness: a refused native call is an error, never a crash or a dead handle; failure injection; range checks in every backend|[RHI-058](docs/work/RHI-058-static-review-2026-10-17.md), [RHI-059](docs/work/RHI-059-review-followup-2026-10-17.md); what a shipping build *reports* on misuse is still [open decision 11](docs/open-decisions.md)|
|Texture operations: region copies (any mip, layer, cube face), texture-to-texture copies, buffer and texture clears, mip generation as a compute recipe|all three backends, every byte checked ([RHI-015](docs/work/RHI-015-texture-operations.md))|
|Formats: 40, from RGBA8 to BC7, BC6H, RGB10A2, RG11B10, the 16-bit UNORMs and D16; per-device support reported truthfully, storage reads apart from writes|every reported bit exercised on every lane ([RHI-014](docs/work/RHI-014-formats-round-two.md))|
|Debug labels for capture tools; occlusion and pipeline-statistics queries|all three backends (statistics: D3D12, Vulkan) ([RHI-016](docs/work/RHI-016-debug-labels.md), [RHI-020](docs/work/RHI-020-queries.md))|
|Shader-side helpers: typed root constants (`setUserConstants` / `rhi_userConstants<T>`), indirect-record constructors, GPU timing per pass (`rhi::GpuTimer`)|all three backends ([docs/writing-shaders.md](docs/writing-shaders.md))|
|Sync: explicit barriers, tracked transitions, home layouts ([DR-0019](docs/decisions/DR-0019-barriers-and-transitions.md), [DR-0022](docs/decisions/DR-0022-home-layouts.md))|all three backends, under each API's synchronization validation|
|Threading: lock-free recording on many threads; misuse reported, never memory corruption ([DR-0023](docs/decisions/DR-0023-misuse-is-safe.md))|tested under Thread Sanitizer and each API's validation|
|ABI version|0.43: before 1.0 every minor version is breaking, and a device refuses a mismatch|
|**Tier 1** (WebGPU-level)                                                              |not started; how it is built is undecided                       |
|Slang shaders through the library                                                      |on all three backends: the GPU tests and examples compile one Slang source to metallib, SPIR-V and DXIL, with `shaders/rhi/` as the shader half of the ABI; Metal also keeps a hand-written MSL lane ([RHI-010](docs/work/RHI-010-slang-through-the-rhi.md))|

## Examples

Each is a consumer of librhi, not part of it, and each checks its own result
(exit status: failures). CI runs them on the M4 Pro (Metal) and the GTX 1660
(D3D12, Vulkan) under the strictest validation each API has.

|Example|What it proves|
|---|---|
|[`examples/nanite`](examples/nanite)|GPU-driven rendering: cluster culling, mesh shaders, a 64-bit visibility buffer; also in a window (`nanite`)|
|[`examples/cad_viewer`](examples/cad_viewer)|a CAD-style viewer: four viewports, picking, wide lines, reversed-Z beside forward-Z ([RHI-045](docs/work/RHI-045-cad-viewer-acceptance.md))|
|[`examples/compute_fluid`](examples/compute_fluid)|compute only: a 3D SPH fluid on three queues, sorted and checked against the CPU; live in a window on macOS, Windows and Linux (`fluid`), about 50 fps at a million particles on the M4 Pro ([RHI-046](docs/work/RHI-046-compute-acceptance.md))|
|[`examples/reaction_diffusion`](examples/reaction_diffusion)|storage textures: Life bit-exact and Gray-Scott within 1e-6 of the CPU, mips by the compute recipe ([RHI-052](docs/work/RHI-052-reaction-diffusion.md))|
|[`examples/terrain`](examples/terrain)|hydraulic erosion that conserves rock and sediment, matched against the CPU, then a terrain drawn with no vertex buffer ([RHI-055](docs/work/RHI-055-terrain-erosion.md))|
|[`examples/gpu_sort`](examples/gpu_sort)|a prefix sum, compaction and a stable radix sort, equal to `std::stable_sort` from 1 to 16M keys; 767 Mkeys/s on the M4 Pro ([RHI-047](docs/work/RHI-047-radix-sort.md))|
|[`examples/nbody`](examples/nbody)|N-body gravity, boids sorted by cell with `gpu_sort`, GPU culling into one instanced indirect draw, all checked against the CPU ([RHI-051](docs/work/RHI-051-nbody-boids.md))|
|[`examples/particles`](examples/particles)|a GPU-driven particle fountain: emit, compact, sort and one indirect draw, the same commands every frame, matched against the CPU ([RHI-048](docs/work/RHI-048-particles.md))|
|[`examples/cloth`](examples/cloth)|XPBD cloth draped on a sphere, constraints coloured so each colour is one dispatch, checked against the CPU ([RHI-049](docs/work/RHI-049-cloth-xpbd.md))|
|[`examples/sdf`](examples/sdf)|a CAD scene of signed distance fields with booleans, soft shadows and compute picking, no triangles ([RHI-054](docs/work/RHI-054-sdf-raymarch.md))|
|[`examples/splats`](examples/splats)|Gaussian splats, sorted on the GPU and drawn two ways (instanced quads, a tile-binned compute rasteriser), both against the CPU ([RHI-053](docs/work/RHI-053-gaussian-splats.md))|

**Live windows** on macOS (Metal), Windows (D3D12 or Vulkan) and Linux
(Vulkan, X11): `fluid`, `reaction_diffusion_window`, `terrain_window`,
`nbody_window`, `particles_window`, `cloth_window`, `sdf_window`,
`splats_window` and `nanite`. They share one window shell per platform
(`examples/common/`); Space pauses, Escape quits, and the title shows the
frame rate. `gpu_sort` has no picture and stays offscreen. How to run each:
[docs/onboarding.md](docs/onboarding.md) §4.

More are written up, to be built: [RHI-047 to RHI-056](docs/work/README.md).

**Using librhi? Read [MANUAL.md](MANUAL.md).** **Working on librhi? Start with [docs/onboarding.md](docs/onboarding.md).** Planned work, in order, is in [docs/work/](docs/work/README.md). Where the library stands against a production RHI, and every known gap as a checklist: [docs/readiness.md](docs/readiness.md), [docs/gaps.md](docs/gaps.md).

## Build and test

Needs CMake, Ninja, a C++23 compiler and, for the GPU tests, slangc 2026.19;
Metal needs Xcode 26 on Apple silicon. [docs/onboarding.md](docs/onboarding.md)
has every prerequisite, lane, option and environment variable.

```bash
cmake -S . -B build -G Ninja && cmake --build build && ctest --test-dir build
scripts/ci.sh unit     # headless tests, any machine
scripts/ci.sh gpu      # real-GPU tests; fails if there is no real GPU
```

On a Mac, the Vulkan lane runs in Docker (lavapipe, as in CI). The image has
no slangc, so the shaders are compiled on the host first:

```bash
docker build -t librhi-vulkan -f tools/docker/vulkan-lane.Dockerfile tools/docker
scripts/spirv-entries.sh build-spv/entries
docker run --rm -v "$PWD":/src -w /src -e RHI_GPU_SPIRV=/src/build-spv/entries librhi-vulkan bash scripts/ci.sh lane-vulkan
```
## Where the design lives

This README is the source of truth for **what the library is**. When an older
document disagrees with it, this file wins and the document is out of date.

- [docs/design-axioms.md](docs/design-axioms.md): what tier 2 refuses to do,
  and the tiers
- [docs/design-api.md](docs/design-api.md): the types, the binding layout per
  backend, validation
- [docs/README.md](docs/README.md): the map of every document
- [docs/decisions/](docs/decisions/): decision records made here
- [docs/studies/](docs/studies/): research behind the decisions
- [docs/engine-history/](docs/engine-history/): why the first consumer (a game
  engine) is leaving bgfx, and how it migrates. Background, not the library's
  design.

## License

Copyright (c) 2026 Venu Gopal.

librhi is licensed under either of

- the Apache License, Version 2.0 ([`LICENSE-APACHE`](LICENSE-APACHE)), or
- the MIT license ([`LICENSE-MIT`](LICENSE-MIT)),

at your option. This covers the library, its headers, and the Slang shader
modules you compile into your own programs (`shaders/`, `extras/shaders/`).
A game or program built with librhi does not need to credit it on screen;
keep the notice with any copy of librhi's source you distribute.

Unless you state otherwise, any contribution you submit for inclusion in
librhi, as defined in the Apache-2.0 license, is dual licensed as above,
without any additional terms or conditions.
