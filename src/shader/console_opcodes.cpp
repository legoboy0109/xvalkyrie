#include "shader/console_opcodes.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>

// The one such instruction seen, in the pixel shaders Forza Horizon 4 draws its world with:
// opcode 0x11a, a destination and three sources. Each time it takes the absolute values of
// the three components of a screen-space derivative (deriv_rtx_fine, deriv_rty_fine), and
// the results for both derivatives go into `max`. It is taken for the largest of the three
// sources, which the console's GPU has an instruction for; nothing else was seen to tell it
// from the smallest or the middle one. It becomes max(max(a, b), c).
namespace xv::runtime::modules {
namespace {
constexpr std::uint32_t opcode_max = 52, opcode_custom_data = 53, opcode_largest_of_three = 0x11a;
constexpr std::uint32_t desktop_opcodes = 226; // the opcodes of the public format

std::uint32_t word(std::span<const std::uint8_t> bytes, std::size_t at) {
    std::uint32_t value;
    std::memcpy(&value, bytes.data() + at, sizeof value);
    return value;
}
// The words an operand takes at `at`, 0 if it does not fit in `tokens`
std::size_t operand_words(std::span<const std::uint32_t> tokens, std::size_t at, int depth = 0) {
    if (at >= tokens.size() || depth > 3)
        return 0;
    const auto head = tokens[at];
    std::size_t words = 1;
    for (auto more = head >> 31; more; ++words) { // its extensions, each saying if one follows
        if (at + words >= tokens.size())
            return 0;
        more = tokens[at + words] >> 31;
    }
    const auto type = head >> 12 & 0xff, components = head & 3;
    if (type == 4 || type == 5) // an immediate, of 32 or 64 bits a component
        words += (components == 2 ? 4 : components == 1 ? 1 : 0) * (type == 5 ? 2 : 1);
    for (std::uint32_t dimension = 0; dimension < (head >> 20 & 3); ++dimension) {
        const auto kind = head >> (22 + 3 * dimension) & 7;
        if (kind == 0 || kind == 3) // a number
            ++words;
        else if (kind == 1 || kind == 4) // one of 64 bits
            words += 2;
        if (kind >= 2) { // an operand it is relative to
            const auto relative = operand_words(tokens, at + words, depth + 1);
            if (!relative || kind > 4)
                return 0;
            words += relative;
        }
    }
    return at + words <= tokens.size() ? words : 0;
}
// A source and the destination name the same component of the same temporary register
bool same_place(std::span<const std::uint32_t> destination, std::span<const std::uint32_t> source) {
    const auto to = destination[0], from = source[0];
    if ((to >> 12 & 0xff) != 0 || (from >> 12 & 0xff) != 0 || destination.size() < 2 ||
        source.size() < 2 || destination.back() != source.back() || (to & 3) != 2)
        return false;
    const auto mask = to >> 4 & 0xf;
    return (from >> 2 & 3) == 2 ? (mask >> (from >> 4 & 3) & 1) != 0 : true;
}
// The destination, read: its one component, or each component from its own place
std::uint32_t as_source(std::uint32_t destination) {
    if ((destination & 3) != 2)
        return destination;
    const auto mask = destination >> 4 & 0xf;
    const auto rest = destination & ~0xffcu;
    for (std::uint32_t component = 0; component < 4; ++component)
        if (mask == 1u << component)
            return rest | 2u << 2 | component << 4;
    return rest | 1u << 2 | 0xe4u << 4;
}
bool rewrite(std::span<const std::uint32_t> code, std::vector<std::uint32_t> &out) {
    bool changed = false;
    for (std::size_t at = 2; at < code.size();) {
        const auto head = code[at];
        const auto opcode = head & 0x7ff;
        const std::size_t length = opcode == opcode_custom_data
                                       ? (at + 1 < code.size() ? code[at + 1] : 0)
                                       : head >> 24 & 0x7f;
        if (!length || at + length > code.size())
            return false;
        const auto instruction = code.subspan(at, length);
        at += length;
        if (opcode != opcode_largest_of_three) {
            if (opcode >= desktop_opcodes) {
                static std::atomic<std::uint64_t> shown[32];
                const auto bit = 1ull << opcode % 64;
                if (!(shown[opcode / 64].fetch_or(bit) & bit)) {
                    std::fprintf(stderr,
                                 "[Runtime] a shader has an instruction only the console's "
                                 "compiler makes (opcode 0x%x, %zu words): the host may turn it "
                                 "down\n",
                                 opcode, length);
                    std::fflush(stderr);
                }
            }
            out.insert(out.end(), instruction.begin(), instruction.end());
            continue;
        }
        // the destination and the three sources, in that order
        std::span<const std::uint32_t> operands[4];
        std::size_t next = 1;
        for (auto &operand : operands) {
            const auto words = operand_words(instruction, next);
            if (!words)
                return false;
            operand = instruction.subspan(next, words);
            next += words;
        }
        if (next != length || head >> 31)
            return false;
        // the first two are read before the destination is written, the third after: that
        // one must be a source that is not the destination's own place
        std::size_t order[3]{0, 1, 2};
        std::size_t last = 3;
        for (std::size_t source = 3; source-- > 0 && last == 3;)
            if (!same_place(operands[0], operands[1 + source]))
                last = source;
        if (last == 3)
            return false;
        std::swap(order[last], order[2]);
        const auto &to = operands[0];
        const auto &first = operands[1 + order[0]], &second = operands[1 + order[1]],
                   &third = operands[1 + order[2]];
        const auto put = [&](std::span<const std::uint32_t> words) {
            out.insert(out.end(), words.begin(), words.end());
        };
        out.push_back(opcode_max |
                      static_cast<std::uint32_t>(1 + to.size() + first.size() + second.size())
                          << 24);
        put(to);
        put(first);
        put(second);
        // what the instruction asked of its result (saturation) is asked of the last one
        out.push_back(opcode_max | (head & 0x00fff800) |
                      static_cast<std::uint32_t>(1 + 2 * to.size() + third.size()) << 24);
        put(to);
        out.push_back(as_source(to[0]));
        put(to.subspan(1));
        put(third);
        changed = true;
    }
    return changed;
}
} // namespace

bool without_console_opcodes(std::span<const std::uint8_t> container,
                             std::vector<std::uint8_t> &host) {
    if (container.size() < 32 || std::memcmp(container.data(), "DXBC", 4) != 0)
        return false;
    const auto parts = word(container, 28);
    if (parts > 64 || 32 + 4 * std::size_t{parts} > container.size())
        return false;
    for (std::uint32_t part = 0; part < parts; ++part) {
        const std::size_t offset = word(container, 32 + 4 * part);
        if (offset + 8 > container.size())
            return false;
        const std::size_t size = word(container, offset + 4);
        if (size > container.size() - offset - 8)
            return false;
        if (std::memcmp(container.data() + offset, "SHEX", 4) != 0 || size < 8 || size % 4)
            continue;
        std::vector<std::uint32_t> code(size / 4);
        std::memcpy(code.data(), container.data() + offset + 8, size);
        std::vector<std::uint32_t> made{code[0], 0};
        if (!rewrite(code, made))
            return false;
        made[1] = static_cast<std::uint32_t>(made.size());
        // the container again, with the part that grew and the parts after it moved
        const auto grown = made.size() * 4 - size;
        host.assign(container.begin(), container.begin() + offset + 8);
        host.insert(host.end(), reinterpret_cast<const std::uint8_t *>(made.data()),
                    reinterpret_cast<const std::uint8_t *>(made.data() + made.size()));
        host.insert(host.end(), container.begin() + offset + 8 + size, container.end());
        const auto set = [&](std::size_t at, std::uint32_t value) {
            std::memcpy(host.data() + at, &value, sizeof value);
        };
        set(offset + 4, static_cast<std::uint32_t>(made.size() * 4));
        set(24, static_cast<std::uint32_t>(host.size()));
        for (std::uint32_t other = 0; other < parts; ++other)
            if (const auto place = word(container, 32 + 4 * other); place > offset)
                set(32 + 4 * other, static_cast<std::uint32_t>(place + grown));
        return true;
    }
    return false;
}
} // namespace xv::runtime::modules
