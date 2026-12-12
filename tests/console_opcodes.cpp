#include "shader/console_opcodes.hpp"
#include <catch2/catch.hpp>
#include <cstring>
#include <initializer_list>
#include <vector>

namespace {
using namespace xv::runtime::modules;
// a container of a part the rewrite leaves alone, the code, and a part after the code
std::vector<std::uint8_t> container(std::initializer_list<std::uint32_t> instructions) {
    std::vector<std::uint32_t> code{0x00000050, 0}; // a pixel shader of model 5.0
    code.insert(code.end(), instructions);
    code[1] = static_cast<std::uint32_t>(code.size());
    std::vector<std::uint8_t> bytes(32 + 3 * 4);
    std::memcpy(bytes.data(), "DXBC", 4);
    const auto put = [&](std::size_t at, std::uint32_t value) {
        std::memcpy(bytes.data() + at, &value, 4);
    };
    const auto part = [&](std::uint32_t index, const char *name, const void *data,
                          std::uint32_t size) {
        put(32 + 4 * index, static_cast<std::uint32_t>(bytes.size()));
        bytes.insert(bytes.end(), name, name + 4);
        bytes.resize(bytes.size() + 4);
        put(bytes.size() - 4, size);
        const auto *from = static_cast<const std::uint8_t *>(data);
        bytes.insert(bytes.end(), from, from + size);
    };
    const std::uint32_t before[2]{1, 2}, after[3]{3, 4, 5};
    part(0, "ISGN", before, sizeof before);
    part(1, "SHEX", code.data(), static_cast<std::uint32_t>(code.size() * 4));
    part(2, "XHSH", after, sizeof after);
    put(28, 3);
    put(24, static_cast<std::uint32_t>(bytes.size()));
    return bytes;
}
std::uint32_t word(const std::vector<std::uint8_t> &bytes, std::size_t at) {
    std::uint32_t value;
    std::memcpy(&value, bytes.data() + at, 4);
    return value;
}
std::vector<std::uint32_t> code_of(const std::vector<std::uint8_t> &bytes) {
    const auto at = word(bytes, 36);
    REQUIRE(std::memcmp(bytes.data() + at, "SHEX", 4) == 0);
    std::vector<std::uint32_t> code(word(bytes, at + 4) / 4);
    std::memcpy(code.data(), bytes.data() + at + 8, code.size() * 4);
    return code;
}
constexpr std::uint32_t ret = 0x0100003e;
// the absolute value of a component of the temporary register 7, as a title's shader has it
constexpr std::uint32_t x = 0x8010000a, y = 0x8010001a, z = 0x8010002a, absolute = 0x81;
} // namespace

TEST_CASE("a shader without the console's instructions is left as it is", "[console_opcodes]") {
    // mov r0.x, r1.x
    const auto bytes = container({0x05000036, 0x00100012, 0, 0x0010000a, 1, ret});
    std::vector<std::uint8_t> host;
    REQUIRE_FALSE(without_console_opcodes(bytes, host));
    REQUIRE_FALSE(without_console_opcodes({bytes.data(), 20}, host));
    REQUIRE_FALSE(without_console_opcodes({}, host));
}

TEST_CASE("the largest of three becomes two max instructions", "[console_opcodes]") {
    // the instruction as a title's pixel shader has it: r5.w from |r7.x|, |r7.y|, |r7.z|
    const auto bytes =
        container({0x0c00011a, 0x00100082, 5, x, absolute, 7, y, absolute, 7, z, absolute, 7, ret});
    std::vector<std::uint8_t> host;
    REQUIRE(without_console_opcodes(bytes, host));
    const auto code = code_of(host);
    const std::vector<std::uint32_t> expected{
        0x00000050, 20,         0x09000034, 0x00100082, 5, x, absolute, 7,
        y,          absolute,   7,                                         // max r5.w, |x|, |y|
        0x08000034, 0x00100082, 5,          0x0010003a, 5, z, absolute, 7, // max r5.w, r5.w, |z|
        ret};
    REQUIRE(code == expected);
    // the container says how long it now is, and where the part after the code went
    REQUIRE(word(host, 24) == host.size());
    REQUIRE(host.size() == bytes.size() + 5 * 4);
    REQUIRE(word(host, 32) == word(bytes, 32));
    const auto after = word(host, 40);
    REQUIRE(after == word(bytes, 40) + 5 * 4);
    REQUIRE(std::memcmp(host.data() + after, "XHSH", 4) == 0);
    REQUIRE(word(host, after + 8) == 3);
}

TEST_CASE("a source that is the destination is read before it is written", "[console_opcodes]") {
    // r7.z from |r7.x|, |r7.y|, |r7.z|
    const auto bytes =
        container({0x0c00011a, 0x00100042, 7, x, absolute, 7, y, absolute, 7, z, absolute, 7, ret});
    std::vector<std::uint8_t> host;
    REQUIRE(without_console_opcodes(bytes, host));
    const auto code = code_of(host);
    // |z| is read by the first max; the second reads its result and |y|
    REQUIRE(code[5] == x);
    REQUIRE(code[8] == z);
    REQUIRE(code[14] == 0x0010002a);
    REQUIRE(code[16] == y);
}

TEST_CASE("code that ends in the middle of an instruction is not rewritten", "[console_opcodes]") {
    const auto bytes = container({0x0c00011a, 0x00100082, 5, x, absolute, 7});
    std::vector<std::uint8_t> host;
    REQUIRE_FALSE(without_console_opcodes(bytes, host));
}
