# 0012 — Renderers are swappable, and chosen at start-up

Status: accepted, in progress (17 Dec 2026). Steps 1 and 2 of "Order" landed 11 Nov 2026 (`f475d15`, `80650ce`), steps 3 and 4 on 17 Dec, 6a and 6b on 18 Dec; 5 is next. `render/` still has one renderer, bgfx.
Consumers: `render`, `app::Controller`, and all three shells (`shell_qt`, `shell_libgui`, `shell_ios`). Not `abi`: the session keeps its `NullBackend` and is unaffected.

On acceptance this supersedes two earlier statements, and each gets a line pointing here:

- [ADR 0007](0007-renderer-seam.md), first amendment: "the engine-swap requirement is withdrawn". A
  swap requirement is back, for a different reason (below), and it is a harder one.
- ADR 0007, consequences: "we must keep bgfx as the RHI". Void. bgfx becomes one backend of several.
- [ADR 0002](0002-renderer-bgfx.md): "revisit only against a concrete wall". The reason to revisit
  is not a wall in bgfx; it is that librhi exists and is where the renderer is going.

## Context

vCAD is moving its rendering from bgfx to librhi (Metal 4, Vulkan 1.3, D3D12; explicit and
bindless; C ABI). librhi deliberately supports modern APIs only, so some machines that run vCAD
today will not run a librhi renderer: an older GPU, an old driver, a VM, a remote desktop.

**The requirement:** a user whose machine cannot run one renderer gets another, without rebuilding
and ideally without doing anything. Three are in view: librhi, bgfx, and a WebGPU one (wgpu or
Dawn).

ADR 0007's seam is most of the way there. `IGpuResources`, `IFrameSink` and `IPicker` are POD-only
and already have two implementations (bgfx and `NullBackend`). Nothing above `render/` calls bgfx.
What is not swappable is everything *around* the three interfaces:

1. **`app::Controller` owns the concrete class.** It includes `BgfxBackend.h`, holds
   `std::unique_ptr<render::BgfxBackend>`, constructs it in `View.cpp`, and hands it out from
   `renderBackend()`. It also creates the `CAMetalLayer` itself, under `#if defined(__APPLE__)`.
2. **The interface pass speaks bgfx.** `UiPass::create` takes a `BgfxBackend&`. Textures cross the
   API as "a bgfx texture index" (`std::uint16_t`): `Controller::sceneTexture()`,
   `UiPass::createImage`, `UiPass::HostTextureFn`. `UiPass` is a class, not an interface.
3. **Every shell includes `BgfxBackend.h`**, for `setShaderDirectory`, a process global.
   *(Fixed in step 2: the shells include `Renderer.h`. The global itself stayed; see "Order".)*
4. **The frame's order is bgfx's.** `IFrameSink::submit` ends the frame itself, so the interface
   must be queued *before* the scene is submitted, and the picker advances frames of its own. That
   works because bgfx sorts views by id at `frame()`. An explicit API has no such sort.

## Decision 1 — swap at start-up, with a fallback chain; not mid-session

A renderer is chosen once, when the first window attaches. Switching means restarting the
application (or, later, re-attaching: `Controller` already rebuilds its `SceneBuilder` against a new
backend on attach, so nothing in this design forbids it).

Hot-swapping with a document open is **not** a goal. bgfx is a process singleton, every buffer id
belongs to the backend that issued it, and the user's problem is "it does not work on my machine",
which is a start-up problem.

The order tried:

1. What was asked for explicitly: `--renderer <id>`, then `CAD_RENDERER`, then the saved preference.
   An explicit choice that fails is an **error shown to the user**, not a silent fallback: someone
   who asked for bgfx and got librhi has been lied to.
2. Otherwise each compiled-in renderer in priority order (librhi, then WebGPU, then bgfx), skipping
   any that reports itself unavailable. The first that initialises *and presents a frame* wins.
3. If none does, the shell says so, with every renderer's reason.

Two rules carried over from what bgfx already cost this project:

- **A renderer that draws nothing has failed.** bgfx's Noop is refused today in `View.cpp`; that
  check becomes part of the contract for every backend.
- **A crash during start-up must not repeat.** A driver can take the process down inside device
  creation, where no error is returned. Before trying a renderer the application writes a marker
  beside its settings ("trying librhi"); it clears it after the first presented frame. A marker
  found at start-up means that renderer killed the last launch, so it is skipped and the user is
  told. Without this, a machine where librhi crashes can never reach bgfx.

What was chosen, and why the others were not, is always visible: the log, About, and
`Controller::rendererInfo()`.

## Decision 2 — one owning interface beside the three seam interfaces

The three interfaces stay exactly as they are. What is added is the object that owns them:

```cpp
// render/include/cad/render/Renderer.h — no backend type appears in it
struct NativeSurface {             // what the SHELL has; each backend makes what it needs from it
    void* view = nullptr;          // NSView / UIView / HWND / X11 Window / wl_surface
    void* display = nullptr;       // X11 Display / wl_display
    std::uint32_t width = 0, height = 0;   // pixels
    double scale = 1.0;
};

struct RendererConfig {
    NativeSurface surface;         // view == nullptr: offscreen
    Viewport viewport;             // the scene's own target
    bool sceneToTexture = false;   // a shell that draws the viewport as one widget
    std::string shaderDirectory;   // overrides the process default, setShaderDirectory
    float edgeDepthBias = 1.5e-4f;
    float ambient = 0.35f;
};

struct RendererInfo {
    std::string id;                // "librhi", "bgfx", "wgpu", "null"
    std::string api;               // "Metal 4", "Vulkan 1.3", "Direct3D 12", ...
    std::string device;            // the adapter's name
    bool homogeneousDepth = false; // feeds CameraController, as today
    bool presents = false;
};

class IRenderer {
public:
    virtual ~IRenderer() = default;
    [[nodiscard]] virtual Backend handle() noexcept = 0;        // resources, frames, picker
    [[nodiscard]] virtual RendererInfo info() const = 0;
    [[nodiscard]] virtual TextureId sceneTexture() const = 0;   // None unless sceneToTexture
    virtual void resizeSurface(std::uint32_t width, std::uint32_t height) = 0;
    virtual kernel::Result<std::vector<std::uint8_t>> captureFrame() = 0;
    [[nodiscard]] virtual IUiPass* ui() noexcept = 0;           // null: cannot draw an interface
    virtual void present() = 0;                                 // Decision 4
};
```

`NativeSurface` carries the shell's **view**, never a layer or a swap chain. bgfx wants a
`CAMetalLayer`, librhi's present module wants its own thing, WebGPU wants a surface descriptor;
turning a view into any of those is the backend's work. `MetalSurface.h` stops being public and
`Controller` loses its `#if defined(__APPLE__)`.

`Controller` holds `std::unique_ptr<render::IRenderer>` and includes `Renderer.h` only.
`renderBackend()` is deleted; `sceneTexture()` returns `render::TextureId`.

## Decision 3 — a registry of compiled-in renderers

```cpp
struct RendererFactory {
    const char* id;
    const char* label;                                   // for a settings page
    int priority;                                        // higher is tried first
    bool (*available)(std::string* why);                 // cheap: no device is created
    kernel::Result<std::unique_ptr<IRenderer>> (*create)(const RendererConfig&);
};

std::span<const RendererFactory> renderers();

struct RendererAttempt { std::string id; bool ok; std::string reason; };
kernel::Result<std::unique_ptr<IRenderer>> createRenderer(
    const RendererConfig&, std::string_view preferred, std::vector<RendererAttempt>* attempts);
```

Which factories exist is decided by CMake: `CAD_RENDERER_BGFX`, `CAD_RENDERER_LIBRHI`,
`CAD_RENDERER_WGPU`. Each backend is its own static library (`cad_render_bgfx`, ...) so a build
without bgfx does not link bgfx. A plain table, not self-registering statics: a static library's
unreferenced object files are dropped by the linker, and a renderer that silently is not there is
this project's least favourite kind of bug.

A shell lists `renderers()` in its settings; it never names one in code.

## Decision 4 — the frame has an explicit end

`IFrameSink::submit` records the scene and no longer ends the frame; `IRenderer::present()` does.
A frame becomes: scene `submit`, interface `ui()->submit` per window, `present()`, in that order,
on every backend. The picker stops advancing frames behind the caller's back and reads back through
an explicit call instead.

This is the one change that touches the existing seam, and it is needed because "the interface must
be queued before the scene, because the scene's submit is also the present" is an accident of
bgfx's view sorting that librhi and WebGPU cannot reproduce. `NullBackend` gains a no-op `present`.

## Decision 5 — the interface pass is an interface, and textures are opaque

```cpp
class IUiPass {
public:
    virtual ~IUiPass() = default;
    enum class Geometry { Mesh, Instances };
    [[nodiscard]] virtual Geometry wants() const = 0;
    virtual kernel::Result<void> setLayout(std::span<const UiAttribute>, std::uint32_t stride) = 0;
    virtual void submit(const UiFrame&, SurfaceId, std::uint32_t pxWidth, std::uint32_t pxHeight) = 0;
    virtual kernel::Result<SurfaceId> addSurface(const NativeSurface&) = 0;   // a torn-off window
    virtual void removeSurface(SurfaceId) = 0;
    virtual TextureId createImage(std::span<const std::uint8_t> rgba, std::uint32_t w, std::uint32_t h) = 0;
    using HostTextureFn = TextureId (*)(std::uint64_t texture, void* user);
    virtual void setHostTextures(HostTextureFn, void* user) = 0;
};
```

`TextureId` already exists in `Backend.h` and is unused; it becomes the only way a texture is
named above `render/`. `wants()` exists because bgfx cannot carry libgui's six-attribute instance
and needs the 4.5x triangle form, while librhi and WebGPU can take the instances directly; the
shell asks libgui for whichever the renderer wants.

## Decision 6 — "swappable" is a test, not a property of the headers

Two implementations kept the three interfaces honest. Four will not stay interchangeable by
intention. One conformance suite runs against **every compiled-in renderer**:

- the seam contract tests that run against `NullBackend` today;
- **pixel tests**: a fixed scene (several parts, several transforms, a selection, a section plane)
  rendered through `captureFrame`, compared against a committed reference within a tolerance, and
  compared across backends. ADR 0007's rule stands: a rendering claim is not established by a
  counter;
- pick tests: the same pixel resolves to the same element on every backend;
- the interface pass against libgui's CPU reference renderer (`libgui_reference_pixels`).

A renderer that fails the suite on a machine is, by Decision 1, unavailable on that machine.

Guards, so the leaks do not come back: `check_layering.py` forbids every `cad/render/<Backend>*.h`
above `render/`, and the audit gains a rule that a renderer is constructed in `createRenderer` only.

## Shaders

Seven shaders today (five scene, two interface), in bgfx's dialect. Three renderers means three
dialects: bgfx `.sc`, Slang for librhi, WGSL for WebGPU. Proposed: Slang is the source for librhi
and WebGPU (it emits WGSL), bgfx keeps its hand-written `.sc`, and the pixel tests are what say the
two agree. Compiled shaders live in `shaders/<renderer id>/`.

## Order

Each step is one commit, bgfx-only and behaviour-preserving until the last:

1. ✅ `TextureId` replaces the `uint16_t` texture index everywhere above `render/`. (`f475d15`)
2. ✅ `IRenderer`, `RendererConfig`, the registry with bgfx as its only entry; `Controller` and the
   three shells move to it. (`80650ce`) **Changed from the plan:** `setShaderDirectory` did not go.
   It stays as a renderer-neutral process default in `Renderer.h`, which
   `RendererConfig::shaderDirectory` overrides, because the Qt and iPad shells set it in `main()`
   before any `Controller` exists to carry it. A renderer asked for by name is that one or an error,
   already enforced and tested (`tests/acceptance/renderer_registry.cpp`).
3. ✅ `IUiPass`, with the bgfx pass behind it. **Changed from the plan:** a pass is made by the
   renderer it belongs to, `IRenderer::createUiPass(layout, stride)`, rather than held and returned
   by `IRenderer::ui()`, so the vertex-layout check happens where the pass is made. The default
   refuses by name; `tests/acceptance/renderer_registry.cpp` pins that. Surfaces are still `void*`
   until step 5, and the shell refuses a pass that wants instances until it can hand them over.
4. ✅ The explicit `present()`. **Changed from the plan:** it is `IFrameSink::present()`, not
   `IRenderer::present()`, so submit-then-present is one contract on one interface and holds for
   `NullBackend` and the spikes too. Readbacks still wait frames for the GPU, so they are refused,
   with an error, between submit and present rather than ending the caller's frame for it.
   `Controller::submitFrame()`/`endFrame()` split `presentFrame()` for a shell that records its own
   work in between; shell_libgui now records scene, then interface, then presents.
   `tests/acceptance/frame_order.cpp` is the suite's first GPU test: it skips, saying why, where no
   GPU renderer starts.
5. ✅ `NativeSurface`: the layer moves from `Controller` into the bgfx backend.
   `RendererConfig::surface` carries the shell's view, size and scale; a null view is offscreen
   (`RendererConfig::offscreen()`), which replaced the separate flag. The bgfx backend makes the
   CAMetalLayer from the view, owns it, resizes it before every `bgfx::reset`, and releases it
   after shutdown. `MetalSurface.h` is private to `render/src`, and `Controller` has no
   `#if defined(__APPLE__)` and no surface. A scene drawn into a window's texture with no window
   is refused by every renderer (`renderer_registry.cpp`, red-checked). **Not done:**
   `IUiPass::submit` still takes a `void*` for a torn-off window's surface; no shell tears one
   off yet, and it becomes a `NativeSurface` with the first that does.
6. The conformance suite, parameterised over `renderers()`, with the first pixel references.
   - ✅ **6a, the scene** (`tests/acceptance/renderer_conformance.cpp`): every renderer in the
     registry renders one scene through `app::Controller` and is checked on background, part,
     coverage, a pick at the centre and at a corner, and selection on and off; with two or more
     renderers, each image is compared with the others. **Changed from the plan:** no committed
     reference images, since test images are data this repository does not keep; the checks are
     what the scene means, plus agreement between renderers. A renderer that cannot start skips,
     naming itself.
   - It found a real bug at once: bgfx's frame sink and picker were function-local statics bound to
     the first backend a process made, so every later one drew and picked through a destroyed one's
     state. Fixed; `frame_order.cpp` pins it.
   - ✅ **6b, the interface pass** (`shell_libgui/tests/ui_conformance.cpp`, ctest `ui_conformance`
     in the libgui tree): `IUiPass::capture` draws a frame offscreen and reads it back, and every
     libgui conformance scene that needs no input is drawn through the running renderer and against
     libgui's CPU reference, at 1x and 2x. Its own program because only `shell_libgui` may link
     libgui. Measured on bgfx/Metal, 18 Dec 2026: all 20 agree to within 1 of 255, so the limits are
     tight (mean 0.25, 0.1% of pixels beyond 24). Breaking the shader's triangle branch, or turning
     dashes solid, fails exactly the scenes that use them, at both scales.
   - **Image comparison is now its own library, imgdiff** (`~/Developer/imgdiff`, MIT OR Apache-2.0,
     C++ core and C ABI, for any project): MAE, RMSE, max error and where, PSNR, SSIM, differing pixels,
     their regions, and SOLID regions (what survives erosion), NaN/Inf, per channel; PNG for 8-bit,
     EXR and PFM for HDR and anything outside 0..1; goldens with bless (`IMGDIFF_BLESS=1`, refused
     when `CI` is set) and, on failure, expected/actual/heat-map/side-by-side/JSON in the build folder.
   - **Goldens after all.** The scene test now also checks `tests/goldens/renderer/box.png` and
     `box-selected.png` (about 4 KB each), blessed from bgfx after looking at them.
   - **The tolerance is measured, and tested.** `tests/acceptance/RenderTolerance.h` holds it;
     `renderer_tolerance.cpp` proves on the goldens, with no GPU, that it passes what a correct
     second renderer produces (a half-pixel shift: SSIM 0.978; noise; a 6-step shading drift) and
     fails what a broken one does (a whole-pixel offset: SSIM 0.933; a mirror; a recolour; a 10x10
     hole, caught only by the solid region, 64 pixels; a 6-pixel move). The region-size limit first
     tried failed a whole-pixel shift for the wrong reason, one long thin edge line, and would have
     failed a correct renderer on any scene with long edges: hence solid regions, eroded twice
     because the selection outline is about 3 px wide.
7. ✅ The two guards. `tools/check_layering.py` forbids every public header that declares a
   renderer (a class deriving `IRenderer`) and every graphics library include in every directory
   outside `render/`, shells, tests and spikes included. The audit's `renderer_construction` check
   allows a renderer to be constructed only in `render/src/Renderers.cpp`. Both FIND the renderers
   rather than list them, so a librhi or WebGPU backend is guarded the day it is written, and both
   fail rather than pass when they find none. `tools/audit/selftest.py` proves each can fail.
   **Changed from the plan:** the spikes no longer construct `BgfxBackend`; they ask
   `createRenderer` for bgfx by name, so they measure the path the product ships.
8. ✅ The fallback chain and the start-up marker, tested with renderers built to fail
   (`tests/acceptance/renderer_fallback.cpp`). `render::StartupMarker` writes "starting <id>"
   before a renderer is created; an error clears it, and `Controller` clears it when the first
   frame ends. A line still there at the next launch becomes "crashed <id>", written at once, and
   that renderer is skipped from then on: in the chain with its reason, asked for by name as an
   error naming the marker file to delete; `forget(id)` is the "try again". The crash is proved in
   a forked child that ends inside `create()`. `RendererSearch` passes the marker and, for tests, a
   table of fake renderers. The libgui and Qt shells keep the marker beside their settings.
   **Changed from the plan:** "the first that initialises *and presents a frame* wins" is enforced
   across launches by the marker, not within one: a renderer that initialises and then fails to
   present without crashing is not replaced mid-launch. **Not done:** the iPad bridge sets no marker
   (it cannot be built here), and no settings page offers "try again" yet.

Then the librhi backend, written against a seam that no longer mentions bgfx.

## The librhi renderer, in phases

The first renderer after bgfx, built in six phases, each one commit. It is in the registry from the
first, BELOW bgfx and reporting itself unavailable with the reason, so nobody is handed a renderer
that draws less than bgfx would; `CAD_LIBRHI_INCOMPLETE=1` brings it up for its own tests and its
developer. It moves above bgfx in the last phase, when it passes everything bgfx does.

- **Build:** librhi is pinned like libgui (`cmake/CadLibrhi.cmake`, `LIBRHI_PIN`,
  `-DFETCHCONTENT_SOURCE_DIR_LIBRHI` for a local checkout). It needs slangc 2026.19 for its
  shaders; without it the renderer is not built, said at configure. Its own library,
  `cad_render_librhi`, is the only C++23 code in vCAD (librhi's C++ wrapper uses `std::expected`);
  `LibrhiRenderer.h` names no librhi type, so the registry stays C++20 and constructs it like bgfx.
  Objective-C++ is enabled at the top level on Apple for librhi's Metal backend.
- **Validation is never fatal.** librhi's default on a validation error is to print and abort;
  vCAD logs it and counts it in `RendererInfo::validationErrors`, which the tests require to be 0.

1. ✅ A device, GPU uploads (one buffer per upload: librhi sub-allocates, so bgfx's arenas are not
   needed), a frame that clears to the background, and a capture. librhi's validation found a
   missing layout transition on the first run; the test failed on it before the fix.
2. ✅ The scene: shaded faces and edges in Slang (`render/shaders/librhi/scene.slang`, a port of
   the bgfx shaders number for number), compiled to a metallib at build time. Vertices and
   instances are pulled from storage buffers as raw 32-bit words, not structs: `CadVertex` is 28
   bytes and a `float3` member is 16-aligned in some of Slang's layouts. The camera goes to the
   shader as four rows of projection × view computed on the CPU, so there is no matrix order to
   get wrong; depth is forward-Z set explicitly (librhi's default is reversed-Z); the highlight
   table is a storage buffer of bytes rather than a texture. Against the bgfx goldens it is
   **identical: MAE 0** on both scenes, on Metal; a dimmed fill light fails the plain scene
   (red-checked). `renderer_conformance.cpp` holds it to the goldens with
   `CAD_LIBRHI_INCOMPLETE=1` until it is offered. **Checked by pictures since phase 5**
   (`sketch`, `sketch-preview`, `section` goldens): the section plane, translucent and on-top
   batches, the sketch overlay and its dashed preview -- and the first of those found that NEITHER
   renderer drew a blended batch see-through (both shaders wrote alpha 1, as Batch::blended's
   comment admitted); both now take the opacity per draw.

   **Vulkan: built and validated, never run.** Both shaders compile to SPIR-V on every platform
   (one module, entry points by name) beside the metallibs, the renderer loads the file its device
   runs, creates the device presentation-ready (librhi's `presentable`, for Vulkan's window
   extensions) and presents to an X11 window or an HWND off Apple. Both modules pass Khronos
   `spirv-val --target-env vulkan1.3` (SPIRV-Tools 2025.1). Nothing has drawn with them: librhi
   does not build its Vulkan backend on macOS (MoltenVK is not its target), and CI does not build
   the renderer. librhi's viewport flip makes Y the same as Metal's, so the shaders are unchanged;
   a first run on Linux (lavapipe, as librhi's own CI lane) is what proves the rest. DXIL for D3D12
   is not built, and the renderer names that when asked.
3. ✅ Picking: the id pass draws faces then edges (`LessEqual`, depth written, so an edge on its
   face wins) into an R32Uint target -- an integer, where bgfx packs RGBA8 -- and only the picked
   rectangle is copied back. Point, rectangle and aperture follow the bgfx picker's rules.
   `renderer_conformance.cpp` now passes whole with `CAD_LIBRHI_INCOMPLETE=1`, and "librhi picks
   what bgfx picks" compares 540 points across the frame (134 on the part) and six finger-sized
   apertures, faces and edges together: **no difference**. Taking the edges out of the id pass, or
   the +1 off the id, fails it (red-checked). **Changed alongside:** "renderers agree with each
   other" collected its images from the test before it, so under ctest -- one process per test --
   it always skipped; it now draws every renderer's scenes itself. **Not checked:** a rectangle pick
   through `Controller`, which exposes none (the picker's `pickRect` shares `readIds` with the
   others).
4. Presenting -- **first half done**: a CAMetalLayer made on the shell's view by `MetalSurface`, as
   bgfx's is, and librhi_present's swapchain on it. The scene still draws into its RGBA8 target
   (what the goldens, the capture and picking read), and a fullscreen pass copies it into the
   window's image: a CAMetalLayer offers BGRA8 and wider, never RGBA8, so it is a draw, not a copy.
   In sceneToTexture mode that target is `sceneTexture()`, and putting it in the window is the
   interface pass's job (phase 5). Checked on screen in the Qt shell beside bgfx: the same picture
   (`vcad --demo` with `CAD_RENDERER=librhi CAD_LIBRHI_INCOMPLETE=1`). **Not checked by any test**:
   no test has a window. **Found alongside:** the shells copied shaders only when bgfx's changed, so
   librhi's never reached them; `cad_librhi_shaders` now publishes CAD_SHADER_OUTPUTS like the
   others. **Then frames in flight**: a frame is no longer waited for. What the CPU writes every frame
   (the frame's constants, the highlight table) is in two sets used in turn, a set waited for only
   while the GPU is still on the frame before last; a keyed buffer (instances, a dragged sketch) is
   rewritten in place only when the last submission that read it has completed, and otherwise
   replaced; destroys were already safe, librhi deferring them past the work submitted before.
   "librhi frames in flight" draws 120 frames rewriting both every frame without a wait, and must
   end byte for byte as a fresh renderer draws the last state, with no validation errors. Writing
   the stale buffer instead of replacing it fails it (red-checked), which also shows frames really
   were in flight. **Not checked:** a torn intermediate frame (reading one back waits, which removes
   frames in flight). A window resized live was checked on screen in both shells (`VCAD_RESIZE`):
   grown, turned portrait, shrunk; drawn right at each size, nothing in the log.
5. ✅ The interface pass, from libgui's instanced form: `render/shaders/librhi/ui.slang`, a port of
   libgui's `ui.wgsl` (render contract 5) function for function, with instances pulled from a
   storage buffer as raw words and textures filtered by hand exactly as the reference does.
   `UiFrame` now carries both forms (`instances`, `instanceBatches`) and `gui::Surface` fills both,
   so a shell takes whichever pass the renderer makes. In sceneToTexture mode the pass acquires the
   window's image inside the open frame and the frame's end presents it. Against libgui's CPU
   reference (`ui_conformance_librhi`, every gallery scene at 1x and 2x): **20 of 20 within
   tolerance**, no pixel more than 1/255 off -- the same agreement the bgfx port measures -- and no
   validation errors. Turning the dash test off fails exactly the dashed scene (red-checked). The
   libgui shell runs on it, checked on screen. **Not built:** a torn-off window (a second
   swapchain; the shell docks in-app only today), said once in the log when asked for.
6. ✅ Above bgfx in the registry, offered unconditionally; `CAD_LIBRHI_INCOMPLETE` is gone. bgfx is
   what a machine gets where librhi cannot start, and what `CAD_RENDERER=bgfx` asks for. "librhi is
   tried first, and a machine where it crashed gets bgfx" checks that on the real table (red-checked
   by ranking it back below). Every GPU test that names no renderer now runs on librhi, and the
   first run found one difference: librhi's open-frame refusal was worded differently from bgfx's,
   which the frame-order test pins. Both shells were looked at on screen with nothing asked for:
   librhi, presenting directly. `ui_conformance` now names bgfx, or it would have tested librhi
   twice. **Still open:** the iPad keeps bgfx (librhi is not built for iOS), D3D12 has no DXIL (it
   falls back to bgfx), Vulkan has run only in CI's lavapipe job, and a torn-off window is not built.

## Open questions

1. **Which WebGPU?** wgpu is Rust; from C++ it is `wgpu-native` behind `webgpu.h`, or Dawn behind
   the same header. librhi's planned tier 1 is WebGPU-level and may make this backend unnecessary.
2. **Is bgfx kept permanently**, or only until librhi's reach is known? It is the only one of the
   three that runs on OpenGL and D3D11.
3. **The iPad.** librhi runs there. Does it get the same chain, or one renderer only?
4. **Does the preference belong to the user or the machine?** A setting synced between a new Mac and
   an old PC should not carry "librhi" to the PC.
5. **The pixel tolerance.** Three rasterisers will not agree to the bit on anti-aliased edges; the
   number has to be chosen from measurement, not guessed here.
