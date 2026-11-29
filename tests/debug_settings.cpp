#include "launcher/compatibility.hpp"
#include "launcher/debug.hpp"
#include <catch2/catch.hpp>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>

using namespace xv;

namespace {
std::map<std::string, std::string> environment(const DebugValues &all,
                                               const TitleDebugSettings &title = {}) {
    std::map<std::string, std::string> variables;
    for (const auto &[name, value] : debug_environment(all, title))
        variables[name] = value;
    return variables;
}
} // namespace

TEST_CASE("debug settings become the runtime's variables") {
    CHECK(environment({}).empty());
    // a flag, and one whose variable is set to turn something off
    auto made = environment({{"dred", "true"}, {"no_heap_shaders", "true"}, {"mute", "false"}});
    CHECK(made ==
          std::map<std::string, std::string>{{"XV_D3D_DRED", "1"}, {"XV_HEAP_SHADERS", "0"}});
    // numbers and text as typed
    made = environment({{"capture_frame", "2600"}, {"capture_folder", "E:\\caps"}});
    CHECK(made.at("XV_CAPTURE") == "2600");
    CHECK(made.at("XV_CAPTURE_DIR") == "E:\\caps");
}

TEST_CASE("debug flags that share a variable make a list of letters") {
    // the kinds of work left out, by the letters of those on
    auto made = environment({{"skip_mesh", "true"}, {"skip_indirect", "true"}});
    CHECK(made.at("XV_D3D_NO_WORK") == "mi");
    // the stages still translated, by the letters of those off
    made = environment({{"stand_in_mesh", "true"}});
    CHECK(made.at("XV_SHADER_STAND_INS") == "vpc");
    made = environment({{"stand_in_vertex", "true"},
                        {"stand_in_pixel", "true"},
                        {"stand_in_compute", "true"},
                        {"stand_in_mesh", "true"}});
    CHECK(made.at("XV_SHADER_STAND_INS") == "-");
    CHECK(!environment({{"stand_in_mesh", "false"}}).count("XV_SHADER_STAND_INS"));
}

TEST_CASE("a title's debug settings take the place of those for all titles") {
    TitleDebugSettings title;
    title.debug = {{"dred", "false"}, {"capture_frame", "10"}};
    title.stand_ins = {"0123abcd-m", "ff1bddd6-p"};
    const auto made = environment({{"dred", "true"}, {"capture_frame", "2600"}}, title);
    CHECK(!made.count("XV_D3D_DRED"));
    CHECK(made.at("XV_CAPTURE") == "10");
    CHECK(made.at("XV_SHADER_FORCE") == "0123abcd-m,ff1bddd6-p");
}

TEST_CASE("compatibility CSV parses valid entries, handles quotes and ignores malformed rows") {
    const std::string_view csv = "id,console,state,title,notes\r\n"
                                 "00f385f6,durango,Playable,DRAGON BALL FighterZ,\"Plays into "
                                 "\"\"FighterZ Lobby\"\", with audio\"\r\n"
                                 "72A634A4,scarlett,in-game,Concept Destruction,3D intact\n"
                                 "BADID,durango,playable,Invalid Hex,ignored\n"
                                 "12345678,durango,not_a_state,Unknown State,ignored\n"
                                 "87654321,durango,menu,\"Unterminated quote\n";

    const auto parsed = parse_compatibility_csv(csv);
    REQUIRE(parsed.size() == 2);

    const auto &dbfz = parsed.at("00F385F6");
    CHECK(dbfz.target == Target::durango);
    CHECK(dbfz.state == CompatibilityState::playable);
    CHECK(dbfz.title == "DRAGON BALL FighterZ");
    CHECK(dbfz.notes == "Plays into \"FighterZ Lobby\", with audio");

    const auto &cd = parsed.at("72A634A4");
    CHECK(cd.target == Target::scarlett);
    CHECK(cd.state == CompatibilityState::in_game);
    CHECK(std::string_view(compatibility_label(cd.state)) == "In-game");

    const auto builtin = find_compatibility("62f67add");
    REQUIRE(builtin.has_value());
    CHECK(builtin->title == "UNDERTALE");
    CHECK(builtin->state == CompatibilityState::playable);
    CHECK_FALSE(find_compatibility("FFFFFFFF").has_value());
}

TEST_CASE("compatibility refresh triggers after 7 days or emulator version change") {
    const auto dir = std::filesystem::temp_directory_path() / "xv_compat_test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    const auto csv_path = dir / "compatibility.csv";
    const auto meta_path = dir / "compatibility.meta";

    CHECK(compatibility_needs_refresh(csv_path, meta_path, "v0.0.11", 1000000));
    {
        std::ofstream(csv_path) << "id,console,state,title,notes\n";
        std::ofstream(meta_path) << "1000000\nv0.0.11\n";
    }
    CHECK_FALSE(compatibility_needs_refresh(csv_path, meta_path, "v0.0.11", 1000000 + 86400));
    CHECK_FALSE(
        compatibility_needs_refresh(csv_path, meta_path, "v0.0.11", 1000000 + 7 * 86400 - 1));
    CHECK(compatibility_needs_refresh(csv_path, meta_path, "v0.0.11", 1000000 + 7 * 86400));
    CHECK(compatibility_needs_refresh(csv_path, meta_path, "v0.0.12", 1000000 + 10));

    std::filesystem::remove_all(dir, ec);
}
