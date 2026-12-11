#pragma once
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace xv {
// An add-on (downloadable content) a title is to find installed and licensed. A title has
// them in its "dlc" setting, which reaches the runtime as XV_DLC.
struct Dlc {
    // What the title knows the add-on by, spelled as the title compares it: titles look an
    // add-on up among the installed ones by an ID that is in their own code.
    std::string id;
    // The add-on's unpacked files (the folder with its AppxManifest.xml), for an add-on that
    // has files the title reads. Empty for one that is a license and nothing else.
    std::filesystem::path folder;
};
// <id>[=<folder>][|<id>[=<folder>]...]: `|` between add-ons, as no Windows path and no ID
// has one. An ID is 1 to 64 letters, digits, '-', '_', '.', '{' and '}'. An entry that is
// not that, and an ID that was there already, is left out and, when `rejected` is given,
// noted there as written. Spaces around an ID, a folder and an entry do not count.
std::vector<Dlc> parse_dlc(std::string_view text, std::vector<std::string> *rejected = nullptr);
} // namespace xv
