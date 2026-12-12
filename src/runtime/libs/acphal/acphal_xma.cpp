#include "runtime/libs/acphal/acphal_xma.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#include <windows.h>

// The audio processor's XMA contexts: each one takes XMA2 packets from two input buffers in
// turn and puts 16-bit sound in a ring of 256-byte blocks. Nothing decodes XMA here yet, so
// what comes out is silence of the length the packets say they hold; that is what a title
// which waits for a context's output needs in order to go on.
//
// The 64-byte context, as Forza Horizon 4 fills one in before it enables it and reads it
// afterwards (image+0x38395f4 to image+0x38396cc), in 32-bit words:
//   0  bits 0-11 packets in input buffer 0, bit 20 and 21 input buffer 0 and 1 hold data,
//      bits 22-26 blocks in the output ring, bits 27-31 the block the processor writes next
//   1  bits 0-11 packets in input buffer 1, bit 29 two channels, bit 31 the processor may
//      write to the ring
//   2  bits 0-25 the bit of the current input buffer the processor reads next
//   4  bit 31 the input buffer it reads from
//   5, 6, 7  the input buffers and the output ring, as addresses of the audio processor
//   9  bits 0-4 the block of the ring the title reads next
// The title takes the ring for full when both offsets meet and bit 31 of word 1 is clear,
// and for empty when they meet and it is set.
namespace xv::runtime::modules {
namespace {
constexpr std::uint32_t context_words = 16, packet_bytes = 2048, block_bytes = 256;
// a frame of XMA is 512 samples a channel; a block holds 128 samples of one channel
constexpr std::uint32_t blocks_per_frame = 4;
constexpr std::uint32_t enable_cmd = 5, disable_cmd = 7, skip_output_cmd = 0x12,
                        input_ready_cmd = 0x13;

struct Stream {
    bool enabled = false;
    std::uint32_t pending = 0; // blocks a channel, taken from the input and not yet written
};
std::mutex mutex;
std::uint32_t *contexts = nullptr;
std::vector<Stream> streams;
bool running = false;
void *(*apu_pointer)(std::uint32_t) = nullptr;

// The title writes other bits of the same word while the context runs
void set_bits(std::uint32_t *word, std::uint32_t mask, std::uint32_t value) {
    auto *const shared = reinterpret_cast<volatile LONG *>(word);
    for (;;) {
        const LONG old = *shared;
        const auto changed =
            static_cast<LONG>((static_cast<std::uint32_t>(old) & ~mask) | (value & mask));
        if (InterlockedCompareExchange(shared, changed, old) == old)
            return;
    }
}

// Takes the next packet of the input: its header's first six bits are the frames that start
// in it, its last eight the packets to pass over after it. False when there is no input.
bool next_packet(std::uint32_t *c, Stream &stream) {
    const auto current = c[4] >> 31;
    if (!(c[0] >> (20 + current) & 1))
        return false;
    const auto packets = (current ? c[1] : c[0]) & 0xfff;
    const auto *const input = static_cast<const std::uint8_t *>(apu_pointer(c[5 + current]));
    const auto packet = (c[2] & 0x03ffffff) / (packet_bytes * 8);
    auto next = packets;
    if (input && packet < packets) {
        const auto *const header = input + std::size_t{packet} * packet_bytes;
        stream.pending += (header[0] >> 2) * blocks_per_frame;
        next = packet + 1 + header[3];
    }
    if (next < packets) {
        set_bits(&c[2], 0x03ffffff, next * packet_bytes * 8 + 32);
    } else { // this buffer is used up, the other one is next
        set_bits(&c[0], 1u << (20 + current), 0);
        set_bits(&c[4], 1u << 31, current ? 0 : 1u << 31);
        set_bits(&c[2], 0x03ffffff, 32);
    }
    return true;
}

void run(std::uint32_t *c, Stream &stream) {
    for (;;) {
        const auto blocks = c[0] >> 22 & 31, channels = (c[1] >> 29 & 1) + 1;
        if (!(c[1] >> 31) || blocks < channels)
            return;
        const auto write = c[0] >> 27, read = c[9] & 31;
        const auto room = write == read ? blocks : (read + blocks - write) % blocks;
        if (room < channels)
            return;
        while (!stream.pending)
            if (!next_packet(c, stream))
                return;
        auto *const output = static_cast<std::uint8_t *>(apu_pointer(c[7]));
        if (!output)
            return;
        for (std::uint32_t i = 0; i < channels; ++i)
            std::memset(output + std::size_t{(write + i) % blocks} * block_bytes, 0, block_bytes);
        --stream.pending;
        const auto written = (write + channels) % blocks;
        set_bits(&c[0], 31u << 27, written << 27);
        if (written == read) { // full: the title says when there is room again
            set_bits(&c[1], 1u << 31, 0);
            return;
        }
    }
}

void work() {
    for (;;) {
        {
            const std::lock_guard lock(mutex);
            if (contexts)
                for (std::size_t i = 0; i < streams.size(); ++i)
                    if (streams[i].enabled)
                        run(contexts + i * context_words, streams[i]);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
} // namespace

void xma_contexts(void *array, std::uint32_t count, void *(*map)(std::uint32_t)) {
    const std::lock_guard lock(mutex);
    contexts = static_cast<std::uint32_t *>(array);
    streams.assign(array ? count : 0, {});
    apu_pointer = map;
}

void xma_command(std::uint32_t type, const std::uint32_t *data) {
    if (!data || (type != enable_cmd && type != disable_cmd && type != skip_output_cmd &&
                  type != input_ready_cmd))
        return;
    const std::lock_guard lock(mutex);
    const auto index = data[0];
    if (!contexts || index >= streams.size())
        return;
    auto *const c = contexts + std::size_t{index} * context_words;
    auto &stream = streams[index];
    switch (type) {
    case enable_cmd:
        stream = {true, 0};
        if (!running) {
            running = true;
            std::thread(work).detach();
            std::fprintf(stderr, "[Runtime] XMA contexts run, and give silence\n");
            std::fflush(stderr);
        }
        break;
    case disable_cmd:
        stream.enabled = false;
        break;
    case skip_output_cmd: // the title has done with this many blocks of the ring
        if (const auto blocks = c[0] >> 22 & 31) {
            set_bits(&c[9], 31, ((c[9] & 31) + data[1]) % blocks);
            set_bits(&c[1], 1u << 31, 1u << 31);
        }
        break;
    case input_ready_cmd: // input buffer data[1] holds data[2] packets
        if (data[1] < 2) {
            set_bits(&c[data[1]], 0xfff, data[2]);
            set_bits(&c[0], 1u << (20 + data[1]), data[3] ? 1u << (20 + data[1]) : 0);
        }
        break;
    }
}
} // namespace xv::runtime::modules
