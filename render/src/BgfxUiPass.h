#pragma once
// Private to cad_render: the bgfx renderer's interface pass. Reached as an IUiPass through
// BgfxBackend::createUiPass; nothing outside render/ names it.

#include "cad/render/UiPass.h"

#include <memory>

namespace cad::render {

class BgfxUiPass final : public IUiPass {
public:
    /// Fails, naming the problem, when `layout` is not what the UI shader reads or the shaders did
    /// not load. bgfx must be running.
    static kernel::Result<std::unique_ptr<IUiPass>> create(std::span<const UiAttribute> layout, std::uint32_t stride);
    ~BgfxUiPass() override;
    BgfxUiPass(const BgfxUiPass&) = delete;
    BgfxUiPass& operator=(const BgfxUiPass&) = delete;

    /// bgfx carries at most five vec4s of instance data and libgui's instance needs six.
    [[nodiscard]] Geometry wants() const noexcept override { return Geometry::Mesh; }
    void submit(const UiFrame&, void* surface, std::uint32_t pixelWidth, std::uint32_t pixelHeight) override;
    void releaseSurface(void* surface) override;
    void setHostTextures(HostTextureFn, void* user) override;
    TextureId createImage(std::span<const std::uint8_t> rgba, std::uint32_t width, std::uint32_t height) override;
    kernel::Result<std::vector<std::uint8_t>> capture(const UiFrame&, std::uint32_t width,
                                                      std::uint32_t height) override;

    struct Impl;

private:
    explicit BgfxUiPass(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
};

}  // namespace cad::render
