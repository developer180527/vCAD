#pragma once
// A renderer, without saying which (ADR 0012).
//
// Backend.h is the seam a renderer is drawn THROUGH: three POD interfaces. This is the object that
// owns them, and the only way anything above `render/` gets one. No backend's type appears in this
// header, and none may be named above `render/`: a user whose machine cannot run one renderer is
// given another, and that only works if nothing was written against a particular one.

#include "cad/kernel/Result.h"
#include "cad/render/Backend.h"
#include "cad/render/UiPass.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cad::render {

/// What the SHELL has to draw into: its own view, never a layer or a swap chain (ADR 0012).
/// Turning a view into what a graphics API presents to -- a CAMetalLayer for bgfx, a surface
/// descriptor for WebGPU -- is each renderer's work, and the renderer owns whatever it makes.
struct NativeSurface {
    void* view = nullptr;       ///< NSView / UIView / HWND / X11 Window. Null: offscreen.
    void* display = nullptr;    ///< X11 Display; null elsewhere
    std::uint32_t width = 0;    ///< pixels
    std::uint32_t height = 0;
    double scale = 1.0;         ///< pixels per point
};

struct RendererConfig {
    /// Where to present. A null view renders offscreen: into a framebuffer, with readback, and no
    /// window (on macOS the renderer still makes itself a layer to get a device).
    NativeSurface surface;

    /// The scene's own target, in pixels.
    Viewport viewport;

    /// Ask the renderer for one graphics API by name ("metal", "vulkan", "d3d12"; "noop" validates
    /// and draws nothing). Empty lets it choose, which is what a shell wants.
    std::string api;

    /// Present to `surface` AND render the scene into a texture, for a shell that draws the
    /// viewport as one widget among others (shell_libgui). The surface is the whole window, sized
    /// by IRenderer::resizeSurface; `viewport` is the scene's own target, sized to the widget.
    /// Otherwise the surface IS the viewport, and follows IFrameSink::resize.
    bool sceneToTexture = false;

    [[nodiscard]] bool offscreen() const noexcept { return surface.view == nullptr; }

    /// Where this renderer's compiled shaders are. Empty: the process default, setShaderDirectory.
    std::string shaderDirectory;

    /// Depth bias applied to edges, in NDC. Tuned by eye at 1e-4; too small z-fights, too large
    /// makes edges float visibly off silhouettes.
    float edgeDepthBias = 1.5e-4f;
    /// Ambient floor. CAD models are untextured, so this is most of what stops unlit faces reading
    /// as holes.
    float ambient = 0.35f;
};

/// What came up. For a person to read (About, the status bar, a bug report) and for the two facts
/// the layers above genuinely need.
struct RendererInfo {
    std::string id;                 ///< which renderer: "bgfx". Matches RendererFactory::id
    std::string api;                ///< which graphics API it is on: "Metal", "Vulkan", "Noop"
    /// NDC depth convention. Feed it to CameraController: getting it wrong depth-clips the whole
    /// scene and draws nothing, with no error.
    bool homogeneousDepth = false;
    /// Errors the graphics API's validation has reported since this renderer started. Each is a bug
    /// in the renderer, logged as it happens and never fatal to the application; tests require 0.
    /// A renderer without validation, or with it compiled out, reports 0.
    std::uint64_t validationErrors = 0;
};

class IRenderer {
public:
    virtual ~IRenderer() = default;

    /// The three seam interfaces. Valid for as long as the renderer is.
    [[nodiscard]] virtual Backend handle() noexcept = 0;
    [[nodiscard]] virtual RendererInfo info() const = 0;

    /// The texture the scene rendered into, in sceneToTexture mode; TextureId::None otherwise.
    /// Changes when the viewport resizes, so read it every frame.
    [[nodiscard]] virtual TextureId sceneTexture() const = 0;

    /// Resizes the surface -- the native layer and the swap chain, in that order -- in sceneToTexture
    /// mode, where the window and the scene differ in size. In pixels. Otherwise a no-op: the
    /// surface follows the viewport.
    virtual void resizeSurface(std::uint32_t width, std::uint32_t height) = 0;

    /// Reads the scene's colour buffer back as tightly packed RGBA8. The golden-image hook.
    virtual kernel::Result<std::vector<std::uint8_t>> captureFrame() = 0;

    /// This renderer's interface pass, for a shell that draws its own interface (shell_libgui).
    /// `layout` and `stride` describe the vertices the shell will hand it; a layout the pass's
    /// shader does not read is refused, naming the attribute. The pass must not outlive the renderer.
    ///
    /// The default refuses: a renderer that has no interface pass says so, by name, rather than
    /// leaving a window whose chrome never draws.
    virtual kernel::Result<std::unique_ptr<IUiPass>> createUiPass(std::span<const UiAttribute> layout,
                                                                  std::uint32_t stride);
};

/// One renderer this build contains.
struct RendererFactory {
    const char* id;        ///< stable: what --renderer, CAD_RENDERER and a saved preference name
    const char* label;     ///< for a settings page
    int priority;          ///< higher is tried first when nothing was asked for
    /// Whether it is worth trying here, WITHOUT creating a device. Null means always.
    bool (*available)(std::string* why);
    /// Brings it up. A renderer that would draw nothing has FAILED and must say so: bgfx's Noop
    /// initialises happily and renders blank, and that has cost this project days, twice.
    kernel::Result<std::unique_ptr<IRenderer>> (*create)(const RendererConfig&);
};

/// Every renderer compiled into this build, highest priority first. A plain table rather than
/// self-registering statics: a static library's unreferenced objects are dropped by the linker, and
/// a renderer that is silently not there is the worst way to find that out.
[[nodiscard]] std::span<const RendererFactory> renderers();

/// One entry per renderer tried, in order, whether or not it worked.
struct RendererAttempt {
    std::string id;
    bool ok = false;
    std::string reason;   ///< why not, or empty
};

/// Brings up a renderer.
///
/// `preferred` names one (a command-line flag, a saved setting). Empty falls back to $CAD_RENDERER,
/// and failing that every renderer is tried in priority order and the first that comes up wins.
///
/// A renderer that was ASKED FOR and fails is an error; nothing else is tried. Someone who asked
/// for one renderer and silently got another has been lied to about what they are looking at.
kernel::Result<std::unique_ptr<IRenderer>> createRenderer(const RendererConfig&,
                                                          std::string_view preferred = {},
                                                          std::vector<RendererAttempt>* attempts = nullptr);

/// Remembers, across launches, a renderer that took the process down while it was starting
/// (ADR 0012, Decision 1).
///
/// A driver can crash inside device creation, where no error is returned and nothing after the
/// crash runs. So the marker is written BEFORE a renderer is tried and removed once it has settled
/// (the first frame ended). One still there at the next launch means that renderer killed the last
/// one: it is recorded as crashed and skipped from then on, so a machine where it crashes still
/// reaches the next renderer instead of crashing at every start.
///
/// The file is plain text beside the application's settings, one line per fact ("crashed librhi",
/// "starting bgfx"). A default-constructed marker, or one whose file cannot be written, remembers
/// nothing and changes nothing: a marker that fails must never stop the application starting.
class StartupMarker {
public:
    StartupMarker() = default;
    /// Reads `file`, if it exists. A renderer it says was starting is now a crashed one.
    explicit StartupMarker(std::filesystem::path file);

    [[nodiscard]] const std::filesystem::path& file() const noexcept { return file_; }
    [[nodiscard]] bool crashed(std::string_view id) const;
    [[nodiscard]] const std::vector<std::string>& crashedRenderers() const noexcept { return crashed_; }

    /// Before trying `id`. Written through to the file before returning.
    void starting(std::string_view id);
    /// `id` is not starting any more: it failed with an error, or it came up and ended a frame.
    void settled();
    /// Try `id` again: a settings page's "retry", after a driver update.
    void forget(std::string_view id);

private:
    void write() const;

    std::filesystem::path file_;
    std::vector<std::string> crashed_;
    std::string starting_;
};

/// How to look for a renderer: createRenderer's arguments beyond the configuration.
struct RendererSearch {
    /// As createRenderer's `preferred`: asked for by name, that one or an error.
    std::string_view preferred;
    std::vector<RendererAttempt>* attempts = nullptr;
    /// Skips renderers that crashed a previous launch, and records the one being tried. The caller
    /// calls `settled()` once a frame has ended. Null: no memory across launches.
    StartupMarker* marker = nullptr;
    /// The renderers to search, highest priority first. Empty: this build's, renderers(). Tests pass
    /// their own, with renderers built to fail.
    std::span<const RendererFactory> from;
};

/// createRenderer, with a start-up marker and a table to search.
///
/// A renderer that crashed a previous launch is skipped, with the reason in its attempt; asked for
/// by name, it is an error naming the marker file, rather than a second crash.
kernel::Result<std::unique_ptr<IRenderer>> createRenderer(const RendererConfig&, const RendererSearch&);

/// The process default for RendererConfig::shaderDirectory: the folder holding the compiled shaders,
/// which a shell sets once to the one beside its executable. $CAD_SHADER_DIR overrides both.
///
/// Process-wide because the shells that need it set it in main(), before any document or
/// controller exists to carry it.
void setShaderDirectory(std::string);
[[nodiscard]] const std::string& shaderDirectory();

}  // namespace cad::render
