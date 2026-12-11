#include "core/dlc.hpp"
#include "launcher/debug.hpp"
#include <catch2/catch.hpp>
#include <string>
#include <vector>

using namespace xv;

TEST_CASE("the dlc setting names add-ons by ID, with a folder for those that have files") {
    CHECK(parse_dlc("").empty());
    auto found = parse_dlc("9F98310C-EF91-4EA9-93C7-F18B64426F95");
    REQUIRE(found.size() == 1);
    CHECK(found[0].id == "9F98310C-EF91-4EA9-93C7-F18B64426F95"); // as written, not folded
    CHECK(found[0].folder.empty());

    // a store ID, a folder with spaces, an equals sign and a comma in it, spaces around
    found = parse_dlc(" 9NBLGGH4R315 | {0a1b}.x_1 = D:\\Add ons\\a=b, c ");
    REQUIRE(found.size() == 2);
    CHECK(found[0].id == "9NBLGGH4R315");
    CHECK(found[1].id == "{0a1b}.x_1");
    CHECK(found[1].folder == std::filesystem::path("D:\\Add ons\\a=b, c"));
}

TEST_CASE("what is no add-on in the dlc setting is left out and reported") {
    std::vector<std::string> rejected;
    const auto found = parse_dlc("||=D:\\x| a b |one|ONE=C:\\y|" + std::string(65, 'a') +
                                     "|caf\xc3\xa9|two;three|" + std::string(64, 'b') + "|",
                                 &rejected);
    REQUIRE(found.size() == 2);
    CHECK(found[0].id == "one");
    CHECK(found[0].folder.empty()); // the first of an ID counts, whatever its case
    CHECK(found[1].id == std::string(64, 'b'));
    CHECK(rejected == std::vector<std::string>{"=D:\\x", "a b", "ONE=C:\\y", std::string(65, 'a'),
                                               "caf\xc3\xa9", "two;three"});
    // nothing to note them in is fine too
    CHECK(parse_dlc("a b|ok").size() == 1);
}

TEST_CASE("a title's dlc setting reaches the runtime as XV_DLC") {
    TitleDebugSettings title;
    title.debug = {{"dlc", "9F98310C-EF91-4EA9-93C7-F18B64426F95"}};
    const auto made = debug_environment({}, title);
    REQUIRE(made.size() == 1);
    CHECK(made[0].first == "XV_DLC");
    CHECK(made[0].second == "9F98310C-EF91-4EA9-93C7-F18B64426F95");
}
