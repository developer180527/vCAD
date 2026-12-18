/// The fallback chain and the start-up marker (ADR 0012, step 8), with renderers built to fail.
///
/// None of these needs a GPU except the last, which skips without one. The renderers here are fakes
/// in a table of the test's own, passed to createRenderer through RendererSearch::from: what is
/// under test is the search, not any backend.

#include "cad/app/Controller.h"
#include "cad/render/Renderer.h"

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#define getpid _getpid
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace cad;
namespace fs = std::filesystem;

namespace {

class FakeRenderer final : public render::IRenderer {
public:
    explicit FakeRenderer(std::string id) : id_(std::move(id)) {}
    render::Backend handle() noexcept override { return {}; }
    render::RendererInfo info() const override { return {id_, "fake", false}; }
    render::TextureId sceneTexture() const override { return render::TextureId::None; }
    void resizeSurface(std::uint32_t, std::uint32_t) override {}
    kernel::Result<std::vector<std::uint8_t>> captureFrame() override { return std::vector<std::uint8_t>{}; }

private:
    std::string id_;
};

// What the "peek" renderer saw in the marker file while it was being created.
std::string g_markerPath, g_seenDuringCreate;
// Set in the forked child only: there, "dies" ends the process inside create(), as a driver crash
// does. In the test process it must never get that far; if it is called, it says so.
bool g_inChild = false, g_diesCalled = false;

std::string readFile(const std::string& path) {
    std::ifstream in(path);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

kernel::Result<std::unique_ptr<render::IRenderer>> good(const render::RendererConfig&) {
    return std::unique_ptr<render::IRenderer>(std::make_unique<FakeRenderer>("good"));
}
kernel::Result<std::unique_ptr<render::IRenderer>> broken(const render::RendererConfig&) {
    return kernel::Error{kernel::ErrorCode::Internal, "Broken renderer.", "built to fail"};
}
bool unavailable(std::string* why) {
    *why = "not on this machine";
    return false;
}
kernel::Result<std::unique_ptr<render::IRenderer>> peek(const render::RendererConfig&) {
    g_seenDuringCreate = readFile(g_markerPath);
    return std::unique_ptr<render::IRenderer>(std::make_unique<FakeRenderer>("peek"));
}
kernel::Result<std::unique_ptr<render::IRenderer>> dies(const render::RendererConfig&) {
    if (g_inChild) std::_Exit(3);   // no destructors, no flush, nothing settled: a crash
    g_diesCalled = true;
    return kernel::Error{kernel::ErrorCode::Internal, "dies was called", "it should have been skipped"};
}

const render::RendererFactory kAbsent{"absent", "Absent", 30, unavailable, good};
const render::RendererFactory kBroken{"broken", "Broken", 20, nullptr, broken};
const render::RendererFactory kGood{"good", "Good", 10, nullptr, good};
const render::RendererFactory kPeek{"peek", "Peek", 10, nullptr, peek};
const render::RendererFactory kDies{"dies", "Dies", 40, nullptr, dies};

/// A marker file of the test's own: ctest runs tests in parallel.
std::string markerFile(const char* name) {
    const fs::path p = fs::temp_directory_path() / ("vcad_marker_" + std::string(name) + "_" +
                                                    std::to_string(static_cast<long>(::getpid())));
    fs::remove(p);
    return p.string();
}

render::RendererSearch searchOf(std::span<const render::RendererFactory> table,
                                std::vector<render::RendererAttempt>* attempts,
                                render::StartupMarker* marker = nullptr, std::string_view preferred = {}) {
    render::RendererSearch s;
    s.from = table;
    s.attempts = attempts;
    s.marker = marker;
    s.preferred = preferred;
    return s;
}

}  // namespace

TEST_CASE("nothing asked for: the first renderer that comes up, every other one's reason kept",
          "[render][fallback]") {
    const render::RendererFactory table[] = {kAbsent, kBroken, kGood};
    std::vector<render::RendererAttempt> attempts;
    auto r = render::createRenderer({}, searchOf(table, &attempts));

    REQUIRE(r.ok());
    CHECK(r.value()->info().id == "good");
    REQUIRE(attempts.size() == 3);   // in priority order, each with what happened
    CHECK((attempts[0].id == "absent" && !attempts[0].ok && attempts[0].reason == "not on this machine"));
    CHECK((attempts[1].id == "broken" && !attempts[1].ok && attempts[1].reason.find("built to fail") != std::string::npos));
    CHECK((attempts[2].id == "good" && attempts[2].ok));
}

TEST_CASE("when none comes up, the error carries every renderer's reason", "[render][fallback]") {
    const render::RendererFactory table[] = {kAbsent, kBroken};
    auto r = render::createRenderer({}, searchOf(table, nullptr));
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().detail.find("absent: not on this machine") != std::string::npos);
    CHECK(r.error().detail.find("broken: ") != std::string::npos);
}

TEST_CASE("a renderer asked for that fails is an error, and nothing else is tried", "[render][fallback]") {
    const render::RendererFactory table[] = {kBroken, kGood};
    std::vector<render::RendererAttempt> attempts;
    auto r = render::createRenderer({}, searchOf(table, &attempts, nullptr, "broken"));
    REQUIRE_FALSE(r.ok());
    REQUIRE(attempts.size() == 1);
    CHECK(attempts[0].id == "broken");
}

TEST_CASE("the marker says which renderer is starting before it starts, and is cleared by a failure",
          "[render][fallback][marker]") {
    g_markerPath = markerFile("starting");
    {
        render::StartupMarker marker(g_markerPath);
        const render::RendererFactory table[] = {kPeek};
        auto r = render::createRenderer({}, searchOf(table, nullptr, &marker));
        REQUIRE(r.ok());
        CHECK(g_seenDuringCreate == "starting peek\n");    // on disk while create() ran
        CHECK(readFile(g_markerPath) == "starting peek\n");   // and still: no frame has ended yet
        marker.settled();
        CHECK_FALSE(fs::exists(g_markerPath));   // nothing to remember: no file at all
    }
    {
        render::StartupMarker marker(g_markerPath);
        const render::RendererFactory table[] = {kBroken};
        CHECK_FALSE(render::createRenderer({}, searchOf(table, nullptr, &marker)).ok());
        // An error is not a crash: it is not remembered against the renderer.
        CHECK_FALSE(fs::exists(g_markerPath));
        CHECK(render::StartupMarker(g_markerPath).crashedRenderers().empty());
    }
}

TEST_CASE("a renderer that kills the process while starting is skipped at the next launch",
          "[render][fallback][marker]") {
#if defined(_WIN32)
    SKIP("needs fork(): the crash has to happen in a process of its own");
#else
    const std::string file = markerFile("crash");
    const render::RendererFactory table[] = {kDies, kGood};

    // Launch 1, in a child: "dies" is tried first and takes the process down inside create().
    const pid_t child = ::fork();
    REQUIRE(child >= 0);
    if (child == 0) {
        g_inChild = true;
        render::StartupMarker marker(file);
        (void)render::createRenderer({}, searchOf(table, nullptr, &marker));
        std::_Exit(0);   // not reached: dies ends the process first
    }
    int status = 0;
    REQUIRE(::waitpid(child, &status, 0) == child);
    REQUIRE((WIFEXITED(status) && WEXITSTATUS(status) == 3));   // it died where a driver would
    CHECK(readFile(file) == "starting dies\n");                   // and left the marker behind

    // Launch 2: the marker names it, so it is skipped and the next renderer comes up.
    render::StartupMarker marker(file);
    CHECK(marker.crashed("dies"));
    CHECK(readFile(file) == "crashed dies\n");   // recorded at once, in case this launch dies too
    std::vector<render::RendererAttempt> attempts;
    g_diesCalled = false;
    auto r = render::createRenderer({}, searchOf(table, &attempts, &marker));
    REQUIRE(r.ok());
    CHECK(r.value()->info().id == "good");
    CHECK_FALSE(g_diesCalled);
    REQUIRE(attempts.size() == 2);
    CHECK((attempts[0].id == "dies" && !attempts[0].ok));
    CHECK(attempts[0].reason.find("crashed") != std::string::npos);
    CHECK(attempts[0].reason.find(file) != std::string::npos);   // and how to try it again
    marker.settled();
    CHECK(readFile(file) == "crashed dies\n");   // good settled; the crash is still remembered

    // Asked for by name, it is an error naming the marker, not a second crash.
    attempts.clear();
    auto asked = render::createRenderer({}, searchOf(table, &attempts, &marker, "dies"));
    REQUIRE_FALSE(asked.ok());
    CHECK_FALSE(g_diesCalled);
    CHECK(asked.error().detail.find(file) != std::string::npos);

    // Forgotten -- a settings page's "try again" -- it is tried once more.
    marker.forget("dies");
    CHECK_FALSE(fs::exists(file));
    (void)render::createRenderer({}, searchOf(table, nullptr, &marker, "dies"));
    CHECK(g_diesCalled);
    fs::remove(file);
#endif
}

TEST_CASE("the controller skips a renderer the marker says crashed, and says so", "[render][fallback][marker]") {
    const std::string file = markerFile("controller");
    const std::string only = render::renderers().front().id;
    {
        std::ofstream(file) << "crashed " << only << "\n";
    }
    app::Controller controller;
    controller.setStartupMarker(file);
    REQUIRE(controller.crashedRenderers() == std::vector<std::string>{only});

    auto r = controller.attachRenderer(64, 64);
    if (render::renderers().size() == 1) {
        // This build's only renderer crashed last time: nothing is left to try, and the error
        // says why rather than crashing again.
        REQUIRE_FALSE(r.ok());
        CHECK(r.error().detail.find("crashed") != std::string::npos);
    }
    REQUIRE_FALSE(controller.rendererAttempts().empty());
    CHECK(controller.rendererAttempts().front().id == only);
    CHECK_FALSE(controller.rendererAttempts().front().ok);
    fs::remove(file);
}

TEST_CASE("the controller clears the marker when the first frame ends", "[render][fallback][marker][gpu]") {
    const std::string file = markerFile("settle");
#if defined(CAD_SHADER_DIR)
    render::setShaderDirectory(CAD_SHADER_DIR);
#endif
    app::Controller controller;
    controller.setStartupMarker(file);
    auto r = controller.attachRenderer(64, 64);
    if (!r) SKIP("no GPU renderer starts here: " << r.error().message);
    // Up, but no frame yet: a crash in the first present must still be caught.
    const std::string id = controller.rendererAttempts().back().id;
    CHECK(readFile(file) == "starting " + id + "\n");
    // A second viewport setting the marker again must not read this process's own line as a crash.
    controller.setStartupMarker(file);
    CHECK(controller.crashedRenderers().empty());
    CHECK(readFile(file) == "starting " + id + "\n");
    REQUIRE(controller.renderFrame().ok());
    CHECK_FALSE(fs::exists(file));
}

TEST_CASE("a controller that shuts down before its first frame has not crashed", "[render][fallback][marker][gpu]") {
    // The marker is for a renderer that takes the PROCESS down. A shell that brings the renderer up,
    // then fails at something else and exits normally -- the libgui shell when its interface shaders
    // are missing, a window closed before it ever painted -- unwinds through this destructor, and
    // nothing that unwinds crashed. Left behind, its "starting" line was read at the next launch as a
    // crash of the only renderer, and every launch after that refused to start.
    const std::string file = markerFile("shutdown");
#if defined(CAD_SHADER_DIR)
    render::setShaderDirectory(CAD_SHADER_DIR);
#endif
    {
        app::Controller controller;
        controller.setStartupMarker(file);
        auto r = controller.attachRenderer(64, 64);
        if (!r) SKIP("no GPU renderer starts here: " << r.error().message);
        REQUIRE(fs::exists(file));   // up, no frame yet: still starting
    }
    CHECK_FALSE(fs::exists(file));
    CHECK(render::StartupMarker(file).crashedRenderers().empty());
}
