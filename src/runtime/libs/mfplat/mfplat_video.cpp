#include "runtime/common/com_forward.hpp"
#include "runtime/common/runtime.hpp"
#include "runtime/libs/d3d11_x/d3d11_x_wrap.hpp"
#include "runtime/libs/d3d12_x/d3d12_x.hpp"
#include "runtime/libs/mfplat/mfplat.hpp"
#include <atomic>
#include <cstdio>
#include <mutex>
#include <windows.h>

#include <d3d11.h>
#include <d3d12.h>
#include <mfobjects.h>
#include <unknwn.h>

namespace xv::runtime::modules {
namespace {
using durango::d3d11x::unwrap;

HRESULT WINAPI succeeded() { return S_OK; }
HRESULT WINAPI not_implemented() { return E_NOTIMPL; }

HRESULT manager_query(Forwarder *self, REFIID iid, void **object) {
    if (iid != __uuidof(IUnknown) && iid != __uuidof(IMFDXGIDeviceManager))
        return forwarder_host(self)->QueryInterface(iid, object);
    forwarder_add_ref(self);
    *object = self;
    return S_OK;
}
HRESULT STDMETHODCALLTYPE reset_device(Forwarder *self, IUnknown *device, UINT token) {
    return static_cast<IMFDXGIDeviceManager *>(forwarder_host(self))
        ->ResetDevice(static_cast<IUnknown *>(unwrap(device)), token);
}
HRESULT WINAPI create_device_manager(UINT *token, IMFDXGIDeviceManager **manager) {
    using Create = HRESULT(WINAPI *)(UINT *, IMFDXGIDeviceManager **);
    static const auto create =
        reinterpret_cast<Create>(detail::host_export("mfplat.dll", "MFCreateDXGIDeviceManager"));
    if (!create || !manager)
        return E_NOTIMPL;
    IMFDXGIDeviceManager *host = nullptr;
    const auto result = create(token, &host);
    if (SUCCEEDED(result))
        *manager = reinterpret_cast<IMFDXGIDeviceManager *>(make_forwarder(
            host, 10, &manager_query, {{7, reinterpret_cast<void *>(&reset_device)}}));
    return result;
}
HRESULT WINAPI reset_device_manager(IMFDXGIDeviceManager *manager, IUnknown *device, UINT token) {
    if (!manager || !device)
        return E_INVALIDARG;
    if (ID3D10Multithread *threads = nullptr;
        SUCCEEDED(static_cast<IUnknown *>(unwrap(device))->QueryInterface(&threads))) {
        threads->SetMultithreadProtected(TRUE);
        threads->Release();
    }
    return manager->ResetDevice(device, token);
}

template <class T> void drop(T *&object) {
    if (object)
        object->Release();
    object = nullptr;
}
struct SampleRenderer {
    void *const *vtable;
    std::atomic<ULONG> references{1};
    ID3D11VideoProcessorEnumerator *enumerator = nullptr;
    ID3D11VideoProcessor *processor = nullptr;
    UINT from_width = 0, from_height = 0, to_width = 0, to_height = 0;
};
HRESULT STDMETHODCALLTYPE renderer_query(SampleRenderer *self, REFIID, void **object) {
    ++self->references;
    *object = self;
    return S_OK;
}
ULONG STDMETHODCALLTYPE renderer_add_ref(SampleRenderer *self) { return ++self->references; }
ULONG STDMETHODCALLTYPE renderer_release(SampleRenderer *self) {
    const auto left = --self->references;
    if (!left) {
        drop(self->processor);
        drop(self->enumerator);
        delete self;
    }
    return left;
}
HRESULT STDMETHODCALLTYPE renderer_render(SampleRenderer *self, void *title_context,
                                          IUnknown *sample_or_buffer, UINT, UINT) {
    auto *const context = static_cast<ID3D11DeviceContext *>(unwrap(title_context));
    if (!context || !sample_or_buffer)
        return E_INVALIDARG;
    IMFMediaBuffer *buffer = nullptr;
    if (IMFSample *sample = nullptr; SUCCEEDED(sample_or_buffer->QueryInterface(&sample))) {
        sample->GetBufferByIndex(0, &buffer);
        sample->Release();
    } else {
        sample_or_buffer->QueryInterface(&buffer);
    }
    IMFDXGIBuffer *surface = nullptr;
    ID3D11Texture2D *frame = nullptr, *target = nullptr;
    ID3D11RenderTargetView *bound = nullptr;
    ID3D11Resource *resource = nullptr;
    ID3D11Device *device = nullptr;
    ID3D11VideoDevice *video = nullptr;
    ID3D11VideoContext *video_context = nullptr;
    ID3D11VideoProcessorInputView *input = nullptr;
    ID3D11VideoProcessorOutputView *output = nullptr;
    UINT index = 0;
    auto result = E_FAIL;
    context->OMGetRenderTargets(1, &bound, nullptr);
    if (bound)
        bound->GetResource(&resource);
    if (buffer && SUCCEEDED(buffer->QueryInterface(&surface)) &&
        SUCCEEDED(surface->GetResource(IID_PPV_ARGS(&frame))) &&
        SUCCEEDED(surface->GetSubresourceIndex(&index)) && resource &&
        SUCCEEDED(resource->QueryInterface(&target))) {
        frame->GetDevice(&device);
        D3D11_TEXTURE2D_DESC from, to;
        frame->GetDesc(&from);
        target->GetDesc(&to);
        if (SUCCEEDED(device->QueryInterface(&video)) &&
            SUCCEEDED(context->QueryInterface(&video_context))) {
            if (!self->processor || self->from_width != from.Width ||
                self->from_height != from.Height || self->to_width != to.Width ||
                self->to_height != to.Height) {
                drop(self->processor);
                drop(self->enumerator);
                const D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{
                    D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE,
                    {30, 1},
                    from.Width,
                    from.Height,
                    {30, 1},
                    to.Width,
                    to.Height,
                    D3D11_VIDEO_USAGE_PLAYBACK_NORMAL};
                if (SUCCEEDED(video->CreateVideoProcessorEnumerator(&content, &self->enumerator)))
                    video->CreateVideoProcessor(self->enumerator, 0, &self->processor);
                self->from_width = from.Width, self->from_height = from.Height;
                self->to_width = to.Width, self->to_height = to.Height;
            }
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC in{};
            in.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            in.Texture2D.ArraySlice = index;
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC out{};
            out.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            if (self->processor &&
                SUCCEEDED(
                    video->CreateVideoProcessorInputView(frame, self->enumerator, &in, &input)) &&
                SUCCEEDED(video->CreateVideoProcessorOutputView(target, self->enumerator, &out,
                                                                &output))) {
                D3D11_VIDEO_PROCESSOR_STREAM stream{};
                stream.Enable = TRUE;
                stream.pInputSurface = input;
                result = video_context->VideoProcessorBlt(self->processor, output, 0, 1, &stream);
            }
        }
    }
    if (static std::atomic<bool> told{false}; FAILED(result) && !told.exchange(true)) {
        std::fprintf(stderr, "[Runtime] a video frame was not drawn: 0x%08lx\n",
                     static_cast<unsigned long>(result));
        std::fflush(stderr);
    }
    drop(output), drop(input), drop(video_context), drop(video), drop(device), drop(target);
    drop(resource), drop(bound), drop(frame), drop(surface), drop(buffer);
    return S_OK;
}
void *const renderer_vtable[] = {
    reinterpret_cast<void *>(&renderer_query), reinterpret_cast<void *>(&renderer_add_ref),
    reinterpret_cast<void *>(&renderer_release), reinterpret_cast<void *>(&renderer_render)};
HRESULT WINAPI create_sample_renderer(IUnknown *, void *, void **renderer) {
    if (!renderer)
        return E_POINTER;
    *renderer = new SampleRenderer{renderer_vtable};
    return S_OK;
}

constexpr GUID iid_mf_d3d12_sync_object{
    0x802302b0, 0x82de, 0x45e1, {0xb4, 0x21, 0xf1, 0x9e, 0xe5, 0xbd, 0xaf, 0x23}};
constexpr GUID iid_mf_d3d12_sync_commands{
    0x09d0f835, 0x92ff, 0x4e53, {0x8e, 0xfa, 0x40, 0xfa, 0xa5, 0x51, 0xf2, 0x33}};

struct D3d12SyncObject {
    void *const *sync_vtable;
    void *const *commands_vtable;
    std::atomic<ULONG> references{1};
    std::mutex mutex;
    ID3D12Fence *ready_fence = nullptr;
    ID3D12Fence *release_fence = nullptr;
    UINT64 ready_value = 0;
    UINT64 release_value = 0;
};

D3d12SyncObject *sync_from_commands(void *cmds) {
    return reinterpret_cast<D3d12SyncObject *>(static_cast<void **>(cmds) - 1);
}
ULONG STDMETHODCALLTYPE sync_add_ref(D3d12SyncObject *self) { return ++self->references; }
ULONG STDMETHODCALLTYPE sync_release(D3d12SyncObject *self) {
    const auto left = --self->references;
    if (!left) {
        drop(self->ready_fence);
        drop(self->release_fence);
        delete self;
    }
    return left;
}
HRESULT STDMETHODCALLTYPE sync_query(D3d12SyncObject *self, REFIID iid, void **object) {
    if (!object)
        return E_POINTER;
    if (iid == __uuidof(IUnknown) || iid == iid_mf_d3d12_sync_object) {
        ++self->references;
        *object = &self->sync_vtable;
        return S_OK;
    }
    if (iid == iid_mf_d3d12_sync_commands) {
        ++self->references;
        *object = &self->commands_vtable;
        return S_OK;
    }
    *object = nullptr;
    return E_NOINTERFACE;
}
HRESULT STDMETHODCALLTYPE sync_signal_final_release(D3d12SyncObject *self, HANDLE event) {
    if (!event)
        return E_INVALIDARG;
    const std::lock_guard lock(self->mutex);
    if (!self->release_fence || self->release_value == 0 ||
        self->release_fence->GetCompletedValue() >= self->release_value) {
        SetEvent(event);
        return S_OK;
    }
    return self->release_fence->SetEventOnCompletion(self->release_value, event);
}
HRESULT STDMETHODCALLTYPE sync_reset(D3d12SyncObject *) { return S_OK; }

HRESULT STDMETHODCALLTYPE cmds_query(void *self, REFIID iid, void **object) {
    return sync_query(sync_from_commands(self), iid, object);
}
ULONG STDMETHODCALLTYPE cmds_add_ref(void *self) { return sync_add_ref(sync_from_commands(self)); }
ULONG STDMETHODCALLTYPE cmds_release(void *self) { return sync_release(sync_from_commands(self)); }
HRESULT STDMETHODCALLTYPE cmds_enqueue_ready(void *self, ID3D12CommandQueue *queue) {
    auto *const host = d3d12x::unwrap_command_queue(queue);
    if (!host)
        return E_INVALIDARG;
    auto *const sync = sync_from_commands(self);
    const std::lock_guard lock(sync->mutex);
    return host->Signal(sync->ready_fence, ++sync->ready_value);
}
HRESULT STDMETHODCALLTYPE cmds_enqueue_ready_wait(void *self, ID3D12CommandQueue *queue) {
    auto *const host = d3d12x::unwrap_command_queue(queue);
    if (!host)
        return E_INVALIDARG;
    auto *const sync = sync_from_commands(self);
    const std::lock_guard lock(sync->mutex);
    return sync->ready_value ? host->Wait(sync->ready_fence, sync->ready_value) : S_OK;
}
HRESULT STDMETHODCALLTYPE cmds_signal_event_ready(void *self, HANDLE event) {
    if (!event)
        return E_INVALIDARG;
    auto *const sync = sync_from_commands(self);
    const std::lock_guard lock(sync->mutex);
    if (!sync->ready_value || sync->ready_fence->GetCompletedValue() >= sync->ready_value) {
        SetEvent(event);
        return S_OK;
    }
    return sync->ready_fence->SetEventOnCompletion(sync->ready_value, event);
}
HRESULT STDMETHODCALLTYPE cmds_enqueue_release(void *self, ID3D12CommandQueue *queue) {
    auto *const host = d3d12x::unwrap_command_queue(queue);
    if (!host)
        return E_INVALIDARG;
    auto *const sync = sync_from_commands(self);
    const std::lock_guard lock(sync->mutex);
    return host->Signal(sync->release_fence, ++sync->release_value);
}

void *const d3d12_sync_vtable[] = {
    reinterpret_cast<void *>(&sync_query), reinterpret_cast<void *>(&sync_add_ref),
    reinterpret_cast<void *>(&sync_release), reinterpret_cast<void *>(&sync_signal_final_release),
    reinterpret_cast<void *>(&sync_reset)};
void *const d3d12_commands_vtable[] = {reinterpret_cast<void *>(&cmds_query),
                                       reinterpret_cast<void *>(&cmds_add_ref),
                                       reinterpret_cast<void *>(&cmds_release),
                                       reinterpret_cast<void *>(&cmds_enqueue_ready),
                                       reinterpret_cast<void *>(&cmds_enqueue_ready_wait),
                                       reinterpret_cast<void *>(&cmds_signal_event_ready),
                                       reinterpret_cast<void *>(&cmds_enqueue_release)};

HRESULT WINAPI create_d3d12_sync_object(ID3D12Device *device, REFIID iid, void **out) {
    if (!out)
        return E_POINTER;
    *out = nullptr;
    if (!device)
        return E_INVALIDARG;
    auto *const obj = new D3d12SyncObject{d3d12_sync_vtable, d3d12_commands_vtable};
    const HRESULT hr1 =
        device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&obj->ready_fence));
    const HRESULT hr2 = SUCCEEDED(hr1) ? device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                                             IID_PPV_ARGS(&obj->release_fence))
                                       : hr1;
    if (FAILED(hr2)) {
        sync_release(obj);
        return hr2;
    }
    const HRESULT queried = sync_query(obj, iid, out);
    sync_release(obj);
    return queried;
}
template <class F> void *erase(F *function) { return reinterpret_cast<void *>(function); }
} // namespace

void install_mfplat_durango(Registry &registry) {
    registry.forward("mfplat.dll", "mfplat.dll");
    install_mfplat_decoders(registry);
    registry.add("mfplat.dll", "MFCreateDXGIDeviceManager", erase(create_device_manager));
    registry.add("mfplat.dll", "MFResetDXGIDeviceManagerX", erase(reset_device_manager));
    registry.add("mfplat.dll", "MFCreateDxvaSampleRendererX", erase(create_sample_renderer));
    registry.add("mfplat.dll", "MFCreateD3D12SynchronizationObject",
                 erase(create_d3d12_sync_object));
    for (const auto *name : {"MFCreateDXGISurfaceBufferX", "MFCreateNV12ToRGB32ConverterX",
                             "MFCreateRGB32ToNV12ConverterX"})
        registry.add("mfplat.dll", name, erase(not_implemented));
}

void install_mfplat_scarlett(Registry &registry) {
    registry.forward("mfplat.dll", "mfplat.dll");
    install_mfplat_decoders(registry);
    registry.add("mfplat.dll", "MFResetDXGIDeviceManagerX", erase(succeeded));
    registry.add("mfplat.dll", "MFCreateD3D12SynchronizationObject",
                 erase(create_d3d12_sync_object));
}
} // namespace xv::runtime::modules
