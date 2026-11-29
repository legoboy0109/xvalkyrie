#include "core/settings.hpp"
#include "host/files.hpp"
#include "host/threading.hpp"
#include <algorithm>
#include <system_error>

namespace xv::host {
void ManualEvent::signal() {
    {
        std::lock_guard lock(mutex_);
        signaled_ = true;
    }
    changed_.notify_all();
}

void ManualEvent::reset() {
    std::lock_guard lock(mutex_);
    signaled_ = false;
}

bool ManualEvent::wait(std::stop_token stop) {
    std::unique_lock lock(mutex_);
    return changed_.wait(lock, stop, [this] { return signaled_; });
}

std::filesystem::path resolve_subpath(const std::filesystem::path &root,
                                      std::string_view relative) {
    if (root.empty() || relative.empty() || relative.find(':') != std::string_view::npos)
        return {};
    std::string normalized(relative);
    std::replace(normalized.begin(), normalized.end(), '\\', '/');
    if (normalized.front() == '/')
        return {};
    const auto rel_path = utf8_path(normalized);
    if (rel_path.is_absolute())
        return {};
    for (const auto &part : rel_path) {
        if (part == ".." || part == ".")
            return {};
    }
    const auto exact = root / rel_path;
    std::error_code error;
    if (std::filesystem::exists(exact, error))
        return exact;

    auto current = root;
    for (const auto &part : rel_path) {
        if (part.empty())
            continue;
        const auto direct = current / part;
        if (std::filesystem::exists(direct, error)) {
            current = direct;
            continue;
        }
        const auto wanted = path_utf8(part);
        bool matched = false;
        for (const auto &entry : std::filesystem::directory_iterator(current, error)) {
            if (iequals(path_utf8(entry.path().filename()), wanted)) {
                current = entry.path();
                matched = true;
                break;
            }
        }
        if (!matched)
            return exact;
    }
    return current;
}
} // namespace xv::host
