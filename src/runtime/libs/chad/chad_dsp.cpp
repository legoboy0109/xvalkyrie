#include "runtime/common/runtime.hpp"
#include "runtime/libs/chad/chad.hpp"
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>
#include <windows.h>

namespace xv::runtime::modules {
namespace {
constexpr HRESULT xdsp_e_no_device_resources = static_cast<HRESULT>(0x8ac810a2);
constexpr HRESULT xdsp_e_not_all_handles_deactivated = static_cast<HRESULT>(0x8ac810a4);

enum class ProcessType : std::uint32_t {
    none = 0,
    convolution = 1,
    forward_fft = 2,
    inverse_fft = 3
};

constexpr std::uint32_t option_polar = 4;

#pragma pack(push, 1)
struct ActivationParameters {
    ProcessType type;
    std::uint32_t options;
    std::uint32_t block_frame_count;
    std::uint32_t channel_count;
    std::uint32_t ir_length_in_floats;
    float *impulse_response;
};
struct DspCommand {
    float begin_scale;
    float end_scale;
    float *input_block_buffer;
    float *output_block_buffer;
    float *block_buffer_multiplier;
};
struct DspStatus {
    std::uint32_t last_submitted;
    std::uint32_t last_processed;
    std::uint32_t first_failed;
    HRESULT result;
};
#pragma pack(pop)
static_assert(sizeof(ActivationParameters) == 28 && sizeof(DspCommand) == 32 &&
              sizeof(DspStatus) == 16);

struct DspClient {
    float *base_buffer = nullptr;
    std::uint32_t base_length = 0;
    std::uint32_t max_streams = 256;
    std::uint32_t max_channels = 2;
    std::mutex mutex;
    std::uint32_t active_streams = 0;
};

struct DspStream {
    DspClient *client = nullptr;
    ActivationParameters params{};
    DspStatus status{0, 0, 0, S_OK};
    std::mutex mutex;
    std::uint32_t sequence = 0;
};

void fft_inplace(std::vector<std::complex<float>> &a, bool inverse) {
    const std::size_t n = a.size();
    for (std::size_t i = 1, j = 0; i < n; ++i) {
        std::size_t bit = n >> 1;
        for (; j & bit; bit >>= 1)
            j ^= bit;
        j ^= bit;
        if (i < j)
            std::swap(a[i], a[j]);
    }
    constexpr float pi = 3.14159265358979323846f;
    for (std::size_t len = 2; len <= n; len <<= 1) {
        const float angle = 2.0f * pi / static_cast<float>(len) * (inverse ? 1.0f : -1.0f);
        const std::complex<float> wlen(std::cos(angle), std::sin(angle));
        for (std::size_t i = 0; i < n; i += len) {
            std::complex<float> w(1.0f, 0.0f);
            for (std::size_t j = 0; j < len / 2; ++j) {
                const auto u = a[i + j];
                const auto v = a[i + j + len / 2] * w;
                a[i + j] = u + v;
                a[i + j + len / 2] = u - v;
                w *= wlen;
            }
        }
    }
    if (inverse) {
        const float inv_n = 1.0f / static_cast<float>(n);
        for (auto &x : a)
            x *= inv_n;
    }
}

HRESULT WINAPI xdsp_connect_with_limit(float *base_buffer, std::uint32_t base_length, std::uint32_t,
                                       std::uint32_t max_streams, std::uint32_t max_channels,
                                       DspClient **handle) {
    if (handle)
        *handle = nullptr;
    if (!base_buffer || !base_length || !max_streams || max_channels < 1 || max_channels > 2 ||
        !handle || (reinterpret_cast<std::uintptr_t>(base_buffer) & 0xf) != 0)
        return E_INVALIDARG;
    auto *const client = new DspClient{};
    client->base_buffer = base_buffer;
    client->base_length = base_length;
    client->max_streams = max_streams;
    client->max_channels = max_channels;
    *handle = client;
    return S_OK;
}

HRESULT WINAPI xdsp_connect(float *base_buffer, std::uint32_t base_length, std::uint32_t ir_seconds,
                            DspClient **handle) {
    return xdsp_connect_with_limit(base_buffer, base_length, ir_seconds, 256, 2, handle);
}

HRESULT WINAPI xdsp_disconnect(DspClient *client) {
    if (!client)
        return E_INVALIDARG;
    {
        const std::lock_guard lock(client->mutex);
        if (client->active_streams != 0)
            return xdsp_e_not_all_handles_deactivated;
    }
    delete client;
    return S_OK;
}

HRESULT WINAPI xdsp_activate(DspClient *client, const ActivationParameters *params,
                             DspStatus **status, DspStream **stream_out) {
    if (status)
        *status = nullptr;
    if (stream_out)
        *stream_out = nullptr;
    if (!client || !params || !status || !stream_out)
        return E_INVALIDARG;
    const auto frames = params->block_frame_count;
    const bool valid_frames = frames == 512 || frames == 1024 ||
                              (params->type != ProcessType::convolution && frames == 2048);
    if (!valid_frames || params->channel_count < 1 ||
        params->channel_count > client->max_channels ||
        (params->type != ProcessType::convolution && params->channel_count != 1) ||
        params->type < ProcessType::convolution || params->type > ProcessType::inverse_fft)
        return E_INVALIDARG;
    {
        const std::lock_guard lock(client->mutex);
        if (client->active_streams >= client->max_streams)
            return xdsp_e_no_device_resources;
        ++client->active_streams;
    }
    auto *const stream = new DspStream{};
    stream->client = client;
    stream->params = *params;
    *status = &stream->status;
    *stream_out = stream;
    return S_OK;
}

HRESULT WINAPI xdsp_deactivate(DspStream *stream) {
    if (!stream || !stream->client)
        return E_INVALIDARG;
    {
        const std::lock_guard lock(stream->client->mutex);
        if (stream->client->active_streams > 0)
            --stream->client->active_streams;
    }
    delete stream;
    return S_OK;
}

HRESULT submit_impl(DspStream *stream, const DspCommand *cmd, const float *envelope,
                    std::uint32_t *command_sequence) {
    if (!stream || !cmd || !command_sequence || !cmd->input_block_buffer ||
        !cmd->output_block_buffer)
        return E_INVALIDARG;
    const std::lock_guard lock(stream->mutex);
    const auto n = stream->params.block_frame_count;
    const auto channels = stream->params.channel_count;
    const float env_gain = envelope ? envelope[0] : 1.0f;
    if (stream->params.type == ProcessType::convolution) {
        const float begin = cmd->begin_scale * env_gain;
        const float end = cmd->end_scale * env_gain;
        const float step = (end - begin) / static_cast<float>(n);
        const bool deinterleaved = (stream->params.options & 2u) != 0 && channels == 2;
        if (deinterleaved) {
            for (std::uint32_t c = 0; c < channels; ++c)
                for (std::uint32_t i = 0; i < n; ++i)
                    cmd->output_block_buffer[c * n + i] =
                        cmd->input_block_buffer[c * n + i] * (begin + static_cast<float>(i) * step);
        } else {
            for (std::uint32_t i = 0; i < n; ++i) {
                const float gain = begin + static_cast<float>(i) * step;
                for (std::uint32_t c = 0; c < channels; ++c)
                    cmd->output_block_buffer[i * channels + c] =
                        cmd->input_block_buffer[i * channels + c] * gain;
            }
        }
    } else if (stream->params.type == ProcessType::forward_fft) {
        std::vector<std::complex<float>> buf(n);
        for (std::uint32_t i = 0; i < n; ++i) {
            const float mult = cmd->block_buffer_multiplier ? cmd->block_buffer_multiplier[i] : 1.f;
            buf[i] = {cmd->input_block_buffer[i] * mult, 0.0f};
        }
        fft_inplace(buf, false);
        const bool polar = (stream->params.options & option_polar) != 0;
        for (std::uint32_t i = 0; i < n; ++i) {
            cmd->output_block_buffer[2 * i] = polar ? std::abs(buf[i]) : buf[i].real();
            cmd->output_block_buffer[2 * i + 1] = polar ? std::arg(buf[i]) : buf[i].imag();
        }
    } else if (stream->params.type == ProcessType::inverse_fft) {
        std::vector<std::complex<float>> buf(n);
        const bool polar = (stream->params.options & option_polar) != 0;
        for (std::uint32_t i = 0; i < n; ++i) {
            const float a = cmd->input_block_buffer[2 * i];
            const float b = cmd->input_block_buffer[2 * i + 1];
            buf[i] = polar ? std::polar(a, b) : std::complex<float>(a, b);
        }
        fft_inplace(buf, true);
        for (std::uint32_t i = 0; i < n; ++i)
            cmd->output_block_buffer[i] = buf[i].real();
    }
    const auto seq = ++stream->sequence;
    stream->status.last_submitted = seq;
    stream->status.last_processed = seq;
    *command_sequence = seq;
    return S_OK;
}

HRESULT WINAPI xdsp_submit_command(DspStream *stream, const DspCommand *cmd,
                                   std::uint32_t *command_sequence) {
    return submit_impl(stream, cmd, nullptr, command_sequence);
}

HRESULT WINAPI xdsp_submit_command_with_envelope(DspStream *stream, const DspCommand *cmd,
                                                 const float *envelope,
                                                 std::uint32_t *command_sequence) {
    return submit_impl(stream, cmd, envelope, command_sequence);
}

template <class F> void *erase(F *function) { return reinterpret_cast<void *>(function); }
} // namespace

void install_chad(Registry &registry) {
    const std::pair<const char *, void *> functions[] = {
        {"XDspConnect", erase(xdsp_connect)},
        {"XDspConnectWithMaximumStreamLimit", erase(xdsp_connect_with_limit)},
        {"XDspDisconnect", erase(xdsp_disconnect)},
        {"XDspActivate", erase(xdsp_activate)},
        {"XDspDeactivate", erase(xdsp_deactivate)},
        {"XDspSubmitCommand", erase(xdsp_submit_command)},
        {"XDspSubmitCommandWithEnvelope", erase(xdsp_submit_command_with_envelope)}};
    for (const auto &[name, function] : functions)
        registry.add("chad.dll", name, function);
}
} // namespace xv::runtime::modules
