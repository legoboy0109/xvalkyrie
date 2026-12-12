#include "runtime/libs/d3d12_x/d3d12_x_detail.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <shared_mutex>

// Bundles an Xbox One title keeps in its own memory, as Forza Horizon 4 makes one for each
// thing it draws in its world (image+0x2ab2f80) and runs them every frame (image+0x2c3179f):
//
//   - it records a bundle (a list of type 1) as usual, then asks the list for a size
//     (slot 91, no arguments);
//   - it takes that much of its memory, rounded up to 16 bytes, fills what the rounding
//     added with the word 0x80000000 and makes a placed buffer on it;
//   - it gives the list the place and the size (slot 92: a pointer to the address, the
//     rounded size) and closes it. The list is then reset and records the next bundle;
//   - in a direct list it runs the buffer (slot 74: the buffer, 0, the buffer's width, and
//     three zeros).
//
// On the console what is stored is the list's commands for the GPU. Here it is the calls
// the title made on the bundle, which slot 74 makes again on the list that runs it. The
// record lives in the title's memory as the console's does, so it is gone when the title
// lets go of the memory, and nothing is kept for it on the host.
namespace xv::runtime::modules::d3d12x {
namespace impl {
namespace {
constexpr std::uint64_t magic = 0x0001'4c44'4e42'5658; // "XVBNDL", version 1
constexpr std::size_t header_words = 2;                // the magic and the words that follow

// How a call is kept: the number of arguments after the list itself, and for a call that
// takes a pointer which argument that is (counted from 1), which one counts what it points
// to (0: one of them) and how many bytes each of those is.
struct Shape {
    std::uint8_t arguments = 6, pointer = 0, count = 0, bytes = 0;
    bool known = false;
};
Shape shape_of(std::size_t slot) {
    switch (slot) {
    case 12: // DrawInstanced
        return {4, 0, 0, 0, true};
    case 13: // DrawIndexedInstanced
        return {5, 0, 0, 0, true};
    case 20: // IASetPrimitiveTopology
    case 24: // OMSetStencilRef
    case 25: // SetPipelineState
    case 33: // the root signatures
    case 34:
        return {1, 0, 0, 0, true};
    case 21: // RSSetViewports
        return {2, 2, 1, sizeof(D3D12_VIEWPORT), true};
    case 22: // RSSetScissorRects
        return {2, 2, 1, sizeof(D3D12_RECT), true};
    case 23: // OMSetBlendFactor
        return {1, 1, 0, 4 * sizeof(float), true};
    case 32: // SetDescriptorHeaps
        return {2, 2, 1, sizeof(void *), true};
    case 35: // a root argument: a table, a constant buffer, a resource or what is written to
    case 36:
    case 41:
    case 42:
    case 43:
    case 44:
    case 45:
    case 46:
        return {2, 0, 0, 0, true};
    case 37: // a root constant
    case 38:
        return {3, 0, 0, 0, true};
    case 39: // root constants
    case 40:
        return {4, 3, 2, sizeof(std::uint32_t), true};
    case 47: // IASetIndexBuffer
        return {1, 1, 0, sizeof(D3D12_INDEX_BUFFER_VIEW), true};
    case 48: // IASetVertexBuffers
        return {3, 3, 2, sizeof(D3D12_VERTEX_BUFFER_VIEW), true};
    case 59: // ExecuteIndirect
        return {6, 0, 0, 0, true};
    default:
        return {};
    }
}
constexpr std::uint64_t pack(std::size_t slot, const Shape &shape, std::size_t payload) {
    return slot | std::uint64_t{shape.arguments} << 8 | std::uint64_t{shape.pointer} << 12 |
           std::uint64_t{payload} << 16;
}

// what the list keeps of a call; Reset starts over
void record(ListProxy *list, std::size_t slot, const std::uint64_t *arguments) {
    if (slot == 10) {
        list->recorded.clear();
        return;
    }
    if (slot < 12 || slot == 91 || slot == 92)
        return;
    auto shape = shape_of(slot);
    if (!shape.known) {
        static std::atomic<std::uint64_t> shown[3];
        if (!(shown[slot / 64].fetch_or(1ull << slot % 64) & 1ull << slot % 64)) {
            std::fprintf(stderr,
                         "[Runtime] a bundle the title may keep in its memory has a call of "
                         "command list slot %zu (%llx, %llx, %llx), kept as the values it was "
                         "given\n",
                         slot, arguments[0], arguments[1], arguments[2]);
            std::fflush(stderr);
        }
    }
    std::uint64_t kept[6];
    std::copy_n(arguments, 6, kept);
    const void *data = nullptr;
    std::size_t bytes = 0;
    if (shape.pointer) {
        auto &address = kept[shape.pointer - 1];
        // a count is 32 bits of its register
        bytes = (shape.count ? static_cast<std::uint32_t>(kept[shape.count - 1]) : 1u) *
                std::size_t{shape.bytes};
        if (address && bytes <= 4096 && committed_memory(address, bytes))
            data = reinterpret_cast<const void *>(address);
        else
            address = 0, bytes = 0, shape.pointer = 0; // a null pointer stays one
    }
    const std::size_t payload = (bytes + 7) / 8;
    auto &words = list->recorded;
    const auto at = words.size();
    words.resize(at + 1 + shape.arguments + payload);
    words[at] = pack(slot, shape, payload);
    std::copy_n(kept, shape.arguments, &words[at + 1]);
    if (payload)
        std::memcpy(&words[at + 1 + shape.arguments], data, bytes);
}
template <std::size_t Index>
std::uint64_t STDMETHODCALLTYPE recorded_method(void *self, std::uint64_t a, std::uint64_t b,
                                                std::uint64_t c, std::uint64_t d, std::uint64_t e,
                                                std::uint64_t f, std::uint64_t g, std::uint64_t h,
                                                std::uint64_t i, std::uint64_t j) {
    const std::uint64_t arguments[]{a, b, c, d, e, f};
    record(static_cast<ListProxy *>(self), Index, arguments);
    return reinterpret_cast<Raw>(layout_list_vtable[Index])(self, a, b, c, d, e, f, g, h, i, j);
}
template <std::size_t... Index>
std::array<Slot, list_slots> recorded_vtable_of(std::index_sequence<Index...>) {
    return {reinterpret_cast<Slot>(&recorded_method<Index>)...};
}

// A placed buffer's place in the title's memory, by the buffer. One made later where an
// older one was takes its entry, so the entries are no more than the buffers there were at
// once.
std::shared_mutex placed_mutex;
std::map<const void *, std::uint64_t> placed_buffers;
std::uint64_t placed_address(const void *buffer) {
    const std::shared_lock lock(placed_mutex);
    const auto found = placed_buffers.find(buffer);
    return found == placed_buffers.end() ? 0 : found->second;
}
void complain(const char *what, std::uint64_t address) {
    if (static std::atomic<int> shown{0}; shown++ < 8) {
        std::fprintf(stderr, "[Runtime] a bundle in the title's memory at %llx is not run: %s\n",
                     address, what);
        std::fflush(stderr);
    }
}
} // namespace

std::array<Slot, list_slots> recorded_list_vtable =
    recorded_vtable_of(std::make_index_sequence<list_slots>{});

void note_placed_buffer(ID3D12Resource *buffer, std::uint64_t address) {
    const std::unique_lock lock(placed_mutex);
    placed_buffers[buffer] = address;
}

UINT STDMETHODCALLTYPE indirect_bundle_size(void *self) {
    const auto words = header_words + static_cast<ListProxy *>(self)->recorded.size();
    return static_cast<UINT>(words * sizeof(std::uint64_t));
}

HRESULT STDMETHODCALLTYPE store_indirect_bundle(void *self, const std::uint64_t *address,
                                                UINT bytes) {
    const auto &recorded = static_cast<ListProxy *>(self)->recorded;
    const auto needed = (header_words + recorded.size()) * sizeof(std::uint64_t);
    if (!address || bytes < needed || !committed_memory(*address, needed))
        return E_INVALIDARG;
    auto *const words = reinterpret_cast<std::uint64_t *>(*address);
    words[0] = magic;
    words[1] = recorded.size();
    std::copy(recorded.begin(), recorded.end(), words + header_words);
    if (static std::atomic<bool> shown{false}; !shown.exchange(true)) {
        std::fprintf(stderr,
                     "[Runtime] the title keeps bundles in its memory (the first is %zu bytes): "
                     "their calls are made again on the list that runs one\n",
                     needed);
        std::fflush(stderr);
    }
    return S_OK;
}

void STDMETHODCALLTYPE execute_indirect_bundle(void *self, ID3D12Resource *buffer,
                                               std::uint64_t offset, UINT) {
    const auto base = placed_address(buffer);
    const auto address = base + offset;
    if (!base || !committed_memory(address, header_words * sizeof(std::uint64_t)))
        return complain("its buffer is not one placed in memory", address);
    const auto *const words = reinterpret_cast<const std::uint64_t *>(address);
    if (words[0] != magic)
        return complain("the memory holds no bundle stored there", address);
    const auto count = words[1];
    if (count > (1u << 20) || !committed_memory(address, (header_words + count) * 8))
        return complain("its length is past its memory", address);
    const auto *const body = words + header_words;
    auto *const vtable = static_cast<ListProxy *>(self)->vtable;
    for (std::uint64_t at = 0; at < count;) {
        const auto head = body[at];
        const std::size_t slot = head & 0xff, arguments = head >> 8 & 0xf,
                          pointer = head >> 12 & 0xf, payload = head >> 16;
        if (slot < 12 || slot >= list_slots || slot == 74 || slot == 91 || slot == 92 ||
            arguments > 6 || pointer > arguments || at + 1 + arguments + payload > count)
            return complain("a call in it is not one that was stored", address);
        std::uint64_t given[6]{};
        std::copy_n(&body[at + 1], arguments, given);
        if (pointer)
            given[pointer - 1] = reinterpret_cast<std::uint64_t>(&body[at + 1 + arguments]);
        reinterpret_cast<Raw>(vtable[slot])(self, given[0], given[1], given[2], given[3], given[4],
                                            given[5], 0, 0, 0, 0);
        at += 1 + arguments + payload;
    }
}
} // namespace impl
} // namespace xv::runtime::modules::d3d12x
