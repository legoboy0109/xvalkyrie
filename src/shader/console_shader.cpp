#include "shader/console_shader.hpp"
#include "core/settings.hpp"
#include "host/files.hpp"
#include "shader/console_shader_rdna.hpp"
#include "shader/inflate.hpp"
#include "shader/spirv.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

namespace xv::runtime::modules {
namespace {
std::filesystem::path cache_folder;
// Bumped whenever what is made for a shader changes: the cache keeps one file per version.
constexpr int translator_version = 38;

using Bytes = std::span<const std::uint8_t>;
std::uint32_t word(Bytes bytes, std::size_t at) {
    std::uint32_t value = 0;
    if (at + 4 <= bytes.size())
        std::memcpy(&value, bytes.data() + at, 4);
    return value;
}
// a part of a DXBC container, by its four letters; empty if it has none
Bytes part(Bytes container, const char *name) {
    if (container.size() < 32 || std::memcmp(container.data(), "DXBC", 4))
        return {};
    const auto count = word(container, 28);
    for (std::uint32_t i = 0; i < count && 36 + 4 * i <= container.size(); ++i) {
        const auto offset = word(container, 32 + 4 * i);
        if (offset + 8 > container.size() || std::memcmp(container.data() + offset, name, 4))
            continue;
        const auto size = word(container, offset + 4);
        if (size > container.size() - offset - 8)
            return {};
        return container.subspan(offset + 8, size);
    }
    return {};
}

// Inflate (RFC 1951) of a zlib stream (RFC 1950), which is how the code is stored
class Inflate {
  public:
    explicit Inflate(Bytes input, std::size_t limit = ~std::size_t{0})
        : in_(input), limit_(std::min<std::size_t>(limit, 64u << 20)) {}
    bool run(std::vector<std::uint8_t> &out) {
        if (in_.size() < 2 || (in_[0] & 0x0f) != 8)
            return false;
        if (limit_ < (64u << 20) && out.capacity() < limit_)
            out.reserve(limit_);
        at_ = 2;
        for (bool last = false; !last && out.size() < limit_;) {
            last = bits(1);
            const auto type = bits(2);
            if (type == 0) {
                count_ = 0;
                if (at_ + 4 > in_.size())
                    return false;
                const std::size_t length = in_[at_] | in_[at_ + 1] << 8;
                at_ += 4;
                if (at_ + length > in_.size())
                    return false;
                const auto take = std::min(length, limit_ - out.size());
                out.insert(out.end(), in_.begin() + at_, in_.begin() + at_ + take);
                at_ += length;
            } else if (type == 1) {
                fixed();
                if (!codes(out))
                    return false;
            } else if (type == 2) {
                if (!dynamic() || !codes(out))
                    return false;
            } else {
                return false;
            }
            if (failed_ || out.size() > 64u << 20)
                return false;
        }
        return true;
    }

  private:
    struct Table {
        std::array<std::uint16_t, 16> count{};
        std::array<std::uint16_t, 288> symbol{};
    };
    std::uint32_t bits(int need) {
        while (count_ < need) {
            if (at_ >= in_.size()) {
                failed_ = true;
                return 0;
            }
            hold_ |= std::uint32_t{in_[at_++]} << count_;
            count_ += 8;
        }
        const auto value = hold_ & ((1u << need) - 1);
        hold_ >>= need;
        count_ -= need;
        return value;
    }
    static void build(Table &table, const std::uint8_t *lengths, int n) {
        table.count.fill(0);
        for (int i = 0; i < n; ++i)
            ++table.count[lengths[i]];
        table.count[0] = 0;
        std::array<std::uint16_t, 16> offsets{};
        for (int length = 1; length < 16; ++length)
            offsets[length] = offsets[length - 1] + table.count[length - 1];
        for (int i = 0; i < n; ++i)
            if (lengths[i])
                table.symbol[offsets[lengths[i]]++] = static_cast<std::uint16_t>(i);
    }
    int decode(const Table &table) {
        int code = 0, first = 0, index = 0;
        for (int length = 1; length < 16; ++length) {
            code |= static_cast<int>(bits(1));
            const int count = table.count[length];
            if (code - count < first)
                return table.symbol[index + (code - first)];
            index += count;
            first = (first + count) << 1;
            code <<= 1;
        }
        failed_ = true;
        return -1;
    }
    void fixed() {
        std::uint8_t lengths[288];
        for (int i = 0; i < 288; ++i)
            lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
        build(literals_, lengths, 288);
        std::fill(lengths, lengths + 30, std::uint8_t{5});
        build(distances_, lengths, 30);
    }
    bool dynamic() {
        const int literal_count = static_cast<int>(bits(5)) + 257;
        const int distance_count = static_cast<int>(bits(5)) + 1;
        const int length_count = static_cast<int>(bits(4)) + 4;
        static constexpr std::uint8_t order[19] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                                   11, 4,  12, 3, 13, 2, 14, 1, 15};
        std::uint8_t lengths[320] = {};
        for (int i = 0; i < length_count; ++i)
            lengths[order[i]] = static_cast<std::uint8_t>(bits(3));
        Table table;
        build(table, lengths, 19);
        std::fill(lengths, lengths + 320, std::uint8_t{0});
        for (int i = 0; i < literal_count + distance_count;) {
            const int symbol = decode(table);
            if (symbol < 0)
                return false;
            if (symbol < 16) {
                lengths[i++] = static_cast<std::uint8_t>(symbol);
                continue;
            }
            std::uint8_t value = 0;
            int repeat;
            if (symbol == 16) {
                if (!i)
                    return false;
                value = lengths[i - 1];
                repeat = 3 + static_cast<int>(bits(2));
            } else {
                repeat =
                    symbol == 17 ? 3 + static_cast<int>(bits(3)) : 11 + static_cast<int>(bits(7));
            }
            if (i + repeat > literal_count + distance_count)
                return false;
            while (repeat--)
                lengths[i++] = value;
        }
        build(literals_, lengths, literal_count);
        build(distances_, lengths + literal_count, distance_count);
        return !failed_;
    }
    bool codes(std::vector<std::uint8_t> &out) {
        static constexpr std::uint16_t length_base[29] = {
            3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
            31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
        static constexpr std::uint8_t length_extra[29] = {
            0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
        static constexpr std::uint16_t distance_base[30] = {
            1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
            193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
        static constexpr std::uint8_t distance_extra[30] = {0, 0, 0,  0,  1,  1,  2,  2,  3,  3,
                                                            4, 4, 5,  5,  6,  6,  7,  7,  8,  8,
                                                            9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
        for (; out.size() < limit_;) {
            const int symbol = decode(literals_);
            if (symbol < 0 || failed_)
                return false;
            if (symbol < 256) {
                out.push_back(static_cast<std::uint8_t>(symbol));
            } else if (symbol == 256) {
                return true;
            } else {
                if (symbol > 285)
                    return false;
                const std::size_t length =
                    length_base[symbol - 257] + bits(length_extra[symbol - 257]);
                const int code = decode(distances_);
                if (code < 0 || code > 29)
                    return false;
                const std::size_t distance = distance_base[code] + bits(distance_extra[code]);
                if (distance > out.size())
                    return false;
                const auto take = std::min(length, limit_ - out.size());
                for (std::size_t i = 0; i < take; ++i)
                    out.push_back(out[out.size() - distance]);
            }
        }
        return true;
    }
    Bytes in_;
    std::size_t limit_ = 64u << 20;
    std::size_t at_ = 0;
    std::uint32_t hold_ = 0;
    int count_ = 0;
    bool failed_ = false;
    Table literals_, distances_;
};

std::vector<std::uint8_t> accc_code_container(Bytes container) {
    const auto accc = part(container, "ACCC");
    if (accc.size() < 32 || std::memcmp(accc.data(), "FSPX", 4))
        return {};
    const auto section_count = word(accc, 8);
    if (section_count == 0 || section_count > 32 || 16 + 16ull * section_count > accc.size())
        return {};
    Bytes packet, isa, meta;
    for (std::uint32_t i = 0; i < section_count; ++i) {
        const auto entry = 16 + 16 * i;
        const auto type = word(accc, entry), offset = word(accc, entry + 4),
                   size = word(accc, entry + 8);
        if (offset > accc.size() || size > accc.size() - offset)
            return {};
        if (type == 0)
            packet = accc.subspan(offset, size);
        else if (type == 6)
            isa = accc.subspan(offset, size);
        else if (type == 7)
            meta = accc.subspan(offset, size);
    }
    while (isa.size() >= 12 && (word(isa, 0) >> 16) == 0xd580)
        isa = isa.subspan(12);
    std::size_t code_words = 0;
    while (code_words * 4 + 4 <= isa.size() && word(isa, code_words * 4) != 0xbf810000)
        ++code_words;
    if (code_words * 4 + 4 > isa.size())
        return {};
    ++code_words;

    std::vector<std::array<std::uint32_t, 5>> records;
    if (meta.size() >= 24) {
        for (std::size_t at = 24; at + 32 <= meta.size(); at += 32) {
            if (word(meta, at) != 0x41)
                continue;
            const auto rtype = word(meta, at + 4), packed = word(meta, at + 20);
            const std::uint32_t count = packed & 0xff, reg = (packed >> 8) & 0xff,
                                param = (packed >> 16) & 0xff;
            if ((rtype & 0xf00) == 0x100)
                records.push_back({1u, 0u, count, 0u, reg | (param << 8)});
            else if ((rtype & 0xf00) == 0x300 || rtype == 2 || rtype == 3)
                records.push_back({3u, 0u, count, 0u, reg | (param << 8)});
            else if (rtype == 0)
                records.push_back({0u, 0u, count, 0u, reg | (param << 8)});
        }
    }
    records.push_back({0u, 0u, ~0u, 0u, 0u});

    constexpr std::size_t region = 0x140, start = region + 0x28;
    std::vector<std::uint8_t> out(start + 4 * code_words + 20 * records.size(), 0);
    const auto put = [&](std::size_t at, std::uint32_t value) {
        std::memcpy(out.data() + at, &value, 4);
    };
    std::memcpy(out.data(), "FSSM", 4);
    for (std::size_t slot = 0x18; slot < 0x78; slot += 8)
        put(slot, 0xdeadbeef);
    put(0x48, region);
    put(0xc0, region);
    put(0xc8, static_cast<std::uint32_t>(0x28 + 4 * code_words));
    put(region + 0x10, start);
    put(region + 0x18, static_cast<std::uint32_t>(4 * code_words));
    const std::uint32_t tx = packet.size() >= 16 ? (word(packet, 12) & 0xffff) : 1u;
    const std::uint32_t ty = packet.size() >= 16 ? (word(packet, 12) >> 16) : 1u;
    const std::uint32_t tz = packet.size() >= 20 ? (word(packet, 16) & 0xffff) : 1u;
    const std::uint32_t rsrc2 = packet.size() >= 28 ? word(packet, 24) : 0x90u;
    put(region, rsrc2);
    put(region + 4, std::max(tx, 1u));
    put(region + 8, std::max(ty, 1u));
    put(region + 12, std::max(tz, 1u));
    for (std::size_t n = 0; n < code_words; ++n)
        put(start + 4 * n, word(isa, 4 * n));
    for (std::size_t r = 0; r < records.size(); ++r)
        std::memcpy(out.data() + start + 4 * code_words + 20 * r, records[r].data(), 20);
    return out;
}

// The XDAT block of the DXIL part: after the program header, a table of sections as (type,
// offset, size). Section 0x0d is the zlib stream with the code. An Xbox One shader has it in
// section 0, after 8 bytes: what is in it starts with its size and has 5 at 0x18.
std::vector<std::uint8_t> code_container(Bytes container) {
    const auto dxil = part(container, "DXIL");
    constexpr std::size_t xdat = 24;
    if (dxil.size() < xdat + 16 || std::memcmp(dxil.data() + xdat, "XDAT", 4))
        return accc_code_container(container);
    const auto block = dxil.subspan(xdat);
    for (std::size_t entry = 12; entry + 12 <= std::min<std::size_t>(block.size(), 12 + 16 * 12);
         entry += 12) {
        const auto type = word(block, entry), offset = word(block, entry + 4),
                   size = word(block, entry + 8);
        if (type > 0xff || offset > block.size() || size > block.size() - offset)
            break;
        // that one's place is counted from the start of the part
        if (!type && size > 8 && offset <= dxil.size() && size <= dxil.size() - offset) {
            std::vector<std::uint8_t> out;
            if (Inflate(dxil.subspan(offset + 8, size - 8)).run(out) && out.size() >= 0x1e0 &&
                word(out, 0) == out.size() && word(out, 0x18) == 5)
                return out;
            return {};
        }
        if (!type)
            break;
        if (type != 0x0d)
            continue;
        std::vector<std::uint8_t> out;
        if (Inflate(block.subspan(offset, size)).run(out) && out.size() >= 16 &&
            !std::memcmp(out.data(), "FSSM", 4))
            return out;
        return {};
    }
    return accc_code_container(container);
}

// Section 3 of an Xbox One shader's XDAT block, placed from the start of the part like its
// code: 2, a count, and 56 bytes for each thing the shader binds.
Bytes bindings_section(Bytes container) {
    const auto dxil = part(container, "DXIL");
    constexpr std::size_t xdat = 24;
    if (dxil.size() < xdat + 16 || std::memcmp(dxil.data() + xdat, "XDAT", 4))
        return {};
    const auto count = std::min<std::size_t>(word(dxil, xdat + 4), 16);
    for (std::size_t entry = xdat + 12; entry + 12 <= dxil.size() && entry < xdat + 12 + 12 * count;
         entry += 12) {
        const auto offset = word(dxil, entry + 4), size = word(dxil, entry + 8);
        if (word(dxil, entry) == 3 && offset <= dxil.size() && size <= dxil.size() - offset)
            return dxil.subspan(offset, size);
    }
    return {};
}

using rdna::Element;
// An ISG1 or OSG1 signature, in the order of its registers; or an ISGN or OSGN one, which
// the host's older compiler writes: the same elements without their first and last words.
std::vector<Element> signature(Bytes container, const char *name) {
    const auto whole = part(container, name);
    const bool compact = name[3] == 'N';
    const std::size_t size = compact ? 24 : 32, lead = compact ? 0 : 4;
    struct Read {
        Element element;
        std::uint32_t reg;
        std::uint8_t mask;
    };
    std::vector<Read> read;
    const auto count = word(whole, 0);
    for (std::uint32_t i = 0; i < count && i < 64; ++i) {
        const std::size_t entry = 8 + size * std::size_t{i};
        if (entry + size > whole.size())
            return {};
        const auto data = whole.subspan(entry + lead);
        const auto text = word(data, 0);
        if (text >= whole.size())
            return {};
        const auto *const start = reinterpret_cast<const char *>(whole.data()) + text;
        Element element;
        element.name.assign(start, strnlen(start, whole.size() - text));
        element.index = word(data, 4);
        element.type = word(data, 12);
        element.width = static_cast<std::uint32_t>(std::max(std::popcount(data[20]), 1));
        element.system_value = word(data, 8) != 0 || xv::istarts_with(element.name, "SV_");
        element.reg = word(data, 16);
        element.mask = data[20];
        element.read = data[21];
        read.push_back({std::move(element), word(data, 16), data[20]});
    }
    std::stable_sort(read.begin(), read.end(), [](const Read &a, const Read &b) {
        return a.reg != b.reg ? a.reg < b.reg : a.mask < b.mask;
    });
    std::vector<Element> elements;
    for (auto &one : read)
        elements.push_back(std::move(one.element));
    return elements;
}
// The fields of a signature as an HLSL struct: element n is the field fn. The values the
// pipeline makes up itself are declared after everything else, as the compiler wants. The
// position of a pixel shader whose depth only goes one way (`centroid`) is taken at the
// centroid, as the host's validator wants.
std::string hlsl_struct(const char *name, const std::vector<Element> &elements, bool interpolated,
                        bool centroid = false) {
    const auto generated = [](const Element &element) {
        for (const auto *made : {"SV_VertexID", "SV_InstanceID", "SV_PrimitiveID", "SV_IsFrontFace",
                                 "SV_SampleIndex", "SV_Coverage"})
            if (xv::iequals(element.name, made))
                return true;
        return false;
    };
    std::string text = std::string("struct ") + name + " {\n";
    for (const bool last : {false, true})
        for (std::size_t field = 0; field < elements.size(); ++field) {
            const auto &element = elements[field];
            if (generated(element) != last)
                continue;
            const bool integer = element.type == 1 || element.type == 2;
            const bool named = xv::istarts_with(element.name, "SV_");
            text += "    ";
            if (interpolated && integer && !named)
                text += "nointerpolation ";
            if (interpolated && centroid && xv::iequals(element.name, "SV_Position"))
                text += "linear noperspective centroid ";
            text += std::string(element.type == 1   ? "uint"
                                : element.type == 2 ? "int"
                                                    : "float") +
                    (element.width > 1 ? std::to_string(element.width) : "") + " f" +
                    std::to_string(field) + " : " + element.name;
            // SV_Position and the like take no index; the others always may
            if (!named || element.index || xv::iequals(element.name, "SV_Target") ||
                xv::iequals(element.name, "SV_ClipDistance") ||
                xv::iequals(element.name, "SV_CullDistance"))
                text += std::to_string(element.index);
            text += ";\n";
        }
    return text + "};\n";
}

// A stage without inputs takes none: `main` has no parameter, and no struct is made. (A
// made-up input would have to match what the stage before writes.)
std::string without_input(std::string source) {
    const std::string parameter = "main(Input input)";
    if (const auto at = source.find(parameter); at != std::string::npos)
        source.replace(at, parameter.size(), "main()");
    return source;
}
// A shader with the original's signature that does nothing: a vertex shader that puts every
// vertex at the origin (so nothing is drawn), a pixel shader that writes zero, an empty
// compute shader. It stands in for a shader that is not translated, so that the title's
// pipelines exist and it goes on.
std::string stand_in(ShaderStage stage, Bytes container) {
    if (stage == ShaderStage::compute)
        return "[numthreads(1, 1, 1)] void main() {}\n";
    const auto inputs = signature(container, "ISG1"), outputs = signature(container, "OSG1");
    // a mesh shader that makes one vertex and no primitive, with the vertices its pipeline's
    // pixel shader takes (the host's validator wants every output written)
    if (stage == ShaderStage::mesh)
        return (outputs.empty() ? std::string("struct Output { float4 f0 : SV_Position; };\n")
                                : hlsl_struct("Output", outputs, false)) +
               "[outputtopology(\"triangle\")] [numthreads(1, 1, 1)] void main(out vertices "
               "Output v[1], out indices uint3 i[1]) { SetMeshOutputCounts(1, 0); v[0] = "
               "(Output)0; }\n";
    // a geometry shader that draws nothing
    if (stage >= ShaderStage::geometry_points) {
        if (inputs.empty() || outputs.empty())
            return {};
        const char *const primitive = stage == ShaderStage::geometry_points ? "point Input input[1]"
                                      : stage == ShaderStage::geometry_lines
                                          ? "line Input input[2]"
                                          : "triangle Input input[3]";
        return hlsl_struct("Input", inputs, false) + hlsl_struct("Output", outputs, false) +
               "[maxvertexcount(1)] void main(" + primitive +
               ", inout TriangleStream<Output> stream) {\n"
               // one vertex makes no triangle, and gives the shader its output signature
               "    Output output = (Output)0;\n    stream.Append(output);\n}\n";
    }
    const bool one_way_depth = std::any_of(outputs.begin(), outputs.end(), [](const Element &one) {
        return xv::iequals(one.name, "SV_DepthGreaterEqual") ||
               xv::iequals(one.name, "SV_DepthLessEqual");
    });
    std::string text =
        inputs.empty() ? ""
                       : hlsl_struct("Input", inputs, stage == ShaderStage::pixel, one_way_depth);
    if (outputs.empty())
        text += "void main(Input input) {}\n";
    else
        text +=
            hlsl_struct("Output", outputs, false) +
            "Output main(Input input) {\n    Output output = (Output)0;\n    return output;\n}\n";
    return inputs.empty() ? without_input(std::move(text)) : text;
}
// whether this thread's shaders are translated to read the heaps themselves
thread_local bool heap_shaders = false;
// The translation of a large shader, and the host's compilers with what it makes, go deeper
// than the megabyte a thread has by default: where the thread this is called on has less
// than 32 MiB left, `work` runs on one of 64 MiB, with this one's heap_shaders, while this
// one waits.
void on_large_stack(const std::function<void()> &work) {
    struct Call {
        const std::function<void()> *work;
        bool heaps;
        std::exception_ptr error;
    } call{&work, heap_shaders, nullptr};
#ifdef _WIN32
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    const char here = 0;
    if (reinterpret_cast<ULONG_PTR>(&here) - low >= (32u << 20)) {
        work();
        return;
    }
    auto *const thread = CreateThread(
        nullptr, 64u << 20,
        [](void *argument) -> DWORD {
            auto *const call = static_cast<Call *>(argument);
            heap_shaders = call->heaps;
            try {
                (*call->work)();
            } catch (...) {
                call->error = std::current_exception();
            }
            return 0;
        },
        &call, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!thread) {
        work();
        return;
    }
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
#else
    static thread_local bool already_large = false;
    if (already_large) {
        work();
        return;
    }
    pthread_attr_t attr{};
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64u << 20);
    pthread_t thread{};
    const int created = pthread_create(
        &thread, &attr,
        [](void *argument) -> void * {
            already_large = true;
            auto *const call = static_cast<Call *>(argument);
            heap_shaders = call->heaps;
            try {
                (*call->work)();
            } catch (...) {
                call->error = std::current_exception();
            }
            return nullptr;
        },
        &call);
    pthread_attr_destroy(&attr);
    if (created != 0) {
        work();
        return;
    }
    pthread_join(thread, nullptr);
#endif
    if (call.error)
        std::rethrow_exception(call.error);
}
// the translation of the code; nothing if the code is not one that is handled, and then
// `why` says what stopped it
std::optional<std::string> translated_source(ShaderStage stage, Bytes container,
                                             std::string *why = nullptr,
                                             std::uint32_t *at = nullptr, bool *needs_sm6 = nullptr,
                                             std::uint32_t signed_inputs = 0,
                                             Bytes root_signature = {}) {
    if (stage != ShaderStage::vertex && stage != ShaderStage::pixel &&
        stage != ShaderStage::compute && stage != ShaderStage::mesh)
        return std::nullopt;
    const auto file = code_container(container);
    rdna::Shader shader;
    shader.file = file;
    shader.root_signature = part(container, "RTS0");
    if (shader.root_signature.empty())
        shader.root_signature = root_signature;
    shader.bindings = bindings_section(container);
    shader.inputs = signature(container, "ISG1");
    shader.outputs = signature(container, "OSG1");
    shader.signed_inputs = signed_inputs;
    shader.heaps = heap_shaders;
    auto source = rdna::translate(stage, shader, why, at, needs_sm6);
    // such a pipeline's shaders are all of the model that has the heaps
    if (shader.heaps && needs_sm6)
        *needs_sm6 = true;
    return source;
}

void write_file(const std::filesystem::path &path, Bytes bytes);

BytecodeFormat model_bytecode_format(HostShaderModel model, bool sm6_needed = false) {
    if (model == HostShaderModel::spirv)
        return BytecodeFormat::spirv;
    if (model == HostShaderModel::sm6 || (model == HostShaderModel::automatic && sm6_needed))
        return BytecodeFormat::dxil;
    return BytecodeFormat::dxbc;
}

const char *model_cache_extension(HostShaderModel model) {
    return model == HostShaderModel::spirv ? ".spv" : ".dxbc";
}

std::vector<std::uint8_t> compile_now(ShaderStage stage, const std::string &source, bool report,
                                      std::string *message = nullptr, bool older = true,
                                      bool newer = true,
                                      BytecodeFormat format = BytecodeFormat::dxbc) {
    shader::CompileRequest req{};
    req.stage = stage;
    req.source = source;
    req.format = format;
    req.allow_fxc_fallback = older;
    req.allow_dxc_for_dxbc = newer;
    req.log_errors = report && !message;
    auto res = shader::compile_hlsl(req);
    if (!res && message)
        *message = res.error.empty() ? "no message" : res.error;
    return std::move(res.bytecode);
}

std::vector<std::uint8_t> compile(ShaderStage stage, const std::string &source,
                                  const std::filesystem::path &keep = {},
                                  BytecodeFormat format = BytecodeFormat::dxbc) {
    shader::CompileRequest req{};
    req.stage = stage;
    req.source = source;
    req.format = format;
    req.log_errors = true;
    std::function<void(std::span<const std::uint8_t>)> late;
    if (!keep.empty())
        late = [keep](std::span<const std::uint8_t> bytes) { write_file(keep, bytes); };
    return shader::compile_hlsl_timed(req, late);
}

std::string hash_name(Bytes bytes) {
    std::uint64_t a = 0xcbf29ce484222325ull, b = 0x84222325cbf29ce4ull;
    for (const auto byte : bytes) {
        a = (a ^ byte) * 0x100000001b3ull;
        b = (b ^ byte) * 0x100000001b3ull + 0x9e3779b97f4a7c15ull;
    }
    char text[40];
    std::snprintf(text, sizeof text, "%016llx%016llx", static_cast<unsigned long long>(a),
                  static_cast<unsigned long long>(b));
    return text;
}
std::vector<std::uint8_t> read_file(const std::filesystem::path &path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file ? static_cast<std::streamoff>(file.tellg()) : 0;
    if (size <= 0)
        return {};
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    file.seekg(0);
    file.read(reinterpret_cast<char *>(bytes.data()), size);
    bytes.resize(static_cast<std::size_t>(file.gcount()));
    return bytes;
}
void write_file(const std::filesystem::path &path, Bytes bytes) {
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    // written whole or not at all: another title process may be writing the same shader
    auto partial = path;
#ifdef _WIN32
    partial += "." + std::to_string(GetCurrentProcessId());
#else
    partial += "." + std::to_string(getpid());
#endif
    {
        std::ofstream file(partial, std::ios::binary);
        file.write(reinterpret_cast<const char *>(bytes.data()),
                   static_cast<std::streamsize>(bytes.size()));
    }
    std::filesystem::rename(partial, path, error);
    if (error)
        std::filesystem::remove(partial, error);
}

std::mutex mutex;
std::condition_variable made_one;
std::map<std::string, std::vector<std::uint8_t>> made; // by cache name; bounded
std::deque<std::vector<std::uint8_t>> recent_large;
std::size_t made_bytes = 0;
std::set<std::string> making; // by cache name, on some thread
std::atomic<unsigned> translated{0}, stood_in{0};
// XV_D3D_LOST: how each shader came to be, by its hash and stage
std::map<std::string, std::string> notes;
} // namespace

bool inflate_zlib(Bytes stream, std::vector<std::uint8_t> &out, std::size_t max_bytes) {
    return Inflate(stream, max_bytes).run(out);
}

bool console_only_shader(Bytes container);
std::span<const std::uint8_t> rectangle_shader(Bytes vertex, bool sm50, BytecodeFormat format) {
    auto outputs = signature(vertex, "OSG1");
    if (outputs.empty())
        outputs = signature(vertex, "OSGN");
    if (outputs.empty())
        return {};
    // What varies across a rectangle does so evenly: the fourth corner is as far from one
    // of the three as the third is from the one between them, which is the one where the
    // sides meet at a right angle. What does not vary is that
    // corner's.
    std::string source = hlsl_struct("Vertex", outputs, false) +
                         "[maxvertexcount(4)] void main(triangle Vertex input[3], inout "
                         "TriangleStream<Vertex> stream) {\n    int c = 0;\n";
    for (std::size_t field = 0; field < outputs.size(); ++field)
        if (xv::iequals(outputs[field].name, "SV_Position") && outputs[field].width == 4) {
            const auto name = ".f" + std::to_string(field);
            source += "    float least = 3.0e38;\n    for (int i = 0; i < 3; ++i) {\n"
                      "        float2 p = input[i]" +
                      name + ".xy / input[i]" + name +
                      ".w;\n"
                      "        float2 a = input[(i + 1) % 3]" +
                      name + ".xy / input[(i + 1) % 3]" + name +
                      ".w - p;\n"
                      "        float2 b = input[(i + 2) % 3]" +
                      name + ".xy / input[(i + 2) % 3]" + name +
                      ".w - p;\n"
                      "        float d = abs(dot(a, b));\n"
                      "        if (d < least) { least = d; c = i; }\n    }\n";
            break;
        }
    source += "    Vertex corner = input[c], one = input[(c + 1) % 3], two = input[(c + 2) % 3];\n"
              "    Vertex fourth = corner;\n";
    for (std::size_t field = 0; field < outputs.size(); ++field)
        if (outputs[field].type == 3) {
            const auto name = ".f" + std::to_string(field);
            source += "    fourth" + name + " = one" + name + " + two" + name + " - corner" + name +
                      ";\n";
        }
    source += "    stream.Append(corner);\n    stream.Append(one);\n    "
              "stream.Append(two);\n    stream.Append(fourth);\n}\n";
    static std::mutex rectangles_mutex;
    static std::map<std::string, std::vector<std::uint8_t>> rectangles; // by source; never erased
    const std::lock_guard lock(rectangles_mutex);
    const bool newer = format != BytecodeFormat::dxbc || (!sm50 && !part(vertex, "DXIL").empty());
    const auto key = std::string(shader::bytecode_format_id(format)) + ":" +
                     (sm50    ? "50"
                      : newer ? "6"
                              : "5") +
                     source;
    if (const auto found = rectangles.find(key); found != rectangles.end())
        return found->second;
    shader::CompileRequest req{};
    req.stage = ShaderStage::geometry_triangles;
    req.source = source;
    req.format = format;
    req.sm50_strict = sm50 && format == BytecodeFormat::dxbc;
    req.allow_dxc_for_dxbc = newer;
    req.log_errors = !sm50;
    req.source_name = "rect_gs";
    return rectangles.emplace(key, shader::compile_hlsl(req).bytecode).first->second;
}

std::span<const std::uint8_t> quad_shader(Bytes vertex, bool sm50, BytecodeFormat format) {
    auto outputs = signature(vertex, "OSG1");
    if (outputs.empty())
        outputs = signature(vertex, "OSGN");
    if (outputs.empty())
        return {};
    std::string source = hlsl_struct("Vertex", outputs, false) +
                         "[maxvertexcount(4)] void main(lineadj Vertex input[4], inout "
                         "TriangleStream<Vertex> stream) {\n"
                         "    stream.Append(input[0]);\n    stream.Append(input[1]);\n"
                         "    stream.Append(input[3]);\n    stream.Append(input[2]);\n}\n";
    static std::mutex quads_mutex;
    static std::map<std::string, std::vector<std::uint8_t>> quads;
    const std::lock_guard lock(quads_mutex);
    const bool newer = format != BytecodeFormat::dxbc || (!sm50 && !part(vertex, "DXIL").empty());
    const auto key = std::string(shader::bytecode_format_id(format)) + ":" +
                     (sm50    ? "50"
                      : newer ? "6"
                              : "5") +
                     source;
    if (const auto found = quads.find(key); found != quads.end())
        return found->second;
    shader::CompileRequest req{};
    req.stage = ShaderStage::geometry_lines;
    req.source = source;
    req.format = format;
    req.sm50_strict = sm50 && format == BytecodeFormat::dxbc;
    req.allow_dxc_for_dxbc = newer;
    req.log_errors = !sm50;
    req.source_name = "quad_gs";
    return quads.emplace(key, shader::compile_hlsl(req).bytecode).first->second;
}

std::string shader_signature(Bytes container) {
    std::string text = console_only_shader(container) ? "(console code only) " : "";
    for (const auto *name : {"ISG1", "OSG1"}) {
        text += name == std::string("ISG1") ? "in:" : " out:";
        for (const auto &element : signature(container, name))
            text += " " + element.name + std::to_string(element.index) + "/" +
                    std::to_string(element.type) + "x" + std::to_string(element.width) + "@r" +
                    std::to_string(element.reg) + "m" + std::to_string(element.mask);
    }
    return text;
}

std::optional<std::string> console_shader_source(ShaderStage stage, Bytes container,
                                                 std::string *why, std::uint32_t *at,
                                                 Bytes root_signature) {
    return translated_source(stage, container, why, at, nullptr, 0, root_signature);
}

std::string console_shader_errors(ShaderStage stage, const std::string &source,
                                  BytecodeFormat format) {
    std::string message;
    return compile_now(stage, source, false, &message, false, true, format).empty() ? message
                                                                                    : std::string();
}

std::string console_shader_probe(std::span<const std::uint32_t> words, bool compiled,
                                 std::string *text, BytecodeFormat format) {
    // Before the words, what gives them something to work on: a descriptor of the first
    // table in s[12:19] and a sampler of the second in s[24:27].
    static constexpr std::uint32_t before[] = {
        0xbe940305,             // s_mov_b32 s20, s5
        0xf40c0302, 0xfa000000, // s_load_dwordx8 s[12:19], s[4:5], 0
        0xf408060a, 0xfa000000, // s_load_dwordx4 s[24:27], s[20:21], 0
    };
    std::vector<std::uint32_t> code(std::begin(before), std::end(before));
    code.insert(code.end(), words.begin(), words.end());
    // the least of a code file: where the code is and how long, four words of thread group
    // sizes, a hash, the code, and the record that ends the records
    constexpr std::size_t region = 0x140, start = region + 0x28;
    std::vector<std::uint8_t> file(start + 4 * code.size() + 20, 0);
    const auto put = [&](std::size_t at, std::uint32_t value) {
        std::memcpy(file.data() + at, &value, 4);
    };
    std::memcpy(file.data(), "FSSM", 4);
    put(0xc0, static_cast<std::uint32_t>(region));
    put(0xc8, static_cast<std::uint32_t>(0x28 + 4 * code.size()));
    for (std::size_t n = 0; n < 3; ++n)
        put(region + 4 + 4 * n, 1);
    for (std::size_t n = 0; n < code.size(); ++n)
        put(start + 4 * n, code[n]);
    put(start + 4 * code.size() + 8, ~0u);
    // A root signature of two tables: resources without end, and samplers. Version 1: the
    // header, two parameters (type, visibility, offset), each table (ranges, offset) and
    // its ranges (type, count, register, space, offset in the table).
    static constexpr std::uint32_t signature[] = {
        1, 2,  24, 0,   48, 0,  // version, parameters and where, static samplers and where, flags
        0, 0,  48, 0,   0,  76, // the two tables
        1, 56, 0,  ~0u, 0,  0,  0, // resources: one range of shader resources from t0
        1, 84, 3,  16,  0,  0,  0, // samplers: sixteen from s0
    };
    rdna::Shader shader;
    shader.file = file;
    shader.root_signature = {reinterpret_cast<const std::uint8_t *>(signature), sizeof signature};
    std::string why;
    const auto source = rdna::translate(ShaderStage::compute, shader, &why);
    if (source && text)
        *text = *source;
    if (source && compiled) {
        if (format == BytecodeFormat::spirv && !shader::has_compiler(BytecodeFormat::spirv)) {
            std::string spv_why;
            if (shader::translate_rdna_compute_spirv(words, &spv_why).empty())
                why = "native spirv: " + spv_why;
        } else if (compile_now(ShaderStage::compute, *source, false, &why, true, true, format)
                       .empty()) {
            why = "the host's compiler: " + why;
        }
    }
    return why;
}

// A program as a pipeline of the console's cache has it: the machine code alone, with no
// file around it and no signatures. The file is the least of one (see console_shader_probe)
// and the signatures are what the code itself exports and interpolates: a vertex shader
// takes its vertex's number and gives its position and parameters, a pixel shader takes
// those and gives its targets.
std::optional<std::string> console_program_source(ShaderStage stage,
                                                  std::span<const std::uint32_t> words,
                                                  Bytes root_signature, std::string *why,
                                                  Bytes layout, Bytes records) {
    // before the code, three words at a time: hashes, as instructions that do nothing
    while (words.size() >= 3 && words[0] >> 16 == 0xd580)
        words = words.subspan(3);
    std::size_t count = 0;
    while (count < words.size() && words[count] != 0xbf810000)
        ++count;
    if (count == words.size() || (stage != ShaderStage::vertex && stage != ShaderStage::pixel)) {
        if (why)
            *why = "no code";
        return std::nullopt;
    }
    ++count;
    constexpr std::size_t region = 0x140, start = region + 0x28;
    std::vector<std::uint8_t> file(start + 4 * count + 20, 0);
    const auto put = [&](std::size_t at, std::uint32_t value) {
        std::memcpy(file.data() + at, &value, 4);
    };
    std::memcpy(file.data(), "FSSM", 4);
    put(0xc0, static_cast<std::uint32_t>(region));
    put(0xc8, static_cast<std::uint32_t>(0x28 + 4 * count));
    for (std::size_t n = 0; n < count; ++n)
        put(start + 4 * n, words[n]);
    put(start + 4 * count + 8, ~0u);
    rdna::Shader shader;
    shader.file = file;
    shader.root_signature = root_signature;
    // Its records, eight words each under a header of four: those of kind 0x41 say what is
    // where in the table (0x300 a shader resource, 0x303 an unordered access view, 0x302
    // constants, 2 a sampler), the place in words.
    if (records.size() >= 16) {
        shader.heaps = true;
        for (std::size_t at = 16; at + 32 <= records.size(); at += 32) {
            std::uint32_t words[6];
            std::memcpy(words, records.data() + at, sizeof words);
            if (words[0] != 0x41)
                continue;
            const auto type = words[1] == 0x300   ? 0u
                              : words[1] == 0x303 ? 1u
                              : words[1] == 0x302 ? 2u
                              : words[1] == 2     ? 3u
                                                  : ~0u;
            if (type != ~0u)
                shader.bound.push_back({words[2] * 4, type, words[5] >> 8 & 0xff});
        }
    }
    const auto element = [](const char *name, std::uint32_t index, std::uint32_t reg, bool system) {
        rdna::Element made;
        made.name = name;
        made.index = index;
        made.reg = reg;
        made.mask = 0xf;
        made.read = 0xf;
        made.system_value = system;
        return made;
    };
    std::set<std::uint32_t> parameters, targets;
    bool depth = false;
    for (std::size_t n = 0; n < count; ++n) {
        const auto word = words[n];
        if (word >> 26 == 0x3e) { // an export
            const auto target = word >> 4 & 0x3f;
            if (stage == ShaderStage::vertex && target >= 32)
                parameters.insert(target - 32);
            else if (stage == ShaderStage::pixel && target < 8)
                targets.insert(target);
            else if (stage == ShaderStage::pixel && target == 8)
                depth = true;
            ++n;                                                        // its registers
        } else if (word >> 26 == 0x32 && stage == ShaderStage::pixel) { // an interpolation
            parameters.insert(word >> 10 & 0x3f);
        }
    }
    std::uint32_t reg = 0;
    if (stage == ShaderStage::vertex) {
        shader.inputs.push_back(element("SV_VertexID", 0, 0, true));
        shader.inputs.back().type = 1;
        shader.inputs.back().width = 1;
        shader.inputs.back().mask = shader.inputs.back().read = 1;
        // The pipeline's input layout: a count at 0x4c, then each element as the length of
        // its name, the name, and the rest of a D3D12_INPUT_ELEMENT_DESC. The program reads
        // its vertices from the streams itself, each element where the layout has it.
        shader.streams = true;
        const auto at32 = [&](std::size_t at) {
            std::uint32_t value = 0;
            if (at + 4 <= layout.size())
                std::memcpy(&value, layout.data() + at, 4);
            return value;
        };
        std::size_t at = 0x50;
        for (std::uint32_t n = 0, count = at32(0x4c); n < count && n < 32; ++n) {
            const auto length = at32(at);
            if (!length || length > 64 || at + 4 + length + 24 > layout.size())
                break;
            const std::string name(reinterpret_cast<const char *>(layout.data()) + at + 4,
                                   length - 1);
            at += 4 + length;
            auto input = element(name.c_str(), at32(at), 1 + n, false);
            const auto format = at32(at + 4);
            input.stream = at32(at + 8);
            input.offset = at32(at + 12);
            input.format = format;
            // the components of the formats vertices come in
            input.width = format == 6 || format == 26 ? 3
                          : format == 16 || format == 34 || format == 35 || format == 37 ||
                                  format == 49 || format == 51
                              ? 2
                          : format == 41 || format == 54 || format == 61 ? 1
                                                                         : 4;
            input.mask = input.read = static_cast<std::uint8_t>((1u << input.width) - 1);
            shader.inputs.push_back(std::move(input));
            at += 24;
        }
        shader.outputs.push_back(element("SV_Position", 0, reg++, true));
        for (const auto parameter : parameters)
            shader.outputs.push_back(element("TEXCOORD", parameter, reg++, false));
    } else {
        shader.inputs.push_back(element("SV_Position", 0, reg++, true));
        for (const auto parameter : parameters)
            shader.inputs.push_back(element("TEXCOORD", parameter, reg++, false));
        for (const auto target : targets)
            shader.outputs.push_back(element("SV_Target", target, target, true));
        if (depth) {
            shader.outputs.push_back(element("SV_Depth", 0, 8, true));
            shader.outputs.back().width = 1;
        }
    }
    return rdna::translate(stage, shader, why);
}

std::vector<std::uint8_t> console_program_shader(ShaderStage stage,
                                                 std::span<const std::uint32_t> words,
                                                 Bytes root_signature, Bytes layout,
                                                 std::string *why, Bytes records,
                                                 BytecodeFormat format) {
    std::string said;
    auto source = console_program_source(stage, words, root_signature, &said, layout, records);
    // XV_PSO_SOLID: every pixel program of a cached pipeline writes one colour to its first
    // target, to tell whether what is drawn with them gets there at all
    if (static const bool solid = std::getenv("XV_PSO_SOLID") != nullptr;
        solid && source && stage == ShaderStage::pixel)
        if (const auto at = source->rfind("    return output;"); at != std::string::npos)
            source->insert(at, "    output.f0 = 1;\n");
    // kept in the shader cache by what was translated: a title makes thousands of these as
    // it starts, and the host's compiler takes long enough over them for the title's own
    // watch on its threads to end it
    std::vector<std::uint8_t> shader;
    std::filesystem::path kept;
    if (source && !cache_folder.empty()) {
        const auto ext = format == BytecodeFormat::spirv ? ".spv" : ".dxil";
        kept =
            cache_folder /
            (hash_name({reinterpret_cast<const std::uint8_t *>(source->data()), source->size()}) +
             (stage == ShaderStage::vertex ? "-cv" : "-cp") + ext);
        shader = read_file(kept);
    }
    // XV_SHADER_CODE=<folder>: the translation, under the name it is kept by
    if (const auto *const dump = std::getenv("XV_SHADER_CODE"); dump && source && !kept.empty())
        write_file(std::filesystem::path(dump) / (kept.stem().string() + ".hlsl"),
                   {reinterpret_cast<const std::uint8_t *>(source->data()), source->size()});
    if (source && shader.empty()) {
        shader = compile_now(stage, *source, false, &said, true, true, format);
        if (!shader.empty() && !kept.empty())
            write_file(kept, shader);
    }
    if (source && shader.empty())
        said = "the host's compiler: " + said;
    else if (source && !kept.empty())
        said = kept.stem().string(); // what it is kept as, for the one who asks
    if (why)
        *why = said;
    return shader;
}

void use_heap_shaders(bool on) { heap_shaders = on; }

HeapLayout shader_heap_layout(Bytes container) {
    HeapLayout layout;
    const auto file = code_container(container);
    const auto at32 = [&](std::size_t at) {
        std::uint32_t value = 0;
        if (at + 4 <= file.size())
            std::memcpy(&value, file.data() + at, 4);
        return value;
    };
    if (file.size() < 0x140 || std::memcmp(file.data(), "FSSM", 4))
        return layout;
    std::size_t at = std::size_t{at32(0xc0)} + at32(0xc8);
    while (at32(at) == 0xbf9f0000)
        at += 4;
    const auto layouts = at32(0xf8), reads = at32(0xfc);
    if (!layouts || layouts >= 4096 || reads >= 4096 ||
        at + 20ull * (layouts + reads) > file.size())
        return layout;
    // a mesh shader's (its record in the mesh slot) user register n is s(n + 8)
    const std::uint32_t offset = at32(0x58) != 0xdeadbeef ? 8 : 0;
    for (std::uint32_t n = 0; n < layouts; ++n) {
        const auto entry = at + 20 * n;
        const auto type = at32(entry);
        if (type == 0 || type == 1 || type == 3)
            layout.entries.push_back(
                {type, file[entry + 16] + offset, at32(entry + 8), file[entry + 17]});
    }
    for (std::uint32_t n = 0; n < reads; ++n) {
        const auto entry = at + 20 * (layouts + n);
        const auto kind = at32(entry);
        const auto type = kind == 0x300   ? 0u
                          : kind == 0x303 ? 1u
                          : kind == 0x302 ? 2u
                          : kind == 2     ? 3u
                                          : ~0u;
        if (type != ~0u)
            layout.reads.push_back({type, file[entry + 17] + offset, at32(entry + 4) / 8,
                                    file[entry + 16] == 4 ? at32(entry + 12) : 0});
    }
    return layout;
}

bool console_only_shader(Bytes container) {
    // The program header says where its bitcode is, from the "DXIL" at offset 8. A shader
    // with console code may have its bitcode as well, and then the host runs that.
    if (!part(container, "ACCC").empty() && !shader_has_dxil(container))
        return true;
    const auto dxil = part(container, "DXIL");
    if (dxil.size() < 28 || std::memcmp(dxil.data() + 24, "XDAT", 4))
        return !part(container, "ACGS").empty() && !shader_has_dxil(container);
    return !shader_has_dxil(container);
}

bool shader_has_dxil(Bytes container) {
    const auto dxil = part(container, "DXIL");
    if (dxil.size() < 24)
        return false;
    const std::size_t bitcode = 8 + std::size_t{word(dxil, 16)};
    static constexpr std::uint8_t magic[] = {0x42, 0x43, 0xc0, 0xde};
    return bitcode + 4 <= dxil.size() && !std::memcmp(dxil.data() + bitcode, magic, 4);
}

std::vector<std::uint32_t> console_shader_code(Bytes container) {
    const auto file = code_container(container);
    const Bytes bytes(file);
    // The header has one slot per kind of shader, unused ones filled with a marker; the one
    // in use leads to a record that has where the code is and how long, padding included.
    std::uint32_t record = 0;
    for (std::size_t slot = 0x18; slot < 0x78 && !record; slot += 8)
        if (word(bytes, slot) != 0xdeadbeef)
            record = word(bytes, slot);
    auto start = word(bytes, record + 0x10);
    const auto size = word(bytes, record + 0x18);
    if (!record || start % 4 || start >= bytes.size() || size > bytes.size() - start)
        return {};
    std::vector<std::uint32_t> code;
    constexpr std::uint32_t end_program = 0xbf810000;
    for (auto at = start; at + 4 <= start + size; at += 4) {
        const auto value = word(bytes, at);
        if (code.empty() && !value) // zero words lead in
            continue;
        code.push_back(value);
        if (value == end_program)
            return code;
    }
    return {};
}

namespace {
// what a host shader is made from, which says its name in the shader cache: the title's
// shader, the model asked for, the inputs that are signed, the pipeline's root signature for
// one with none of its own, and whether it reads the heaps itself
// (the same from the hash names of the shader and of the root signature, the latter empty
// where there is none)
std::string cache_name(ShaderStage stage, const std::string &container, HostShaderModel model,
                       std::uint32_t signed_inputs, const std::string &root, bool heaps,
                       std::string_view more = {}) {
    const char letter = "vpc123m"[static_cast<int>(stage)];
    const char *const model_name = model == HostShaderModel::spirv       ? "-spirv"
                                   : model == HostShaderModel::sm6       ? "-sm6"
                                   : model == HostShaderModel::automatic ? "-auto"
                                                                         : "";
    return container + "-" + letter + "-v" + std::to_string(translator_version) + model_name +
           (signed_inputs ? "-s" + std::to_string(signed_inputs) : "") +
           (root.empty() ? "" : "-r" + root) + std::string(more) + (heaps ? "-heaps" : "");
}
std::string cache_name(ShaderStage stage, Bytes container, HostShaderModel model,
                       std::uint32_t signed_inputs, Bytes root_signature, bool heaps,
                       std::string_view more = {}) {
    return cache_name(stage, hash_name(container), model, signed_inputs,
                      root_signature.empty() ? std::string{}
                                             : hash_name(root_signature).substr(0, 12),
                      heaps, more);
}
// The shaders the running title asked for, one file each in its own folder of the shader
// cache, so that a later run makes them before the title starts (precompile_shaders). A file
// is "XVSJ", version 1, stage, model, heaps, signed inputs, the sizes of the shader and of
// the root signature, then both.
std::filesystem::path journal;
constexpr std::uint32_t journal_version = 1;
void note_in_journal(ShaderStage stage, Bytes container, HostShaderModel model,
                     std::uint32_t signed_inputs, Bytes root_signature) {
    if (journal.empty())
        return;
    const std::uint32_t header[] = {0x4a535658u,
                                    journal_version,
                                    static_cast<std::uint32_t>(stage),
                                    static_cast<std::uint32_t>(model),
                                    heap_shaders,
                                    signed_inputs,
                                    static_cast<std::uint32_t>(container.size()),
                                    static_cast<std::uint32_t>(root_signature.size())};
    std::vector<std::uint8_t> bytes(sizeof header);
    std::memcpy(bytes.data(), header, sizeof header);
    bytes.insert(bytes.end(), container.begin(), container.end());
    bytes.insert(bytes.end(), root_signature.begin(), root_signature.end());
    const auto file = journal / (hash_name(bytes) + ".xvsj");
    if (std::error_code error; !std::filesystem::exists(file, error))
        write_file(file, bytes);
}
std::span<const std::uint8_t> make_host_shader(ShaderStage stage, Bytes container,
                                               HostShaderModel model,
                                               std::span<const PackedInput> packed,
                                               Bytes root_signature) {
    // only a shader with no root signature of its own is made for the pipeline's
    if (!part(container, "RTS0").empty())
        root_signature = {};
    const char letter = "vpc123m"[static_cast<int>(stage)];
    const auto hash = hash_name(container);
    // a vertex shader for a layout with packed signed inputs is another shader
    std::uint32_t signed_inputs = 0;
    if (stage == ShaderStage::vertex && !packed.empty()) {
        const auto inputs = signature(container, "ISG1");
        for (std::size_t i = 0; i < inputs.size() && i < 32; ++i)
            for (const auto &one : packed)
                if (one.index == inputs[i].index && xv::iequals(one.name, inputs[i].name))
                    signed_inputs |= 1u << i;
    }
    // XV_SHADER_STAND_INS: no translation, to tell what a translated shader breaks; with a
    // value, the letters of the stages that are still translated (v, p, c)
    static const char *const stand_ins = std::getenv("XV_SHADER_STAND_INS");
    const char stage_letter = "vpc123m"[static_cast<int>(stage)];
    // XV_SHADER_FORCE=<hash>-<stage>[,...]: those shaders alone get a stand-in, each named by
    // its hash or the start of it and its stage's letter (as XV_D3D_DRED names them)
    static const auto forced = [] {
        std::vector<std::pair<std::string, char>> list;
        const std::string text =
            std::getenv("XV_SHADER_FORCE") ? std::getenv("XV_SHADER_FORCE") : "";
        for (std::size_t at = 0; at < text.size();) {
            const auto end = std::min(text.find(',', at), text.size());
            const auto entry = text.substr(at, end - at);
            if (const auto dash = entry.rfind('-');
                dash != std::string::npos && dash + 2 == entry.size())
                list.emplace_back(entry.substr(0, dash), entry.back());
            at = end + 1;
        }
        return list;
    }();
    const bool forced_stand_in = std::any_of(forced.begin(), forced.end(), [&](const auto &entry) {
        return entry.second == stage_letter && !entry.first.empty() &&
               hash.starts_with(entry.first);
    });
    const bool stand_ins_only =
        forced_stand_in || (stand_ins && !std::strchr(stand_ins, stage_letter));
    // XV_SHADER_SOLID: every translated pixel shader writes one colour to its first target,
    // to tell whether what is drawn with them gets to the screen at all
    static const bool solid = std::getenv("XV_SHADER_SOLID") != nullptr;
    const auto name = cache_name(stage, container, model, signed_inputs, root_signature,
                                 heap_shaders, stand_ins_only ? "-stand-in" : "") +
                      (solid ? std::string("-solid") + std::getenv("XV_SHADER_SOLID") : "") +
                      model_cache_extension(model);
    // one thread makes a shader, and the others that want the same one wait for it: titles
    // make their pipelines on many threads, and the host's compiler is slow
    {
        std::unique_lock lock(mutex);
        made_one.wait(lock, [&] { return !making.count(name); });
        if (const auto found = made.find(name); found != made.end())
            return found->second;
        making.insert(name);
    }
    if (!stand_ins_only && !solid)
        note_in_journal(stage, container, model, signed_inputs, root_signature);
    const auto &folder = cache_folder;
    std::vector<std::uint8_t> shader;
    // XV_SHADER_WHY: every shader made anew, and what stopped the ones with a stand-in
    static const bool asking = std::getenv("XV_SHADER_WHY") != nullptr;
    static std::map<std::string, unsigned> reasons;
    if (!folder.empty() && !asking)
        shader = read_file(folder / name);
    const auto code = console_shader_code(container);
    // XV_SHADER_CODE=<folder>: of every console shader met, the machine code (.bin), the
    // whole of what it was stored in (.fssm) and the shader itself (.dxbc)
    if (const auto *const dump = std::getenv("XV_SHADER_CODE")) {
        const auto base = std::filesystem::path(dump) / (hash + "-" + letter);
        const auto ext = [&](const char *suffix) {
            auto p = base;
            p += suffix;
            return p;
        };
        if (!code.empty())
            write_file(ext(".bin"),
                       {reinterpret_cast<const std::uint8_t *>(code.data()), code.size() * 4});
        write_file(ext(".fssm"), code_container(container));
        write_file(ext(".dxbc"), container); // the shader as the title has it
        if (!root_signature.empty())
            write_file(ext(".rts0"), root_signature);
    }
    if (shader.empty()) {
        std::string why = "stand-ins asked for";
        bool needs_sm6 = false;
        std::optional<std::string> source;
        if (!stand_ins_only)
            on_large_stack([&] {
                source = translated_source(stage, container, &why, nullptr, &needs_sm6,
                                           signed_inputs, root_signature);
            });
        const bool sm6 = model == HostShaderModel::spirv || model == HostShaderModel::sm6 ||
                         (model == HostShaderModel::automatic && needs_sm6);
        if (needs_sm6 && !sm6) {
            source.reset();
            why = "the pipeline needs Shader Model 5 shaders";
        }
        // XV_SHADER_SKIP=<text>[,<text>...]: a stand-in for the shaders whose HLSL has any
        // of these in it, to find which kind of shader breaks something
        if (const auto *const skip = std::getenv("XV_SHADER_SKIP"); skip && source) {
            const std::string list = skip;
            for (std::size_t at = 0; at <= list.size() && source;) {
                const auto end = std::min(list.find(',', at), list.size());
                if (end > at && source->find(list.substr(at, end - at)) != std::string::npos)
                    source.reset();
                at = end + 1;
            }
        }
        if (solid && source && stage == ShaderStage::pixel)
            if (const auto at = source->rfind("    return output;"); at != std::string::npos)
                source->insert(at, "    output.f0 = float4(1.0, 0.0, 1.0, 1.0);\n");
        // with the value 2, every vertex shader that has its vertex's number puts its
        // vertices at the corners of a triangle over the whole target as well
        if (solid && source && stage == ShaderStage::vertex &&
            std::getenv("XV_SHADER_SOLID")[0] == '2' &&
            source->find("uint xv_vertex : SV_VertexID") != std::string::npos)
            if (const auto at = source->rfind("    return output;"); at != std::string::npos)
                source->insert(at,
                               "    output.f0 = float4(float(input.xv_vertex & 1u) * 4.0 - 1.0, "
                               "1.0 - float(input.xv_vertex & 2u) * 2.0, 0.5, 1.0);\n");
        // XV_SHADER_CODE: the HLSL made for it as well
        if (const auto *const dump = std::getenv("XV_SHADER_CODE"); dump && source) {
            const auto text = std::filesystem::path(dump) / (hash + "-" + letter + ".hlsl");
            write_file(text,
                       {reinterpret_cast<const std::uint8_t *>(source->data()), source->size()});
        }
        const bool kept = !folder.empty() && !asking;
        const auto format = model_bytecode_format(model, needs_sm6);
        if (source) {
            if (format == BytecodeFormat::spirv && !solid &&
                !shader::has_compiler(BytecodeFormat::spirv)) {
                if (auto direct = shader::translate_container_spirv(stage, container, &why))
                    shader = std::move(*direct);
            } else {
                on_large_stack([&] {
                    shader = compile(stage, *source, kept ? folder / name : std::filesystem::path{},
                                     format);
                });
                if (shader.empty() && format == BytecodeFormat::spirv && !solid)
                    if (auto direct = shader::translate_container_spirv(stage, container))
                        shader = std::move(*direct);
            }
        }
        const bool done = !shader.empty();
        // a pipeline whose shaders read the heaps is of the newer model in every stage: a
        // stand-in for one of them is too
        const bool stands_in = model != HostShaderModel::sm6 || heap_shaders ||
                               stage == ShaderStage::mesh || model == HostShaderModel::spirv;
        if (done || stands_in)
            ++(done ? translated : stood_in);
        const std::lock_guard lock(mutex);
        notes[hash + "-" + letter + (heap_shaders ? "h" : "")] =
            done ? "translated" : "stand-in (" + (source ? "the host's compiler" : why) + ")";
        if (!done && stands_in) {
            if (asking)
                ++reasons[std::string(1, letter) + ": " + (source ? "the host's compiler" : why)];
            const auto text = stand_in(stage, container);
            if (const auto *const dump = std::getenv("XV_SHADER_CODE"))
                write_file(std::filesystem::path(dump) / (hash + "-" + letter + ".stand-in.hlsl"),
                           {reinterpret_cast<const std::uint8_t *>(text.data()), text.size()});
            const auto stand_in_fmt = model == HostShaderModel::spirv ? BytecodeFormat::spirv
                                      : (heap_shaders || stage == ShaderStage::mesh)
                                          ? BytecodeFormat::dxil
                                          : BytecodeFormat::dxbc;
            shader = compile(stage, text, {}, stand_in_fmt);
            if (shader.empty() && stand_in_fmt == BytecodeFormat::spirv)
                shader = shader::make_standin_spirv_bytes(stage);
        } else if (done && kept) {
            // only what was translated is kept: a stand-in is made again, in case the next
            // version translates the shader
            write_file(folder / name, shader);
        }
        const auto total = translated + stood_in;
        if (std::has_single_bit(total))
            std::fprintf(stderr,
                         "[Runtime] console shaders made for the host so far: %u translated, %u "
                         "with a stand-in that draws nothing%s\n",
                         translated.load(), stood_in.load(),
                         folder.empty() ? "" : " (kept in the shader cache)");
        if (asking && std::has_single_bit(total) && total >= 256)
            for (const auto &[reason, count] : reasons)
                std::fprintf(stderr, "[Runtime]   %u stopped by %s\n", count, reason.c_str());
    }
    const std::lock_guard lock(mutex);
    notes.try_emplace(hash + "-" + letter + (heap_shaders ? "h" : ""), "translated");
    making.erase(name);
    made_one.notify_all();
    if (!folder.empty() && (shader.size() > 131072 || made_bytes + shader.size() > (24ull << 20))) {
        if (recent_large.size() >= 16)
            recent_large.pop_front();
        recent_large.push_back(std::move(shader));
        return recent_large.back();
    }
    made_bytes += shader.size();
    return made.emplace(name, std::move(shader)).first->second;
}
} // namespace

void set_shader_cache(std::filesystem::path folder) { cache_folder = std::move(folder); }
const std::filesystem::path &shader_cache() { return cache_folder; }
void set_shader_journal(std::filesystem::path folder) { journal = std::move(folder); }

namespace {
// What a journal entry's file says of its shader, as far as its name in the cache goes, and
// the version of the translator the cache last had it settled by (made, or noted as not
// made). The journal's index keeps these, so that a later start reads neither the entries
// it knows nor the cache for the ones settled by this version.
struct Noted {
    ShaderStage stage;
    HostShaderModel model;
    bool heaps;
    std::uint32_t signed_inputs;
    std::string container, root; // hash names, as cache_name has them
    int settled = 0;
};
constexpr char index_name[] = "index.txt";
constexpr char index_heading[] = "XVSI 1";
// a journal entry's header, if the file is one
std::optional<std::array<std::uint32_t, 8>> journal_header(Bytes bytes) {
    std::array<std::uint32_t, 8> header{};
    if (bytes.size() < sizeof header)
        return std::nullopt;
    std::memcpy(header.data(), bytes.data(), sizeof header);
    if (header[0] != 0x4a535658u || header[1] != journal_version || header[2] > 6 ||
        header[3] > 3 || sizeof header + std::uint64_t{header[6]} + header[7] != bytes.size())
        return std::nullopt;
    return header;
}
// one line an entry: its file's stem, stage, model, heaps, signed inputs, the hash names of
// the shader and of the root signature ("-" for none), and the version that settled it
std::map<std::string, Noted> read_index(const std::filesystem::path &folder) {
    std::map<std::string, Noted> index;
    std::ifstream file(folder / index_name);
    std::string line;
    if (!std::getline(file, line) || line != index_heading)
        return index;
    while (std::getline(file, line)) {
        char stem[33]{}, container[33]{}, root[33]{};
        unsigned stage = 0, model = 0, heaps = 0, signed_inputs = 0;
        int settled = 0;
        if (std::sscanf(line.c_str(), "%32s %u %u %u %u %32s %32s %d", stem, &stage, &model, &heaps,
                        &signed_inputs, container, root, &settled) != 8 ||
            stage > 6 || model > 3)
            continue;
        index[stem] = {static_cast<ShaderStage>(stage),
                       static_cast<HostShaderModel>(model),
                       heaps != 0,
                       signed_inputs,
                       container,
                       std::strcmp(root, "-") ? root : "",
                       settled};
    }
    return index;
}
void write_index(const std::filesystem::path &folder, const std::map<std::string, Noted> &index) {
    std::string text = std::string(index_heading) + "\n";
    for (const auto &[stem, noted] : index) {
        char line[192];
        std::snprintf(line, sizeof line, "%s %u %u %u %u %s %s %d\n", stem.c_str(),
                      static_cast<unsigned>(noted.stage), static_cast<unsigned>(noted.model),
                      noted.heaps ? 1u : 0u, noted.signed_inputs, noted.container.c_str(),
                      noted.root.empty() ? "-" : noted.root.c_str(), noted.settled);
        text += line;
    }
    write_file(folder / index_name,
               {reinterpret_cast<const std::uint8_t *>(text.data()), text.size()});
}
} // namespace

std::shared_ptr<Precompile> precompile_shaders(const std::filesystem::path &cache,
                                               const std::filesystem::path &folder,
                                               unsigned threads) {
    auto work = std::make_shared<Precompile>();
    // The journal is looked at on a thread of its own too, so that the caller can say how
    // far that is: one the index does not know yet is read whole, once.
    std::thread([work, cache, folder, threads] {
        struct Entry {
            std::filesystem::path file;
            std::string stem, name;
            bool settled = false;
        };
        struct Shared {
            std::map<std::string, Noted> index;
            std::vector<Entry> entries;
            std::atomic<std::size_t> next{0};
            std::atomic<unsigned> left{0};
        };
        auto shared = std::make_shared<Shared>();
        std::vector<std::filesystem::path> files;
        std::error_code error;
        for (const auto &item : std::filesystem::directory_iterator(folder, error))
            if (item.path().extension() == ".xvsj")
                files.push_back(item.path());
        work->journal = files.size();
        auto known = read_index(folder);
        bool changed = false;
        for (const auto &file : files) {
            ++work->looked;
            auto stem = file.stem().string();
            Noted noted{};
            if (const auto found = known.find(stem); found != known.end()) {
                noted = std::move(found->second);
            } else {
                const auto bytes = read_file(file);
                const auto header = journal_header(bytes);
                if (!header)
                    continue;
                const Bytes all(bytes);
                const auto root = all.subspan(32 + (*header)[6]);
                noted = {static_cast<ShaderStage>((*header)[2]),
                         static_cast<HostShaderModel>((*header)[3]),
                         (*header)[4] != 0,
                         (*header)[5],
                         hash_name(all.subspan(32, (*header)[6])),
                         root.empty() ? std::string{} : hash_name(root).substr(0, 12)};
                changed = true;
            }
            if (noted.settled != translator_version) {
                auto name = cache_name(noted.stage, noted.container, noted.model,
                                       noted.signed_inputs, noted.root, noted.heaps) +
                            model_cache_extension(noted.model);
                // made already, or not made by this version of the translator
                if (std::filesystem::exists(cache / name, error) ||
                    std::filesystem::exists(cache / (name + ".none"), error)) {
                    noted.settled = translator_version;
                    changed = true;
                } else {
                    shared->entries.push_back({file, stem, std::move(name)});
                }
            }
            shared->index.emplace(std::move(stem), std::move(noted));
        }
        // what is no longer in the journal leaves the index too
        if (changed || shared->index.size() != known.size())
            write_index(folder, shared->index);
        work->total = shared->entries.size();
        work->scanned = true;
        if (shared->entries.empty()) {
            work->finished = true;
            return;
        }
        const auto count = std::clamp(threads, 1u, static_cast<unsigned>(work->total));
        shared->left = count;
        for (unsigned n = 0; n < count; ++n)
            std::thread([work, shared, cache, folder] {
            // what the title asks for meanwhile goes first, if it was let start
#ifdef _WIN32
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
                for (std::size_t at; (at = shared->next++) < shared->entries.size();) {
                    auto &entry = shared->entries[at];
                    {
                        // one the title is making itself is left to it
                        std::unique_lock lock(mutex);
                        if (made.count(entry.name) || making.count(entry.name)) {
                            ++work->done;
                            continue;
                        }
                        making.insert(entry.name);
                    }
                    const auto bytes = read_file(entry.file);
                    const auto header = journal_header(bytes);
                    std::vector<std::uint8_t> shader;
                    if (header) {
                        const auto stage = static_cast<ShaderStage>((*header)[2]);
                        const auto model = static_cast<HostShaderModel>((*header)[3]);
                        heap_shaders = (*header)[4] != 0;
                        const Bytes all(bytes);
                        bool needs_sm6 = false;
                        std::string why;
                        on_large_stack([&] {
                            auto source = translated_source(stage, all.subspan(32, (*header)[6]),
                                                            &why, nullptr, &needs_sm6, (*header)[5],
                                                            all.subspan(32 + (*header)[6]));
                            const bool sm6 = model == HostShaderModel::spirv ||
                                             model == HostShaderModel::sm6 ||
                                             (model == HostShaderModel::automatic && needs_sm6);
                            if (source && needs_sm6 && !sm6) {
                                why = "the pipeline needs Shader Model 5 shaders";
                            } else if (source) {
                                why = "the host's compiler";
                                shader = compile_now(stage, *source, false, &why, true, true,
                                                     model_bytecode_format(model, needs_sm6));
                            }
                        });
                        // what the host's compiler turns down as well: it is given the same
                        // shader by this version of the translator, which a run of the title
                        // still tries for itself
                        write_file(shader.empty() ? cache / (entry.name + ".none")
                                                  : cache / entry.name,
                                   shader.empty()
                                       ? Bytes{reinterpret_cast<const std::uint8_t *>(why.data()),
                                               why.size()}
                                       : Bytes{shader});
                        entry.settled = true;
                    }
                    ++(shader.empty() ? work->failed : work->made);
                    ++work->done;
                    const std::lock_guard lock(mutex);
                    making.erase(entry.name);
                    made_one.notify_all();
                }
                if (--shared->left)
                    return;
                for (const auto &entry : shared->entries)
                    if (entry.settled)
                        shared->index[entry.stem].settled = translator_version;
                write_index(folder, shared->index);
                work->finished = true;
            }).detach();
    }).detach();
    return work;
}

std::vector<JournalShader> journal_shaders(const std::filesystem::path &cache,
                                           const std::filesystem::path &folder) {
    std::vector<JournalShader> shaders;
    const auto known = read_index(folder);
    std::error_code error;
    for (const auto &item : std::filesystem::directory_iterator(folder, error)) {
        if (item.path().extension() != ".xvsj")
            continue;
        JournalShader shader;
        shader.file = item.path();
        shader.bytes = item.file_size(error);
        if (const auto found = known.find(item.path().stem().string()); found != known.end()) {
            const auto &noted = found->second;
            shader.stage = noted.stage;
            shader.model = noted.model;
            shader.heaps = noted.heaps;
            shader.signed_inputs = noted.signed_inputs;
            shader.hash = noted.container;
            shader.root = noted.root;
        } else {
            const auto bytes = read_file(item.path());
            const auto header = journal_header(bytes);
            if (!header)
                continue;
            const Bytes all(bytes);
            const auto root = all.subspan(32 + (*header)[6]);
            shader.stage = static_cast<ShaderStage>((*header)[2]);
            shader.model = static_cast<HostShaderModel>((*header)[3]);
            shader.heaps = (*header)[4] != 0;
            shader.signed_inputs = (*header)[5];
            shader.hash = hash_name(all.subspan(32, (*header)[6]));
            shader.root = root.empty() ? std::string{} : hash_name(root).substr(0, 12);
        }
        const auto name = cache_name(shader.stage, shader.hash, shader.model, shader.signed_inputs,
                                     shader.root, shader.heaps) +
                          model_cache_extension(shader.model);
        if (std::filesystem::exists(cache / name, error)) {
            shader.state = JournalShader::State::made;
        } else if (std::filesystem::exists(cache / (name + ".none"), error)) {
            shader.state = JournalShader::State::failed;
            const auto why = read_file(cache / (name + ".none"));
            shader.why.assign(why.begin(), why.end());
        }
        shaders.push_back(std::move(shader));
    }
    return shaders;
}

std::optional<std::string> journal_shader_source(const JournalShader &shader, std::string *why) {
    const auto bytes = read_file(shader.file);
    const auto header = journal_header(bytes);
    if (!header) {
        if (why)
            *why = "not a journal entry";
        return std::nullopt;
    }
    const Bytes all(bytes);
    const bool before = heap_shaders;
    heap_shaders = (*header)[4] != 0;
    std::optional<std::string> source;
    on_large_stack([&] {
        source =
            translated_source(static_cast<ShaderStage>((*header)[2]), all.subspan(32, (*header)[6]),
                              why, nullptr, nullptr, (*header)[5], all.subspan(32 + (*header)[6]));
    });
    heap_shaders = before;
    return source;
}

int shader_translator_version() { return translator_version; }

std::string host_shader_note(ShaderStage stage, Bytes container, bool heaps) {
    const auto name = hash_name(container) + "-" + "vpc123m"[static_cast<int>(stage)];
    const std::lock_guard lock(mutex);
    const auto found = notes.find(heaps ? name + "h" : name);
    return name.substr(0, 8) + name.substr(name.size() - 2) + " " +
           (found == notes.end() ? "not made" : found->second);
}

std::span<const std::uint8_t> empty_compute_shader(BytecodeFormat format) {
    static std::mutex m;
    static std::map<BytecodeFormat, std::vector<std::uint8_t>> cached;
    const std::lock_guard lock(m);
    if (const auto it = cached.find(format); it != cached.end())
        return it->second;
    auto code = compile(ShaderStage::compute, stand_in(ShaderStage::compute, {}), {}, format);
    if (code.empty() && format == BytecodeFormat::spirv)
        code = shader::make_standin_spirv_bytes(ShaderStage::compute);
    return cached.emplace(format, std::move(code)).first->second;
}

std::span<const std::uint8_t> empty_vertex_shader(BytecodeFormat format) {
    static std::mutex m;
    static std::map<BytecodeFormat, std::vector<std::uint8_t>> cached;
    const std::lock_guard lock(m);
    if (const auto it = cached.find(format); it != cached.end())
        return it->second;
    auto code =
        compile(ShaderStage::vertex,
                "float4 main() : SV_Position { return float4(0.0, 0.0, 0.0, 0.0); }", {}, format);
    if (code.empty() && format == BytecodeFormat::spirv)
        code = shader::make_standin_spirv_bytes(ShaderStage::vertex);
    return cached.emplace(format, std::move(code)).first->second;
}

std::span<const std::uint8_t> empty_pixel_shader(BytecodeFormat format) {
    static std::mutex m;
    static std::map<BytecodeFormat, std::vector<std::uint8_t>> cached;
    const std::lock_guard lock(m);
    if (const auto it = cached.find(format); it != cached.end())
        return it->second;
    auto code = compile(ShaderStage::pixel, "void main() {}", {}, format);
    if (code.empty() && format == BytecodeFormat::spirv)
        code = shader::make_standin_spirv_bytes(ShaderStage::pixel);
    return cached.emplace(format, std::move(code)).first->second;
}

std::span<const std::uint8_t> host_shader(ShaderStage stage, Bytes container, HostShaderModel model,
                                          std::span<const PackedInput> packed,
                                          Bytes root_signature) {
    if (model != HostShaderModel::sm5 && model != HostShaderModel::spirv &&
        stage != ShaderStage::vertex && stage != ShaderStage::pixel && stage != ShaderStage::mesh)
        return {};
    if (model != HostShaderModel::spirv) {
        if (stage == ShaderStage::mesh)
            model = HostShaderModel::sm6;
        if (heap_shaders)
            model = HostShaderModel::sm6;
    }
    return make_host_shader(stage, container, model, packed, root_signature);
}
} // namespace xv::runtime::modules
