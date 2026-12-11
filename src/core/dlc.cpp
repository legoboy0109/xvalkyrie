#include "core/dlc.hpp"
#include "core/settings.hpp"
#include <algorithm>
#include <cctype>

namespace xv {
namespace {
constexpr std::size_t id_limit = 64;
bool valid_id(std::string_view id) {
    return !id.empty() && id.size() <= id_limit && std::all_of(id.begin(), id.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' ||
               c == '{' || c == '}';
    });
}
} // namespace

std::vector<Dlc> parse_dlc(std::string_view text, std::vector<std::string> *rejected) {
    std::vector<Dlc> found;
    while (!text.empty()) {
        const auto bar = text.find('|');
        const auto entry = trim(text.substr(0, bar));
        text = bar == text.npos ? std::string_view{} : text.substr(bar + 1);
        if (entry.empty())
            continue;
        const auto equal = entry.find('=');
        auto id = trim(std::string_view(entry).substr(0, equal));
        const auto folder =
            equal == entry.npos ? std::string() : trim(std::string_view(entry).substr(equal + 1));
        const bool known = std::any_of(found.begin(), found.end(),
                                       [&](const Dlc &other) { return iequals(other.id, id); });
        if (!valid_id(id) || known) {
            if (rejected)
                rejected->push_back(entry);
            continue;
        }
        found.push_back({std::move(id), utf8_path(folder)});
    }
    return found;
}
} // namespace xv
