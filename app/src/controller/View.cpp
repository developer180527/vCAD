/// The viewport: camera, renderer attachment, presentation and frame statistics.
///
/// Split out of Controller.cpp, which had reached 2574 lines. The class is unchanged --
/// these are the same methods in the same order, moved verbatim into a file named for what
/// they do, so the system can be read one concern at a time.

#include "Internal.h"

#include "cad/io/Format.h"
#include "cad/kernel/Primitives.h"


#include "cad/io/DocumentStore.h"
#include "cad/sketch/Sketch.h"

#include "cad/units/Units.h"

#include <sstream>
#include <tuple>

#include <algorithm>
#include <chrono>


namespace cad::app {

void Controller::setViewportSize(std::uint32_t width, std::uint32_t height) {
    if (width == 0 || height == 0) return;
    viewport_.width = width;
    viewport_.height = height;
    scene_->setViewport(viewport_);
    scene_->setCamera(camera_.matrices(viewport_));
    // The backend owns the framebuffer being read back, so it has to be told too. Skipping this
    // reads back the OLD size and the shell blits a stale, wrongly-shaped image.
    if (active_.frames != nullptr) active_.frames->resize(viewport_);
    notifyView();
}

bool Controller::orbitCamera(float dxPixels, float dyPixels) {
    if (environment_ == Environment::Sketch) {
        // Said once per gesture rather than per pixel: a status line rewritten sixty times a second
        // is a flicker, not a message.
        if (dxPixels != 0.0f || dyPixels != 0.0f) {
            status("The view is locked to the sketch plane. Finish the sketch to orbit.");
        }
        return false;
    }
    camera_.orbit(dxPixels, dyPixels);
    cameraChanged();
    return true;
}

void Controller::cameraChanged() {
    scene_->setCamera(camera_.matrices(viewport_));
    // The slice normal faces the camera, so orbiting past the plane has to flip it — otherwise
    // orbiting to the other side shows the half that was just cut away and hides the half you
    // were working on.
    if (slice_) applySlice();
    notifyView();
}

void Controller::fitView() {
    camera_.fit(scene_->bounds(), viewport_);
    scene_->setCamera(camera_.matrices(viewport_));
    notifyView();
}

void Controller::setViewportBackground(int r, int g, int b) {
    scene_->setBackground(float(r) / 255.0f, float(g) / 255.0f, float(b) / 255.0f);
    notifyView();
}

// ── the GPU renderer ────────────────────────────────────────────────────────────────────

kernel::Result<void> Controller::attachRenderer(std::uint32_t width, std::uint32_t height,
                                                void* nativeView, double scale) {
    return attachRendererTo(width, height, nativeView, scale, false, 0, 0);
}

kernel::Result<void> Controller::attachCompositedRenderer(void* nativeView, std::uint32_t surfaceWidth,
                                                          std::uint32_t surfaceHeight, double scale) {
    if (nativeView == nullptr) {
        return kernel::Error{kernel::ErrorCode::InvalidInput, "The renderer needs a window to draw into.",
                             "attachCompositedRenderer with a null view"};
    }
    // The scene starts at the window's size; the shell sizes it to its widget on the first frame.
    return attachRendererTo(surfaceWidth, surfaceHeight, nativeView, scale, true, surfaceWidth, surfaceHeight);
}

void Controller::resizeSurface(std::uint32_t width, std::uint32_t height) {
    if (!gpu_ || !composited_ || width == 0 || height == 0) return;
    gpu_->resizeSurface(width, height);
}

render::TextureId Controller::sceneTexture() const {
    return gpu_ ? gpu_->sceneTexture() : render::TextureId::None;
}

kernel::Result<void> Controller::attachRendererTo(std::uint32_t width, std::uint32_t height, void* nativeView,
                                                  double scale, bool composited, std::uint32_t surfaceWidth,
                                                  std::uint32_t surfaceHeight) {
    // bgfx is a process singleton, so this is idempotent rather than an error: two viewports
    // share one backend and differ by view id.
    if (gpu_) return {};

    composited_ = false;

    const std::uint32_t w = width != 0 ? width : viewport_.width;
    const std::uint32_t h = height != 0 ? height : viewport_.height;

    // Into the VIEWPORT, so every consumer sees the display's real scale.
    //
    // `Viewport::devicePixelRatio` existed and was never assigned, so every consumer read 1.0 on
    // every platform — a field that describes the display and always lies about it. The selection
    // halo scales by it, which is how the omission surfaced: the highlight came out a half-point
    // hair on exactly the Retina screens it was widened for.
    viewport_.devicePixelRatio = static_cast<float>(scale);

    // The view, never a layer: what a renderer presents to is its own business (ADR 0012 step 5).
    // Composited, the surface is the whole window; otherwise it is the viewport. A null view
    // renders offscreen.
    render::RendererConfig config;
    config.surface.view = nativeView;
    config.surface.width = composited ? surfaceWidth : w;
    config.surface.height = composited ? surfaceHeight : h;
    config.surface.scale = scale;
    config.viewport.width = w;
    config.viewport.height = h;
    // The backend needs the display's scale, not only its pixel count: the selection halo is sized
    // in logical pixels and expands by this.
    config.viewport.devicePixelRatio = static_cast<float>(scale);
    config.sceneToTexture = composited && nativeView != nullptr;

    // Which renderer is render's business, not ours: it tries what was asked for, or the best this
    // build has, and a renderer that would draw nothing counts as one that failed (ADR 0012).
    rendererAttempts_.clear();
    render::RendererSearch search;
    search.preferred = preferredRenderer_;
    search.attempts = &rendererAttempts_;
    search.marker = &startupMarker_;
    auto gpu = render::createRenderer(config, search);
    if (!gpu) return gpu.error();
    rendererSettled_ = false;   // the marker still says "starting" until a frame has ended

    gpu_ = std::move(gpu.value());
    active_ = gpu_->handle();
    presenting_ = nativeView != nullptr;
    composited_ = config.sceneToTexture;

    // Before any camera matrix is built. The two conventions differ by renderer, and getting it
    // wrong depth-clips the whole scene and draws nothing — with no error.
    camera_.setHomogeneousDepth(gpu_->info().homogeneousDepth);

    // A SceneBuilder holds buffer ids issued by the resources it was built against, so it cannot
    // be pointed at a different backend. Rebuild it and re-upload; at startup the document is
    // usually empty, and when it is not this is a one-off cost at attach.
    scene_ = std::make_unique<render::SceneBuilder>(runtime_.meshes(), *active_.resources);
    viewport_ = config.viewport;
    scene_->setViewport(viewport_);
    active_.frames->resize(viewport_);
    if (auto r = scene_->update(history_.current(), placements_); !r) return r.error();
    scene_->setCamera(camera_.matrices(viewport_));

    notifyView();
    return {};
}

std::string Controller::rendererName() const {
    return gpu_ ? gpu_->info().api : std::string("null");
}

void Controller::presentFrame() {
    if (!gpu_ || !presenting_) return;
    submitFrame();
    endFrame();
}

void Controller::submitFrame() {
    if (!gpu_ || !presenting_) return;
    const auto t0 = std::chrono::steady_clock::now();
    active_.frames->submit(scene_->frame());
    timing_.submitMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    timing_.captureMs = 0.0;   // the entire point of this path
}

void Controller::endFrame() {
    if (!gpu_ || !presenting_) return;
    active_.frames->present();
    settleRenderer();
}

void Controller::setStartupMarker(std::filesystem::path file) {
    // Read once, before this process starts a renderer. Re-read after -- a second viewport
    // attaching, a shell retrying -- it would find THIS process's own "starting" line and record a
    // renderer that is running perfectly well as one that crashed.
    if (gpu_ || (!startupMarker_.file().empty() && startupMarker_.file() == file)) return;
    startupMarker_ = render::StartupMarker(std::move(file));
}

void Controller::settleRenderer() {
    // After the first ended frame, not after attach: a driver that crashes does so as readily in the
    // first present as in device creation, and the marker has to still be there if it does.
    if (rendererSettled_) return;
    rendererSettled_ = true;
    startupMarker_.settled();
}

kernel::Result<Controller::RenderedFrame> Controller::renderFrame() {
    if (!gpu_) {
        return kernel::Error{kernel::ErrorCode::InvalidInput,
                             "No renderer is attached.",
                             "call attachRenderer() first"};
    }
    const auto t0 = std::chrono::steady_clock::now();
    active_.frames->submit(scene_->frame());
    active_.frames->present();   // a capture cannot read a frame that has not ended
    settleRenderer();
    const auto t1 = std::chrono::steady_clock::now();
    auto pixels = gpu_->captureFrame();
    const auto t2 = std::chrono::steady_clock::now();
    using Ms = std::chrono::duration<double, std::milli>;
    timing_.submitMs = Ms(t1 - t0).count();
    timing_.captureMs = Ms(t2 - t1).count();
    if (!pixels) return pixels.error();

    RenderedFrame out;
    out.width = viewport_.width;
    out.height = viewport_.height;
    out.pixels = std::move(pixels.value());
    return out;
}

Controller::Stats Controller::stats() const {
    Stats s;
    s.objects = history_.current().size();
    s.uniqueMeshes = scene_->stats().uniqueMeshes;
    s.instances = scene_->stats().instances;
    s.failed = failedCount_;
    for (const auto& batch : scene_->frame().batches) {
        // instanceCount, not the visible ranges: this is the status bar's "how big is this
        // model" figure, and a number that dropped every time the user orbited would read as
        // geometry going missing.
        s.triangles += (batch.indexCount / 3) * batch.instanceCount;
    }
    return s;
}

// ── commands ────────────────────────────────────────────────────────────────────────────

}  // namespace cad::app
