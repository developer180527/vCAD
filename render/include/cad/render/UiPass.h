#pragma once
// Draws a 2D UI -- quads that are already triangles -- over whatever the scene put on screen.
//
// Toolkit-free on purpose. The shell that uses this is built on libgui, but render/ may not know
// that: the pass takes vertices, indices and texture batches as plain memory, and the vertex layout
// is DESCRIBED by the caller and checked here, rather than copied from a toolkit's struct. A
// toolkit that changes its vertex fails `create` with a message naming the attribute, instead of
// drawing garbage. (libgui is pre-1.0 and will change it.)
//
// The shaders are render/shaders/ui/, a port of libgui's reference `ui.wgsl`: every value the
// fragment stage needs arrives interpolated in the vertex, so the vertex stage only maps logical
// pixels to clip space. Output is premultiplied alpha.

#include "cad/kernel/Result.h"
#include "cad/render/Backend.h"

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace cad::render {

/// One vertex attribute as the toolkit lays it out: a name and a count of 32-bit floats, in order.
/// The pass knows which names its shader reads and refuses a layout that does not match.
struct UiAttribute {
    std::string name;
    std::uint32_t floats = 0;
    std::uint32_t offset = 0;   ///< bytes from the start of the vertex
};

/// A run of indices drawn with one texture.
struct UiBatch {
    /// false: the glyph atlas. true: a texture of the host's, looked up with `hostTexture`.
    bool host = false;
    std::uint64_t texture = 0;
    std::uint32_t firstIndex = 0;
    std::uint32_t indexCount = 0;
};

/// One window's UI for one frame. Everything is borrowed for the duration of `submit`.
struct UiFrame {
    std::span<const std::byte> vertices;       ///< `vertexCount` vertices of the create-time stride
    std::uint32_t vertexCount = 0;
    std::span<const std::uint32_t> indices;
    std::span<const UiBatch> batches;

    /// The same frame in its INSTANCED form: `instanceCount` primitives of `instanceStride` bytes, one
    /// per primitive, each drawn as six vertices (libgui_frame_instances). A pass that wants
    /// Geometry::Instances draws these, and `instanceBatches`, whose firstIndex and indexCount then
    /// count INSTANCES. Empty when the toolkit gave only the mesh form.
    std::span<const std::byte> instances;
    std::uint32_t instanceCount = 0;
    std::uint32_t instanceStride = 0;
    std::span<const UiBatch> instanceBatches;

    float logicalWidth = 0, logicalHeight = 0;  ///< the UI's coordinate space
    float scale = 1;                            ///< physical pixels per logical pixel
    float clear[4]{0, 0, 0, 1};                 ///< straight (not premultiplied) RGBA

    /// The glyph atlas, in pages: a batch with `host == false` samples page `texture`. Each page is
    /// `size` x `size`, one byte of coverage per texel, re-uploaded only when its `version` changes.
    /// A page of size 0 is a released slot and is never drawn from.
    struct AtlasPage {
        const std::uint8_t* data = nullptr;
        std::uint32_t size = 0;
        std::uint64_t version = 0;
    };
    std::span<const AtlasPage> atlasPages;
};

/// Draws an interface. Each renderer provides its own (ADR 0012): ask the running one with
/// IRenderer::createUiPass. A renderer that cannot draw an interface says so there, by name.
class IUiPass {
public:
    virtual ~IUiPass() = default;

    /// Which form of the interface's geometry this pass draws. `Mesh`: quads already expanded into
    /// triangles (libgui_enable_mesh), the only form a renderer that cannot carry six vec4s of
    /// instance data can take -- bgfx. `Instances`: one instance per primitive, for renderers that
    /// can (librhi, WebGPU), at about a quarter of the bandwidth.
    enum class Geometry { Mesh, Instances };
    [[nodiscard]] virtual Geometry wants() const noexcept = 0;

    /// Queues the UI for the next frame into `surface`'s swap chain, or into the window's own when
    /// `surface` is null. `surface` is a CAMetalLayer on macOS (see MetalSurface.h); the pass keeps
    /// one swap chain per surface and resizes it to `pixelWidth` x `pixelHeight`.
    ///
    /// Presenting is the renderer's frame, not this: nothing here ends a frame.
    virtual void submit(const UiFrame&, void* surface, std::uint32_t pixelWidth, std::uint32_t pixelHeight) = 0;

    /// Forget a surface's swap chain, before the window that owns the layer goes away.
    virtual void releaseSurface(void* surface) = 0;

    /// Batches the UI marked `host` are drawn with this: return the texture to draw, one this
    /// renderer issued (the scene's, or createImage's), or TextureId::None to skip the batch.
    /// Unset: host batches are skipped.
    using HostTextureFn = TextureId (*)(std::uint64_t texture, void* user);
    virtual void setHostTextures(HostTextureFn, void* user) = 0;

    /// Uploads an RGBA8 image the pass owns until it is destroyed, for a host texture such as an
    /// icon atlas. PREMULTIPLY it first and draw it with libgui's premultiplied image mode: a
    /// renderer that filters in hardware haloes every edge of straight alpha. Returns the texture,
    /// for a HostTextureFn to hand back, or TextureId::None if the size is wrong.
    virtual TextureId createImage(std::span<const std::uint8_t> rgba, std::uint32_t width,
                                  std::uint32_t height) = 0;

    /// Draws `frame` into an offscreen `width` x `height` target and reads it back: tightly packed
    /// RGBA8, top-left origin, the frame's clear colour under it. The checking hook -- what is
    /// compared against libgui's CPU reference renderer (ADR 0012, step 6b) -- not a drawing path.
    ///
    /// A readback waits frames of its own, so call it OUTSIDE a frame: never between a scene's
    /// submit and present, where it would end that frame for the caller.
    virtual kernel::Result<std::vector<std::uint8_t>> capture(const UiFrame& frame, std::uint32_t width,
                                                              std::uint32_t height) = 0;
};

}  // namespace cad::render
