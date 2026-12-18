#pragma once
// The librhi renderer (ADR 0012): vCAD's scene drawn through librhi, the user's own RHI
// (github.com/developer180527/librhi) -- Metal 4 on Apple, Vulkan 1.3 and D3D12 elsewhere.
//
// Private to render/, and constructed only by render::createRenderer (the audit's
// renderer_construction check). This header names no librhi type: librhi's C++ wrapper needs C++23
// and the rest of vCAD is C++20, so everything that touches librhi is in LibrhiRenderer.cpp, which
// alone is compiled as C++23, behind `Impl`.
//
// Built in phases, each one a commit (see the ADR):
//   1. a device, resources, a frame that clears to the background, and a capture
//   2. the scene: shaded faces and edges in Slang, held to the conformance goldens
//   3. picking         4. presenting to a window, with frames in flight
//   5. the interface pass, from libgui's instanced form (render/shaders/librhi/ui.slang)
//   6. above bgfx in the registry: the renderer vCAD uses wherever it is built and can start

#include "cad/kernel/Result.h"
#include "cad/render/Renderer.h"

#include <memory>
#include <string>

namespace cad::render {

class LibrhiRenderer final : public IRenderer {
public:
    LibrhiRenderer();
    ~LibrhiRenderer() override;
    LibrhiRenderer(const LibrhiRenderer&) = delete;
    LibrhiRenderer& operator=(const LibrhiRenderer&) = delete;

    /// Creates the device and the scene's targets. A renderer that cannot do what `config` asks
    /// (today: presenting to a window) says so here, by name, rather than drawing nothing.
    kernel::Result<void> initialise(const RendererConfig& config);

    [[nodiscard]] Backend handle() noexcept override;
    [[nodiscard]] RendererInfo info() const override;
    [[nodiscard]] TextureId sceneTexture() const override;
    void resizeSurface(std::uint32_t width, std::uint32_t height) override;
    kernel::Result<std::vector<std::uint8_t>> captureFrame() override;
    /// Refuses, by name, until phase 5.
    kernel::Result<std::unique_ptr<IUiPass>> createUiPass(std::span<const UiAttribute> layout,
                                                          std::uint32_t stride) override;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};


}  // namespace cad::render
