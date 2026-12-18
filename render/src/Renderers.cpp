#include "cad/render/Renderer.h"

#include "cad/render/BgfxBackend.h"
#include "cad/log/Log.h"
#if defined(CAD_HAVE_LIBRHI)
#include "librhi/LibrhiRenderer.h"
#endif

#include <algorithm>
#include <array>
#include <cstdlib>

namespace cad::render {

using kernel::Error;
using kernel::ErrorCode;

namespace {

kernel::Result<std::unique_ptr<IRenderer>> createBgfx(const RendererConfig& config) {
    auto backend = std::make_unique<BgfxBackend>();
    if (auto r = backend->initialise(config); !r) return r.error();

    // Noop is not a failure to bgfx: it validates every call and draws nothing, so init succeeds
    // and the frame comes back blank with no error anywhere. Refused here, for every caller, unless
    // it is what was asked for. A viewport that silently renders nothing is the single most
    // expensive bug this project has had, twice.
    if (config.api != "noop" && backend->rendererName() == "Noop") {
        backend->shutdown();
        return Error{ErrorCode::Internal, "No GPU renderer available; the viewport would draw nothing.",
                     "bgfx selected the Noop renderer"};
    }
    return std::unique_ptr<IRenderer>(std::move(backend));
}

#if defined(CAD_HAVE_LIBRHI)
kernel::Result<std::unique_ptr<IRenderer>> createLibrhi(const RendererConfig& config) {
    auto renderer = std::make_unique<LibrhiRenderer>();
    if (auto r = renderer->initialise(config); !r) return r.error();
    return std::unique_ptr<IRenderer>(std::move(renderer));
}
#endif

// Highest priority first. librhi first wherever it is built (ADR 0012, phase 6): it draws the same
// pictures as bgfx to the byte, picks the same elements, presents and draws the interface. bgfx is
// what a machine gets where librhi cannot start -- no Metal 4 or Vulkan 1.3 device, no shaders for
// its API, or a crash at the last start-up (StartupMarker) -- and what CAD_RENDERER=bgfx asks for.
constexpr std::array kRenderers{
#if defined(CAD_HAVE_LIBRHI)
    RendererFactory{"librhi", "librhi", 20, nullptr, createLibrhi},
#endif
    RendererFactory{"bgfx", "bgfx", 10, nullptr, createBgfx},
};

}  // namespace

std::span<const RendererFactory> renderers() { return kRenderers; }

kernel::Result<std::unique_ptr<IUiPass>> IRenderer::createUiPass(std::span<const UiAttribute>, std::uint32_t) {
    return Error{ErrorCode::Unsupported, "This renderer cannot draw the interface.",
                 "the '" + info().id + "' renderer has no interface pass"};
}

kernel::Result<std::unique_ptr<IRenderer>> createRenderer(const RendererConfig& config,
                                                          std::string_view preferred,
                                                          std::vector<RendererAttempt>* attempts) {
    RendererSearch search;
    search.preferred = preferred;
    search.attempts = attempts;
    return createRenderer(config, search);
}

kernel::Result<std::unique_ptr<IRenderer>> createRenderer(const RendererConfig& config,
                                                          const RendererSearch& search) {
    const std::span<const RendererFactory> table = search.from.empty() ? renderers() : search.from;
    StartupMarker* marker = search.marker;
    const auto record = [&](std::string_view id, bool ok, std::string reason) {
        if (search.attempts != nullptr) search.attempts->push_back({std::string(id), ok, std::move(reason)});
    };
    const auto findIn = [&](std::string_view id) -> const RendererFactory* {
        const auto it = std::find_if(table.begin(), table.end(), [&](const RendererFactory& f) { return id == f.id; });
        return it == table.end() ? nullptr : &*it;
    };
    const auto crashedReason = [&](std::string_view id) {
        return "it crashed a previous launch while starting; to try it again, delete " +
               (marker ? marker->file().string() : std::string("the start-up marker")) + " (" + std::string(id) + ")";
    };
    // The marker is written before create() and settled on an error: only a crash leaves it behind.
    const auto attempt = [&](const RendererFactory& f) {
        if (marker != nullptr) marker->starting(f.id);
        auto r = f.create(config);
        if (!r && marker != nullptr) marker->settled();
        return r;
    };

    std::string asked(search.preferred);
    if (asked.empty()) {
        if (const char* env = std::getenv("CAD_RENDERER"); env != nullptr) asked = env;
    }

    // Asked for by name: that one, or an error. Never a quiet substitute.
    if (!asked.empty()) {
        const RendererFactory* f = findIn(asked);
        if (f == nullptr) {
            std::string known;
            for (const auto& r : table) known += std::string(known.empty() ? "" : ", ") + r.id;
            record(asked, false, "not in this build");
            return Error{ErrorCode::InvalidInput, "There is no renderer called '" + asked + "'.",
                         "this build has: " + known};
        }
        if (marker != nullptr && marker->crashed(asked)) {
            record(asked, false, crashedReason(asked));
            return Error{ErrorCode::Unsupported,
                         "The '" + asked + "' renderer crashed the application while starting, so it was "
                         "not tried again.",
                         crashedReason(asked)};
        }
        std::string why;
        if (f->available != nullptr && !f->available(&why)) {
            record(asked, false, why);
            return Error{ErrorCode::Unsupported,
                         "The '" + asked + "' renderer cannot run on this machine.", why};
        }
        auto r = attempt(*f);
        record(asked, r.ok(), r ? std::string() : r.error().message + " (" + r.error().detail + ")");
        return r;
    }

    // Nothing asked for: the first that comes up, in priority order.
    std::string reasons;
    const auto skip = [&](std::string_view id, std::string why) {
        CAD_WARN(cad::log::Category::Render) << "renderer '" << id << "' skipped: " << why;
        reasons += std::string(id) + ": " + why + "\n";
        record(id, false, std::move(why));
    };
    for (const RendererFactory& f : table) {
        if (marker != nullptr && marker->crashed(f.id)) {
            skip(f.id, crashedReason(f.id));
            continue;
        }
        std::string why;
        if (f.available != nullptr && !f.available(&why)) {
            skip(f.id, why);
            continue;
        }
        auto r = attempt(f);
        if (r) {
            record(f.id, true, {});
            return r;
        }
        // With one renderer its own error is the most useful thing to return, unwrapped.
        if (table.size() == 1) {
            record(f.id, false, r.error().message + " (" + r.error().detail + ")");
            return r.error();
        }
        skip(f.id, r.error().message + " (" + r.error().detail + ")");
    }
    // Say so in the headline when a crash is why: "no renderer could start" alone reads as a missing
    // GPU, and the person needs to know a renderer was held back, and how to let it try again.
    std::string crashedIds;
    if (marker != nullptr)
        for (const RendererFactory& f : table)
            if (marker->crashed(f.id)) crashedIds += std::string(crashedIds.empty() ? "" : ", ") + f.id;
    if (!crashedIds.empty())
        return Error{ErrorCode::Unsupported,
                     "No renderer could start on this machine. Not tried again because it crashed a "
                     "previous launch: " + crashedIds + ".",
                     reasons};
    return Error{ErrorCode::Unsupported, "No renderer could start on this machine.", reasons};
}

}  // namespace cad::render
