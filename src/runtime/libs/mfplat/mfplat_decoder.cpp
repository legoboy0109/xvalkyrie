#include "runtime/common/com_forward.hpp"
#include "runtime/common/runtime.hpp"
#include "runtime/libs/mfplat/mfplat.hpp"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>
#include <windows.h>

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mftransform.h>

// The decoders a title asks Media Foundation for (MFTEnumEx) are the host's, behind a
// forwarder that keeps count of what goes in and what comes out.
//
// A title that feeds a decoder one frame a sample may pair what comes out with what it put
// in by order alone, and wait for as many pictures as it gave samples (Burnout Paradise's
// movie player does: a ring of the frames it has fed, one taken off per picture). The host's
// H.264 decoder gives one picture fewer than it was fed, the console's gives them all, and
// such a title then waits for the missing one for ever: its movie never ends. So once a
// drained decoder has nothing more, the pictures still owed are made up from the last one it
// gave: the same picture again, which nobody sees at the end of a movie.
//
// XV_MF_TRACE: every sample in and picture out, with what the host answered.
namespace xv::runtime::modules {
namespace {
constexpr std::size_t activate_slots = 36, activate_object = 33;
constexpr std::size_t transform_slots = 26, process_message = 23, process_input = 24,
                      process_output = 25;

bool tracing() {
    static const bool enabled = std::getenv("XV_MF_TRACE") != nullptr;
    return enabled;
}

struct Decoder {
    std::uint64_t fed = 0, given = 0; // samples taken, pictures handed out
    bool draining = false;
    std::vector<std::uint8_t> last; // the last picture handed out
    LONGLONG last_time = 0, last_duration = 0;
};
std::mutex mutex;
std::map<Forwarder *, Decoder> decoders;

IMFTransform *host_of(Forwarder *self) { return static_cast<IMFTransform *>(forwarder_host(self)); }

HRESULT transform_query(Forwarder *self, REFIID iid, void **object) {
    if (iid != __uuidof(IUnknown) && iid != __uuidof(IMFTransform))
        return forwarder_host(self)->QueryInterface(iid, object);
    forwarder_add_ref(self);
    *object = self;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE transform_message(Forwarder *self, MFT_MESSAGE_TYPE message,
                                            ULONG_PTR parameter) {
    const auto result = host_of(self)->ProcessMessage(message, parameter);
    {
        const std::lock_guard lock(mutex);
        auto &decoder = decoders[self];
        if (message == MFT_MESSAGE_COMMAND_DRAIN)
            decoder.draining = true;
        else if (message == MFT_MESSAGE_COMMAND_FLUSH ||
                 message == MFT_MESSAGE_NOTIFY_BEGIN_STREAMING ||
                 message == MFT_MESSAGE_NOTIFY_START_OF_STREAM)
            decoder = {}; // what was fed is dropped, or a new stream begins
    }
    if (tracing()) {
        std::fprintf(stderr, "[Media] decoder %p message 0x%x: 0x%08lx\n",
                     static_cast<void *>(self), static_cast<unsigned>(message),
                     static_cast<unsigned long>(result));
        std::fflush(stderr);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE transform_input(Forwarder *self, DWORD stream, IMFSample *sample,
                                          DWORD flags) {
    const auto result = host_of(self)->ProcessInput(stream, sample, flags);
    std::uint64_t fed = 0;
    {
        const std::lock_guard lock(mutex);
        auto &decoder = decoders[self];
        if (SUCCEEDED(result)) {
            ++decoder.fed;
            decoder.draining = false;
        }
        fed = decoder.fed;
    }
    if (tracing()) {
        DWORD bytes = 0;
        if (sample)
            sample->GetTotalLength(&bytes);
        std::fprintf(stderr, "[Media] decoder %p sample of %lu bytes: 0x%08lx (%llu fed)\n",
                     static_cast<void *>(self), static_cast<unsigned long>(bytes),
                     static_cast<unsigned long>(result), static_cast<unsigned long long>(fed));
        std::fflush(stderr);
    }
    return result;
}

// the bytes of a sample's first buffer, into `bytes` or out of it
bool copy_picture(IMFSample *sample, std::vector<std::uint8_t> &bytes, bool out) {
    IMFMediaBuffer *buffer = nullptr;
    if (!sample || FAILED(sample->GetBufferByIndex(0, &buffer)))
        return false;
    BYTE *data = nullptr;
    DWORD capacity = 0, length = 0;
    bool done = false;
    if (SUCCEEDED(buffer->Lock(&data, &capacity, &length))) {
        if (out) {
            bytes.assign(data, data + length);
            done = true;
        } else if (capacity >= bytes.size()) {
            std::memcpy(data, bytes.data(), bytes.size());
            done = true;
        }
        buffer->Unlock();
        if (done && !out)
            buffer->SetCurrentLength(static_cast<DWORD>(bytes.size()));
    }
    buffer->Release();
    return done;
}

HRESULT STDMETHODCALLTYPE transform_output(Forwarder *self, DWORD flags, DWORD count,
                                           MFT_OUTPUT_DATA_BUFFER *samples, DWORD *status) {
    auto result = host_of(self)->ProcessOutput(flags, count, samples, status);
    auto *const sample = count && samples ? samples[0].pSample : nullptr;
    bool made_up = false;
    std::uint64_t fed = 0, given = 0;
    {
        const std::lock_guard lock(mutex);
        auto &decoder = decoders[self];
        if (SUCCEEDED(result)) {
            ++decoder.given;
            if (sample) {
                copy_picture(sample, decoder.last, true);
                sample->GetSampleTime(&decoder.last_time);
                sample->GetSampleDuration(&decoder.last_duration);
            }
        } else if (result == MF_E_TRANSFORM_NEED_MORE_INPUT && decoder.draining && decoder.given &&
                   decoder.given < decoder.fed && !decoder.last.empty() &&
                   copy_picture(sample, decoder.last, false)) {
            // a picture the host's decoder owes and will not give: the last one again
            decoder.last_time += decoder.last_duration;
            sample->SetSampleTime(decoder.last_time);
            sample->SetSampleDuration(decoder.last_duration);
            samples[0].dwStatus = 0;
            if (status)
                *status = 0;
            ++decoder.given;
            made_up = true;
            result = S_OK;
        }
        fed = decoder.fed, given = decoder.given;
    }
    if (made_up) {
        static bool said = false;
        if (!said) {
            said = true;
            std::fprintf(stderr, "[Runtime] a video decoder gave fewer pictures than it was fed: "
                                 "the last one stands in for the rest\n");
            std::fflush(stderr);
        }
    }
    if (tracing()) {
        std::fprintf(stderr, "[Media] decoder %p picture: 0x%08lx%s (%llu of %llu)\n",
                     static_cast<void *>(self), static_cast<unsigned long>(result),
                     made_up ? " made up" : "", static_cast<unsigned long long>(given),
                     static_cast<unsigned long long>(fed));
        std::fflush(stderr);
    }
    return result;
}

HRESULT activate_query(Forwarder *self, REFIID iid, void **object) {
    if (iid != __uuidof(IUnknown) && iid != __uuidof(IMFAttributes) && iid != __uuidof(IMFActivate))
        return forwarder_host(self)->QueryInterface(iid, object);
    forwarder_add_ref(self);
    *object = self;
    return S_OK;
}
HRESULT STDMETHODCALLTYPE activate(Forwarder *self, REFIID iid, void **object) {
    const auto result =
        static_cast<IMFActivate *>(forwarder_host(self))->ActivateObject(iid, object);
    if (SUCCEEDED(result) && object && *object && iid == __uuidof(IMFTransform))
        *object =
            make_forwarder(static_cast<IUnknown *>(*object), transform_slots, &transform_query,
                           {{process_message, reinterpret_cast<void *>(&transform_message)},
                            {process_input, reinterpret_cast<void *>(&transform_input)},
                            {process_output, reinterpret_cast<void *>(&transform_output)}});
    return result;
}

HRESULT WINAPI enumerate_transforms(GUID category, UINT32 flags,
                                    const MFT_REGISTER_TYPE_INFO *input,
                                    const MFT_REGISTER_TYPE_INFO *output, IMFActivate ***found,
                                    UINT32 *count) {
    using Enumerate = HRESULT(WINAPI *)(GUID, UINT32, const MFT_REGISTER_TYPE_INFO *,
                                        const MFT_REGISTER_TYPE_INFO *, IMFActivate ***, UINT32 *);
    static const auto enumerate =
        reinterpret_cast<Enumerate>(detail::host_export("mfplat.dll", "MFTEnumEx"));
    if (!enumerate)
        return E_NOTIMPL;
    const auto result = enumerate(category, flags, input, output, found, count);
    if (SUCCEEDED(result) && found && *found && count && category == MFT_CATEGORY_VIDEO_DECODER)
        for (UINT32 i = 0; i < *count; ++i)
            (*found)[i] = reinterpret_cast<IMFActivate *>(
                make_forwarder((*found)[i], activate_slots, &activate_query,
                               {{activate_object, reinterpret_cast<void *>(&activate)}}));
    return result;
}
} // namespace

void install_mfplat_decoders(Registry &registry) {
    registry.add("mfplat.dll", "MFTEnumEx", reinterpret_cast<void *>(&enumerate_transforms));
}
} // namespace xv::runtime::modules
