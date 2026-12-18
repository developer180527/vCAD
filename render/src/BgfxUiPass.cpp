#include "BgfxUiPass.h"

#include "BgfxDetail.h"

#include <bgfx/bgfx.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace cad::render {

using kernel::Error;
using kernel::ErrorCode;

namespace {

/// What render/shaders/ui/vs_ui.sc reads, in order, and where each lands. The names are libgui's
/// (libgui_vertex_attribute_name), because that is the vocabulary the layout arrives in; the check
/// in `create` is what makes a renamed or resized attribute a startup error rather than a frame of
/// garbage.
struct Expected {
    const char* name;
    std::uint32_t floats;
    bgfx::Attrib::Enum slot;
};
constexpr Expected kLayout[] = {
    {"pos", 2, bgfx::Attrib::Position},       {"local", 2, bgfx::Attrib::TexCoord0},
    {"uv", 2, bgfx::Attrib::TexCoord1},       {"color", 4, bgfx::Attrib::Color0},
    {"border_color", 4, bgfx::Attrib::Color1}, {"clip", 4, bgfx::Attrib::TexCoord2},
    {"params", 4, bgfx::Attrib::TexCoord3},   {"half_size", 2, bgfx::Attrib::TexCoord4},
    {"seg", 4, bgfx::Attrib::TexCoord5},
};

/// The UI draws after the scene's views (0 shaded, 1 pick, 2 blit) and one view per window, so a
/// torn-off panel's window is a view of its own. 64 windows is far past any real layout.
constexpr bgfx::ViewId kFirstUiView = 16;
constexpr std::uint32_t kMaxSurfaces = 64;
/// capture()'s two views, after every window's: the draw, then the copy out of it.
constexpr bgfx::ViewId kCaptureView = kFirstUiView + kMaxSurfaces;
constexpr bgfx::ViewId kCaptureBlitView = kCaptureView + 1;

std::uint32_t rgba8(const float c[4]) {
    const auto u8 = [](float f) { return std::uint32_t(std::lround(std::clamp(f, 0.0f, 1.0f) * 255.0f)); };
    return (u8(c[0]) << 24) | (u8(c[1]) << 16) | (u8(c[2]) << 8) | u8(c[3]);
}

}  // namespace

struct BgfxUiPass::Impl {
    bgfx::VertexLayout layout;
    std::uint32_t stride = 0;
    bgfx::ProgramHandle program = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle uScreen = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle sTex = BGFX_INVALID_HANDLE;

    /// The glyph atlas, shared: libgui gives every window the same one (libgui_ui_new_sharing_fonts).
    struct Page {
        bgfx::TextureHandle texture = BGFX_INVALID_HANDLE;
        std::uint32_t size = 0;
        std::uint64_t version = UINT64_MAX;
    };
    std::vector<Page> atlas;   ///< one per libgui atlas page, by page index

    struct Surface {
        bgfx::FrameBufferHandle fb = BGFX_INVALID_HANDLE;  ///< invalid for the backbuffer
        std::uint32_t w = 0, h = 0;
        bgfx::ViewId view = 0;
    };
    std::unordered_map<void*, Surface> surfaces;
    std::uint32_t nextView = 0;

    HostTextureFn hostTexture = nullptr;
    void* hostUser = nullptr;
    std::vector<bgfx::TextureHandle> images;  ///< createImage's, destroyed with the pass

    Surface* surfaceFor(void* key, std::uint32_t w, std::uint32_t h) {
        auto it = surfaces.find(key);
        if (it == surfaces.end()) {
            if (nextView >= kMaxSurfaces) return nullptr;
            it = surfaces.emplace(key, Surface{BGFX_INVALID_HANDLE, 0, 0, bgfx::ViewId(kFirstUiView + nextView++)})
                     .first;
        }
        Surface& s = it->second;
        // The backbuffer is sized by bgfx::reset, which the backend owns; a surface of our own is
        // a swap chain we recreate when its window resizes.
        if (key != nullptr && (s.w != w || s.h != h || !bgfx::isValid(s.fb))) {
            if (bgfx::isValid(s.fb)) bgfx::destroy(s.fb);
            s.fb = bgfx::createFrameBuffer(key, std::uint16_t(w), std::uint16_t(h));
        }
        s.w = w;
        s.h = h;
        return &s;
    }

    void uploadAtlas(const UiFrame& f) {
        if (atlas.size() < f.atlasPages.size()) atlas.resize(f.atlasPages.size());
        for (std::size_t i = 0; i < f.atlasPages.size(); ++i) {
            const UiFrame::AtlasPage& in = f.atlasPages[i];
            Page& p = atlas[i];
            if (in.size == 0 || in.data == nullptr) {
                // A released slot. libgui never draws from it, so neither does anything here.
                if (bgfx::isValid(p.texture)) bgfx::destroy(p.texture);
                p = Page{};
                continue;
            }
            if (in.version == p.version && in.size == p.size) continue;
            const bgfx::Memory* mem = bgfx::copy(in.data, in.size * in.size);
            if (!bgfx::isValid(p.texture) || p.size != in.size) {
                if (bgfx::isValid(p.texture)) bgfx::destroy(p.texture);
                p.texture = bgfx::createTexture2D(std::uint16_t(in.size), std::uint16_t(in.size), false, 1,
                                                  bgfx::TextureFormat::R8,
                                                  BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP, nullptr);
                p.size = in.size;
            }
            bgfx::updateTexture2D(p.texture, 0, 0, 0, 0, std::uint16_t(in.size), std::uint16_t(in.size), mem);
            p.version = in.version;
        }
    }

    /// Draws a frame into one view: what submit and capture share.
    void record(const UiFrame&, bgfx::ViewId, bgfx::FrameBufferHandle, std::uint32_t w, std::uint32_t h);

    [[nodiscard]] bgfx::TextureHandle page(std::uint64_t index) const {
        return index < atlas.size() ? atlas[index].texture : bgfx::TextureHandle{bgfx::kInvalidHandle};
    }
};

BgfxUiPass::BgfxUiPass(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

BgfxUiPass::~BgfxUiPass() {
    if (!impl_) return;
    for (auto& [key, s] : impl_->surfaces)
        if (bgfx::isValid(s.fb)) bgfx::destroy(s.fb);
    for (auto& p : impl_->atlas)
        if (bgfx::isValid(p.texture)) bgfx::destroy(p.texture);
    for (auto t : impl_->images) bgfx::destroy(t);
    if (bgfx::isValid(impl_->program)) bgfx::destroy(impl_->program);
    if (bgfx::isValid(impl_->uScreen)) bgfx::destroy(impl_->uScreen);
    if (bgfx::isValid(impl_->sTex)) bgfx::destroy(impl_->sTex);
}

kernel::Result<std::unique_ptr<IUiPass>> BgfxUiPass::create(std::span<const UiAttribute> layout,
                                                            std::uint32_t stride) {
    const auto expectedCount = std::size(kLayout);
    if (layout.size() != expectedCount) {
        return Error{ErrorCode::Unsupported, "The UI's vertex format is not the one this renderer draws.",
                     "expected " + std::to_string(expectedCount) + " attributes, got " +
                         std::to_string(layout.size())};
    }
    auto impl = std::make_unique<Impl>();
    impl->layout.begin();
    for (std::size_t i = 0; i < expectedCount; ++i) {
        const auto& want = kLayout[i];
        const auto& got = layout[i];
        if (got.name != want.name || got.floats != want.floats || got.offset != impl->layout.getStride()) {
            impl->layout.end();
            return Error{ErrorCode::Unsupported, "The UI's vertex format is not the one this renderer draws.",
                         "attribute " + std::to_string(i) + ": expected '" + want.name + "' (" +
                             std::to_string(want.floats) + " floats at " +
                             std::to_string(impl->layout.getStride()) + "), got '" + got.name + "' (" +
                             std::to_string(got.floats) + " floats at " + std::to_string(got.offset) + ")"};
        }
        impl->layout.add(want.slot, std::uint8_t(want.floats), bgfx::AttribType::Float);
    }
    impl->layout.end();
    if (impl->layout.getStride() != stride) {
        return Error{ErrorCode::Unsupported, "The UI's vertex format is not the one this renderer draws.",
                     "stride " + std::to_string(stride) + ", attributes add up to " +
                         std::to_string(impl->layout.getStride())};
    }
    impl->stride = stride;

    bgfx::ShaderHandle vs = detail::loadShaderBinary("vs_ui");
    bgfx::ShaderHandle fs = detail::loadShaderBinary("fs_ui");
    if (!bgfx::isValid(vs) || !bgfx::isValid(fs)) {
        if (bgfx::isValid(vs)) bgfx::destroy(vs);
        if (bgfx::isValid(fs)) bgfx::destroy(fs);
        return Error{ErrorCode::Unsupported, "The interface's shaders could not be loaded.",
                     "vs_ui/fs_ui missing beside the scene's shaders"};
    }
    impl->program = bgfx::createProgram(vs, fs, true);
    impl->uScreen = bgfx::createUniform("u_screen", bgfx::UniformType::Vec4);
    impl->sTex = bgfx::createUniform("s_tex", bgfx::UniformType::Sampler);
    return std::unique_ptr<IUiPass>(new BgfxUiPass(std::move(impl)));
}

void BgfxUiPass::setHostTextures(HostTextureFn fn, void* user) {
    impl_->hostTexture = fn;
    impl_->hostUser = user;
}

void BgfxUiPass::releaseSurface(void* surface) {
    auto it = impl_->surfaces.find(surface);
    if (it == impl_->surfaces.end()) return;
    if (bgfx::isValid(it->second.fb)) bgfx::destroy(it->second.fb);
    // The view id is not reused: a torn-off window is rare, and 64 is far more than a session opens.
    impl_->surfaces.erase(it);
}

void BgfxUiPass::submit(const UiFrame& f, void* surface, std::uint32_t pixelWidth, std::uint32_t pixelHeight) {
    Impl::Surface* s = impl_->surfaceFor(surface, std::max(pixelWidth, 1u), std::max(pixelHeight, 1u));
    if (s == nullptr) return;
    impl_->record(f, s->view, s->fb, s->w, s->h);
}

void BgfxUiPass::Impl::record(const UiFrame& f, bgfx::ViewId view, bgfx::FrameBufferHandle fb, std::uint32_t w,
                              std::uint32_t h) {
    Impl& im = *this;
    bgfx::setViewFrameBuffer(view, fb);
    bgfx::setViewRect(view, 0, 0, std::uint16_t(w), std::uint16_t(h));
    bgfx::setViewClear(view, BGFX_CLEAR_COLOR, rgba8(f.clear));
    // Submission order IS paint order for a UI; the default sort would reorder by state.
    bgfx::setViewMode(view, bgfx::ViewMode::Sequential);
    bgfx::touch(view);

    im.uploadAtlas(f);
    if (f.vertexCount == 0 || f.indices.empty()) return;
    // A frame the transient pool cannot hold is not drawn at all rather than drawn in part. libgui
    // can cut its mesh to fit (libgui_set_mesh_limits); the shell sets that from these numbers.
    if (bgfx::getAvailTransientVertexBuffer(f.vertexCount, im.layout) < f.vertexCount ||
        bgfx::getAvailTransientIndexBuffer(std::uint32_t(f.indices.size()), true) < f.indices.size())
        return;

    bgfx::TransientVertexBuffer tvb;
    bgfx::TransientIndexBuffer tib;
    bgfx::allocTransientVertexBuffer(&tvb, f.vertexCount, im.layout);
    bgfx::allocTransientIndexBuffer(&tib, std::uint32_t(f.indices.size()), true);
    std::memcpy(tvb.data, f.vertices.data(), std::size_t(f.vertexCount) * im.stride);
    std::memcpy(tib.data, f.indices.data(), f.indices.size_bytes());

    const float screen[4] = {f.logicalWidth, f.logicalHeight, f.scale, 0.0f};
    for (const UiBatch& b : f.batches) {
        bgfx::TextureHandle t = im.page(b.texture);   // a glyph batch names its atlas page
        if (b.host) {
            const TextureId id = im.hostTexture ? im.hostTexture(b.texture, im.hostUser) : TextureId::None;
            if (id == TextureId::None) continue;
            t = detail::toBgfxTexture(id);
        }
        if (!bgfx::isValid(t) || b.indexCount == 0) continue;
        bgfx::setUniform(im.uScreen, screen);
        bgfx::setTexture(0, im.sTex, t);
        bgfx::setVertexBuffer(0, &tvb);
        bgfx::setIndexBuffer(&tib, b.firstIndex, b.indexCount);
        bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A |
                       BGFX_STATE_BLEND_FUNC(BGFX_STATE_BLEND_ONE, BGFX_STATE_BLEND_INV_SRC_ALPHA));
        bgfx::submit(view, im.program);
    }
}

kernel::Result<std::vector<std::uint8_t>> BgfxUiPass::capture(const UiFrame& f, std::uint32_t w, std::uint32_t h) {
    if (w == 0 || h == 0 || w > 8192 || h > 8192)
        return Error{ErrorCode::InvalidInput, "There is nothing to capture.", "a target of zero or huge size"};
    const auto caps = bgfx::getCaps()->supported;
    if ((caps & BGFX_CAPS_TEXTURE_BLIT) == 0 || (caps & BGFX_CAPS_TEXTURE_READ_BACK) == 0)
        return Error{ErrorCode::Unsupported, "This graphics device cannot read textures back."};

    // RGBA8 and not an sRGB view: libgui's values are already sRGB-encoded, like its reference's.
    const bgfx::TextureHandle target = bgfx::createTexture2D(std::uint16_t(w), std::uint16_t(h), false, 1,
                                                             bgfx::TextureFormat::RGBA8, BGFX_TEXTURE_RT);
    const bgfx::FrameBufferHandle fb = bgfx::createFrameBuffer(1, &target, false);
    const bgfx::TextureHandle readback = bgfx::createTexture2D(
        std::uint16_t(w), std::uint16_t(h), false, 1, bgfx::TextureFormat::RGBA8,
        BGFX_TEXTURE_BLIT_DST | BGFX_TEXTURE_READ_BACK);

    impl_->record(f, kCaptureView, fb, w, h);
    bgfx::blit(kCaptureBlitView, readback, 0, 0, target);
    std::vector<std::uint8_t> pixels(std::size_t(w) * h * 4);
    const std::uint32_t ready = bgfx::readTexture(readback, pixels.data());
    bool done = false;
    for (int guard = 0; guard < 16 && !done; ++guard) done = bgfx::frame() >= ready;

    bgfx::destroy(fb);
    bgfx::destroy(target);
    bgfx::destroy(readback);
    if (!done) return Error{ErrorCode::Internal, "The interface capture never became ready.", "waited 16 frames"};
    return pixels;
}

}  // namespace cad::render

namespace cad::render {

TextureId BgfxUiPass::createImage(std::span<const std::uint8_t> rgba, std::uint32_t w, std::uint32_t h) {
    if (w == 0 || h == 0 || w > 16384 || h > 16384 || rgba.size() != std::size_t(w) * h * 4) return TextureId::None;
    const bgfx::TextureHandle t = bgfx::createTexture2D(std::uint16_t(w), std::uint16_t(h), false, 1,
                                                        bgfx::TextureFormat::RGBA8, BGFX_SAMPLER_NONE,
                                                        bgfx::copy(rgba.data(), std::uint32_t(rgba.size())));
    if (!bgfx::isValid(t)) return TextureId::None;
    impl_->images.push_back(t);
    return detail::toTextureId(t);
}

}  // namespace cad::render
