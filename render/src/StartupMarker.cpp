#include "cad/render/Renderer.h"

#include "cad/log/Log.h"

#include <algorithm>
#include <fstream>
#include <system_error>

namespace cad::render {

namespace {

constexpr std::string_view kCrashed = "crashed ";
constexpr std::string_view kStarting = "starting ";

}  // namespace

StartupMarker::StartupMarker(std::filesystem::path file) : file_(std::move(file)) {
    std::ifstream in(file_);
    if (!in) return;   // no file: nothing crashed
    std::string line;
    bool wasStarting = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string id;
        if (line.rfind(kCrashed, 0) == 0) id = line.substr(kCrashed.size());
        else if (line.rfind(kStarting, 0) == 0) {
            id = line.substr(kStarting.size());
            wasStarting = true;
            // Still starting when the process ended: it never settled, so it is what killed it.
            CAD_WARN(cad::log::Category::Render)
                << "renderer '" << id << "' was starting when the last launch ended; it will be skipped";
        }
        if (!id.empty() && !crashed(id)) crashed_.push_back(id);
    }
    in.close();
    // Record it as crashed now, not only in memory: if this launch dies too, before anything else
    // is written, the next one must still know.
    if (wasStarting) write();
}

bool StartupMarker::crashed(std::string_view id) const {
    return std::find(crashed_.begin(), crashed_.end(), id) != crashed_.end();
}

void StartupMarker::starting(std::string_view id) {
    starting_ = std::string(id);
    write();
}

void StartupMarker::settled() {
    if (starting_.empty()) return;
    starting_.clear();
    write();
}

void StartupMarker::forget(std::string_view id) {
    const auto it = std::find(crashed_.begin(), crashed_.end(), id);
    if (it == crashed_.end()) return;
    crashed_.erase(it);
    write();
}

void StartupMarker::write() const {
    if (file_.empty()) return;
    std::error_code ec;
    if (crashed_.empty() && starting_.empty()) {
        std::filesystem::remove(file_, ec);   // nothing to remember: no file, not an empty one
        return;
    }
    if (file_.has_parent_path()) std::filesystem::create_directories(file_.parent_path(), ec);
    std::ofstream out(file_, std::ios::trunc);
    for (const auto& id : crashed_) out << kCrashed << id << '\n';
    if (!starting_.empty()) out << kStarting << starting_ << '\n';
    // Closed before returning, so the line is in the OS's hands before a driver gets the chance to
    // take the process down. A failure is logged, never thrown: the marker must not stop a launch.
    out.close();
    if (!out) CAD_WARN(cad::log::Category::Render) << "could not write the start-up marker " << file_.string();
}

}  // namespace cad::render
