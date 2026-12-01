#include "backends/graphics/backend.hpp"
#include "backends/graphics/d3d11/host.hpp"
#include "backends/graphics/dxvk/host.hpp"
#include "backends/surface/surface.hpp"
#include "runtime/common/com_forward.hpp"
#include "runtime/common/runtime.hpp"
#include "runtime/durango/runtime.hpp"
#include "runtime/libs/acphal/acphal.hpp"
#include "runtime/libs/combase/combase_application.hpp"
#include "runtime/libs/d3d11_x/d3d11_x_layout.hpp"
#include "runtime/libs/d3d11_x/d3d11_x_wrap.hpp"
#include "runtime/libs/d3d12_x/d3d12_x.hpp"
#include "runtime/libs/xmem/xmem.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <d3d11_1.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <wrl/implements.h>

// d3d11_x.dll on the host's Direct3D 11. Direct3D objects go to the title wrapped in the
// console layout (wrap.hpp). The DXGI device, adapter and factory are the same as on the
// desktop and are passed through, except for the way to the swap chain: a console swap
// chain is made for a CoreWindow, and ours is not one the host would accept.
namespace xv::runtime::durango {
namespace d3d11x {
HRESULT device_dxgi(IUnknown *host_device, REFIID iid, void **object);
}
namespace {
template <class... Interfaces> bool is_any(REFIID iid) {
    return ((iid == __uuidof(Interfaces)) || ...);
}
HRESULT keep(Forwarder *self, void **object) {
    forwarder_add_ref(self);
    *object = self;
    return S_OK;
}
void *slot(auto *function) { return reinterpret_cast<void *>(function); }
// Titles built with the first development kits (SDK versions 1.x, where later ones are 2.x)
// have one more method in IDXGIObject, before GetPrivateData: every DXGI method after it is
// one slot later than on the desktop. 0 for the others.
std::size_t dxgi_inserted = 0;

// IDXGIFactory2::CreateSwapChainForCoreWindow
// The title's first direct queue: a console Direct3D 12 swap chain is made for the device,
// the host's for the queue that presents
HRESULT make_swap_chain(IDXGIFactory2 *factory, IUnknown *device,
                        const DXGI_SWAP_CHAIN_DESC1 *description, IDXGISwapChain1 **swap_chain) {
    auto *const window = winrt::current_title_window();
    if (!window || !description || !swap_chain)
        return E_INVALIDARG;
    // what a CoreWindow takes and a window handle does not
    auto host = *description;
    // flip swap chains take no typeless formats, which the console's do
    if (host.Format == DXGI_FORMAT_R10G10B10A2_TYPELESS)
        host.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    else if (host.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS)
        host.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    else if (host.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS)
        host.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    else if (host.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS)
        host.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    // nor sRGB ones: the buffers are made without, and a view of them may still be sRGB
    else if (host.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
        host.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    else if (host.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
        host.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    // The console's screen is the size of the buffers; the title window is whatever size it
    // is, and without scaling it shows the corner of the picture that fits in it.
    host.Scaling = DXGI_SCALING_STRETCH;
    if (host.AlphaMode != DXGI_ALPHA_MODE_UNSPECIFIED && host.AlphaMode != DXGI_ALPHA_MODE_IGNORE)
        host.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    if (graphics::effective_backend() == graphics::Backend::d3d12 &&
        host.SwapEffect != DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL &&
        host.SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD && host.SampleDesc.Count <= 1)
        host.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    const bool flip = host.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL ||
                      host.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD;
    if (flip) {
        host.BufferCount = std::max(host.BufferCount, 2u);
        host.SampleDesc = {1, 0};
        host.BufferUsage &= DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_SHADER_INPUT |
                            DXGI_USAGE_SHARED | DXGI_USAGE_BACK_BUFFER;
    }
    host.BufferUsage |= DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_SHADER_INPUT;
    host.Flags &= DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH | DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE |
                  DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                  DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    // the title's object for the device, or one of the DXGI interfaces of it
    auto *presenter = unwrap_forwarder(static_cast<IUnknown *>(d3d11x::unwrap(device)));
    if (presenter)
        presenter = reinterpret_cast<IUnknown *>(modules::d3d12x::unwrap_command_queue(
            reinterpret_cast<ID3D12CommandQueue *>(presenter)));
    if (ID3D12Device *d3d12 = nullptr;
        presenter && SUCCEEDED(presenter->QueryInterface(IID_PPV_ARGS(&d3d12)))) {
        d3d12->Release();
        if (auto *const queue = modules::d3d12x::direct_queue())
            presenter = queue;
    }
    auto result = factory->CreateSwapChainForHwnd(presenter, static_cast<HWND>(window->native()),
                                                  &host, nullptr, nullptr, swap_chain);
    // A console window takes several swap chains (one per resolution and color space, of
    // which the title presents one); a host window takes one. The others get no window.
    if (result == E_ACCESSDENIED && flip) {
        host.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        host.Scaling = DXGI_SCALING_STRETCH;
        result = factory->CreateSwapChainForComposition(presenter, &host, nullptr, swap_chain);
    }
    if (SUCCEEDED(result))
        *swap_chain =
            static_cast<IDXGISwapChain1 *>(d3d11x::wrap(*swap_chain, d3d11x::Kind::swap_chain));
    std::fprintf(
        stderr,
        "[Runtime] swap chain %ux%u format %u buffers %u effect %u scaling %u alpha %u "
        "samples %u usage 0x%x flags 0x%x for the title window: 0x%08lx\n",
        description->Width, description->Height, static_cast<unsigned>(description->Format),
        description->BufferCount, static_cast<unsigned>(description->SwapEffect),
        static_cast<unsigned>(description->Scaling), static_cast<unsigned>(description->AlphaMode),
        description->SampleDesc.Count, static_cast<unsigned>(description->BufferUsage),
        description->Flags, static_cast<unsigned long>(result));
    std::fflush(stderr);
    return result;
}
HRESULT STDMETHODCALLTYPE create_swap_chain(Forwarder *self, IUnknown *device, IUnknown *,
                                            const DXGI_SWAP_CHAIN_DESC1 *description, IDXGIOutput *,
                                            IDXGISwapChain1 **swap_chain) {
    return make_swap_chain(static_cast<IDXGIFactory2 *>(forwarder_host(self)), device, description,
                           swap_chain);
}
// IDXGIFactory::CreateSwapChain (slot 10): converted to DXGI_SWAP_CHAIN_DESC1 on the title window
HRESULT STDMETHODCALLTYPE create_swap_chain_legacy(Forwarder *self, IUnknown *device,
                                                   DXGI_SWAP_CHAIN_DESC *description,
                                                   IDXGISwapChain **swap_chain) {
    if (!description || !swap_chain)
        return E_INVALIDARG;
    DXGI_SWAP_CHAIN_DESC1 desc1{};
    desc1.Width = description->BufferDesc.Width;
    desc1.Height = description->BufferDesc.Height;
    desc1.Format = description->BufferDesc.Format;
    desc1.SampleDesc = description->SampleDesc;
    desc1.BufferUsage = description->BufferUsage;
    desc1.BufferCount = description->BufferCount;
    desc1.Scaling = DXGI_SCALING_STRETCH;
    desc1.SwapEffect = description->SwapEffect;
    desc1.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    desc1.Flags = description->Flags;
    IDXGISwapChain1 *created = nullptr;
    const auto result = make_swap_chain(static_cast<IDXGIFactory2 *>(forwarder_host(self)), device,
                                        &desc1, &created);
    if (SUCCEEDED(result))
        *swap_chain = created;
    return result;
}
// the host's factory up to IDXGIFactory7 where it has it, 32 methods, else IDXGIFactory2
bool latest_factory = false;
HRESULT factory_query(Forwarder *self, REFIID iid, void **object) {
    if (is_any<IUnknown, IDXGIObject, IDXGIFactory, IDXGIFactory1, IDXGIFactory2>(iid) ||
        (latest_factory &&
         is_any<IDXGIFactory3, IDXGIFactory4, IDXGIFactory5, IDXGIFactory6, IDXGIFactory7>(iid)))
        return keep(self, object);
    return forwarder_host(self)->QueryInterface(iid, object);
}
void *factory_forwarder(IDXGIFactory2 *factory) {
    IDXGIFactory7 *latest = nullptr;
    latest_factory = SUCCEEDED(factory->QueryInterface(&latest));
    if (latest_factory)
        factory->Release();
    return make_forwarder(
        latest_factory ? latest : factory, latest_factory ? 32 : 25, &factory_query,
        {{10, slot(&create_swap_chain_legacy)}, {16, slot(&create_swap_chain)}}, dxgi_inserted);
}

// IDXGIObject::GetParent of the adapter
HRESULT STDMETHODCALLTYPE adapter_parent(Forwarder *self, REFIID iid, void **parent) {
    auto *const adapter = static_cast<IDXGIAdapter *>(forwarder_host(self));
    if (!is_any<IDXGIFactory, IDXGIFactory1, IDXGIFactory2, IDXGIFactory3, IDXGIFactory4,
                IDXGIFactory5, IDXGIFactory6, IDXGIFactory7>(iid))
        return adapter->GetParent(iid, parent);
    IDXGIFactory2 *factory = nullptr;
    const auto result =
        adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void **>(&factory));
    if (FAILED(result))
        return result;
    *parent = factory_forwarder(factory);
    return S_OK;
}
// IDXGIOutput::GetGammaControlCapabilities, which the host only answers for an output a
// swap chain owns full screen: a title that asks gives up on the failure. The console's
// display has a ramp of 1025 points from 0 to 1.
HRESULT STDMETHODCALLTYPE gamma_capabilities(Forwarder *,
                                             DXGI_GAMMA_CONTROL_CAPABILITIES *capabilities) {
    if (!capabilities)
        return E_POINTER;
    *capabilities = {};
    capabilities->MaxConvertedValue = 1.0f;
    capabilities->NumGammaControlPoints = 1025;
    for (UINT point = 0; point < 1025; ++point)
        capabilities->ControlPointPositions[point] = static_cast<float>(point) / 1024.0f;
    return S_OK;
}
// SetGammaControl: taken and dropped, the picture keeps the host's ramp
HRESULT STDMETHODCALLTYPE set_gamma(Forwarder *, const DXGI_GAMMA_CONTROL *) { return S_OK; }
HRESULT output_query(Forwarder *self, REFIID iid, void **object) {
    if (is_any<IUnknown, IDXGIObject, IDXGIOutput>(iid))
        return keep(self, object);
    return forwarder_host(self)->QueryInterface(iid, object);
}
// IDXGIAdapter::EnumOutputs
HRESULT STDMETHODCALLTYPE adapter_outputs(Forwarder *self, UINT index, IDXGIOutput **output) {
    IDXGIOutput *host = nullptr;
    const auto result =
        static_cast<IDXGIAdapter *>(forwarder_host(self))->EnumOutputs(index, &host);
    if (FAILED(result))
        return result;
    *output = reinterpret_cast<IDXGIOutput *>(
        make_forwarder(host, 19, &output_query,
                       {{13, slot(&gamma_capabilities)}, {14, slot(&set_gamma)}}, dxgi_inserted));
    return S_OK;
}
bool latest_adapter = false;
HRESULT adapter_query(Forwarder *self, REFIID iid, void **object) {
    if (is_any<IUnknown, IDXGIObject, IDXGIAdapter, IDXGIAdapter1, IDXGIAdapter2>(iid) ||
        (latest_adapter && is_any<IDXGIAdapter3, IDXGIAdapter4>(iid)))
        return keep(self, object);
    return forwarder_host(self)->QueryInterface(iid, object);
}

// The host's adapter, with GetParent leading to our factory; takes over `host`
HRESULT wrap_adapter(IDXGIAdapter *host, IDXGIAdapter **adapter) {
    HRESULT result = S_OK;
    // up to IDXGIAdapter4 where the host has it, 19 methods, else IDXGIAdapter2
    IDXGIAdapter4 *fourth = nullptr;
    latest_adapter = SUCCEEDED(host->QueryInterface(&fourth));
    IDXGIAdapter2 *latest = nullptr;
    if (latest_adapter)
        latest = fourth;
    else
        result = host->QueryInterface(&latest);
    host->Release();
    if (FAILED(result))
        return result;
    *adapter = reinterpret_cast<IDXGIAdapter *>(
        make_forwarder(latest, latest_adapter ? 19 : 12, &adapter_query,
                       {{6, slot(&adapter_parent)}, {7, slot(&adapter_outputs)}}, dxgi_inserted));
    return S_OK;
}
// IDXGIDevice::GetAdapter
HRESULT STDMETHODCALLTYPE device_adapter(Forwarder *self, IDXGIAdapter **adapter) {
    IDXGIAdapter *host = nullptr;
    const auto result = static_cast<IDXGIDevice *>(forwarder_host(self))->GetAdapter(&host);
    return FAILED(result) ? result : wrap_adapter(host, adapter);
}
// IDXGIObject::GetParent of the DXGI device, the other way to its adapter
HRESULT STDMETHODCALLTYPE device_parent(Forwarder *self, REFIID iid, void **parent) {
    if (!is_any<IDXGIAdapter, IDXGIAdapter1, IDXGIAdapter2, IDXGIAdapter3, IDXGIAdapter4>(iid))
        return static_cast<IDXGIDevice *>(forwarder_host(self))->GetParent(iid, parent);
    return device_adapter(self, reinterpret_cast<IDXGIAdapter **>(parent));
}
HRESULT dxgi_device_query(Forwarder *self, REFIID iid, void **object) {
    if (is_any<IUnknown, IDXGIObject, IDXGIDevice, IDXGIDevice1>(iid))
        return keep(self, object);
    return forwarder_host(self)->QueryInterface(iid, object);
}

HRESULT WINAPI create_device(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT flags,
                             const D3D_FEATURE_LEVEL *levels, UINT level_count, UINT sdk,
                             ID3D11Device **device, D3D_FEATURE_LEVEL *level,
                             ID3D11DeviceContext **context) {
    if (device)
        *device = nullptr;
    if (context)
        *context = nullptr;
    // the launch kit still passes the desktop's SDK version (7), and its DXGI is the desktop's
    dxgi_inserted = sdk >= 0x10000 && sdk < 0x20000 ? 5 : 0;
    d3d11x::first_development_kits(sdk < 0x20000, sdk < 0x10000,
                                   sdk < 0x10005   ? 2
                                   : sdk < 0x1000b ? 1
                                                   : 0);
    modules::early_audio_processor(sdk < 0x20000);
    const auto backend = graphics::effective_backend();
    if (!graphics::backend_renders_titles(backend)) {
        std::fprintf(stderr,
                     "[Runtime] the vulkan backend needs vulkan/d3d11.dll and vulkan/dxgi.dll next "
                     "to xvboot.exe\n");
        std::fflush(stderr);
        return DXGI_ERROR_UNSUPPORTED;
    }
    // Console-only flag bits and single-threaded mode are dropped; multithread protection is
    // turned on so background streaming threads and placement uploads share the device safely.
    const bool vulkan = backend == graphics::Backend::vulkan;
    const bool d3d12 = backend == graphics::Backend::d3d12;
    const UINT host_flags = (flags & (D3D11_CREATE_DEVICE_BGRA_SUPPORT |
                                      D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS |
                                      (d3d12 ? 0u : D3D11_CREATE_DEVICE_VIDEO_SUPPORT))) |
                            D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    ID3D11Device1 *latest = nullptr;
    bool debug_layer = false;
    const bool want_debug = std::getenv("XV_D3D_DEBUG") != nullptr;
    const auto result =
        vulkan  ? graphics::dxvk::create_device(host_flags, levels, level_count, &latest, level,
                                                context)
        : d3d12 ? graphics::d3d11::create_device_on_12(host_flags, want_debug, levels, level_count,
                                                       &latest, level, context, debug_layer)
                : graphics::d3d11::create_device(host_flags, want_debug, levels, level_count,
                                                 &latest, level, context, debug_layer);
    if (SUCCEEDED(result) && latest) {
        if (ID3D10Multithread *mt = nullptr; SUCCEEDED(latest->QueryInterface(&mt))) {
            mt->SetMultithreadProtected(TRUE);
            mt->Release();
        }
    }
    if (debug_layer)
        d3d11x::watch_debug_messages(latest);
    std::fprintf(stderr, "[Runtime] Direct3D 11 device on %s (flags 0x%x, sdk 0x%x): 0x%08lx\n",
                 vulkan ? "Vulkan" : (d3d12 ? "Direct3D 12" : "the host"), flags, sdk,
                 static_cast<unsigned long>(result));
    std::fflush(stderr);
    if (FAILED(result)) {
        if (context && *context) {
            (*context)->Release();
            *context = nullptr;
        }
        return result;
    }
    graphics::drawing_with(graphics::backend_label(backend));
    if (context && *context)
        *context =
            static_cast<ID3D11DeviceContext *>(d3d11x::wrap(*context, d3d11x::Kind::context));
    if (device)
        *device = static_cast<ID3D11Device *>(d3d11x::wrap(latest, d3d11x::Kind::device));
    else
        latest->Release();
    return S_OK;
}

// The parameters are the
// console's ring and tessellation buffer sizes, which mean nothing to the host.
// They start with the SDK version of the kit the title was built with.
HRESULT WINAPI create_device_x(const UINT *parameters, ID3D11Device **device,
                               ID3D11DeviceContext **context) {
    return create_device(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                         parameters ? parameters[0] : D3D11_SDK_VERSION, device, nullptr, context);
}
// D3D11XCreateDeviceXAndSwapChain1: the device, and a swap chain for the title's window
// from the factory of the device's adapter
HRESULT WINAPI create_device_and_swap_chain(const UINT *parameters,
                                            const DXGI_SWAP_CHAIN_DESC1 *description,
                                            IDXGISwapChain1 **swap_chain, ID3D11Device **device,
                                            ID3D11DeviceContext **context) {
    if (swap_chain)
        *swap_chain = nullptr;
    ID3D11Device *made = nullptr;
    auto result = create_device_x(parameters, &made, context);
    if (FAILED(result))
        return result;
    if (description && swap_chain) {
        auto *const host = static_cast<IUnknown *>(d3d11x::unwrap(made));
        IDXGIDevice *dxgi = nullptr;
        IDXGIAdapter *adapter = nullptr;
        IDXGIFactory2 *factory = nullptr;
        result = host->QueryInterface(&dxgi);
        if (SUCCEEDED(result))
            result = dxgi->GetAdapter(&adapter);
        if (SUCCEEDED(result))
            result = adapter->GetParent(IID_PPV_ARGS(&factory));
        if (SUCCEEDED(result))
            result = make_swap_chain(factory, made, description, swap_chain);
        for (IUnknown *const object :
             {static_cast<IUnknown *>(factory), static_cast<IUnknown *>(adapter),
              static_cast<IUnknown *>(dxgi)})
            if (object)
                object->Release();
    }
    if (device && SUCCEEDED(result))
        *device = made;
    else
        made->Release();
    return result;
}
HRESULT WINAPI present_array(UINT interval, UINT, UINT, UINT count, void **swap_chains,
                             const void *) {
    auto result = S_OK;
    for (UINT i = 0; swap_chains && i < count; ++i)
        if (const auto presented = d3d11x::present_swap_chain(swap_chains[i], interval);
            FAILED(presented))
            result = presented;
    return result;
}
// DXGIX_FRAME_STATISTICS, 0x70 bytes: nothing measured
HRESULT WINAPI frame_statistics(UINT count, void *statistics) {
    if (statistics)
        std::memset(statistics, 0, std::size_t{count} * 0x70);
    return S_OK;
}
// ESRAM is ordinary memory here, 64 KiB pages committed where the title reserved them
HRESULT WINAPI map_esram(UINT, void *address, UINT pages, const UINT *) {
    return modules::commit_title_memory(address, std::size_t{pages} << 16) ? S_OK : E_OUTOFMEMORY;
}
HRESULT WINAPI ignored() { return S_OK; }

// Events a title asks to have set by the display. Each is a copy of the title's handle, so
// that one the title closes does no harm.
std::mutex notification_mutex;
bool keep_event(HANDLE &kept, HANDLE event) {
    HANDLE copy = nullptr;
    if (event && !DuplicateHandle(GetCurrentProcess(), event, GetCurrentProcess(), &copy, 0, FALSE,
                                  DUPLICATE_SAME_ACCESS))
        return false;
    const std::lock_guard lock(notification_mutex);
    if (kept)
        CloseHandle(kept);
    kept = copy;
    return true;
}
// DXGIXSetVLineNotification(counter, line, event): the event is set each time the display's
// scan gets to that line, which is once per refresh; no event stops the counter. A title
// that paces its main loop on it waits for good if nothing sets it. The refresh here is the
// console's 60 a second, whatever the host's display does, and every line is the first.
HANDLE vline_events[2] = {};
HRESULT WINAPI set_vline_notification(UINT counter, UINT, HANDLE event) {
    if (counter >= std::size(vline_events))
        return E_INVALIDARG;
    if (!keep_event(vline_events[counter], event))
        return E_HANDLE;
    static const bool started = [] {
        std::thread([] {
            // a timer of the host's finer than its 15 ms tick, where it has one
            auto *const timer = CreateWaitableTimerExW(nullptr, nullptr, 0x2, TIMER_ALL_ACCESS);
            LARGE_INTEGER frequency, now;
            QueryPerformanceFrequency(&frequency);
            QueryPerformanceCounter(&now);
            const auto refresh = frequency.QuadPart / 60;
            auto next = now.QuadPart;
            for (;;) {
                next += refresh;
                QueryPerformanceCounter(&now);
                if (now.QuadPart > next + 4 * refresh)
                    next = now.QuadPart; // far behind: no burst to catch up
                const auto left = (next - now.QuadPart) * 10'000'000 / frequency.QuadPart;
                LARGE_INTEGER due;
                due.QuadPart = -left;
                if (left > 0 && timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
                    WaitForSingleObject(timer, INFINITE);
                else if (left > 0)
                    Sleep(static_cast<DWORD>(left / 10'000));
                const std::lock_guard lock(notification_mutex);
                for (auto *const event : vline_events)
                    if (event)
                        SetEvent(event);
            }
        }).detach();
        return true;
    }();
    static_cast<void>(started);
    return S_OK;
}
// DXGIXSetFrameNotification(kind, event): set when a frame is queued, completed or flipped.
// A frame is all three here by the time Present returns.
HANDLE frame_events[3] = {};
HRESULT WINAPI set_frame_notification(UINT kind, HANDLE event) {
    if (kind >= std::size(frame_events))
        return E_INVALIDARG;
    return keep_event(frame_events[kind], event) ? S_OK : E_HANDLE;
}
HRESULT WINAPI unmap_esram() { return S_OK; }
HRESULT WINAPI upload_custom_microcode() { return S_OK; }
HRESULT WINAPI d3d10_create_blob(SIZE_T size, void **blob) {
    using Create = HRESULT(WINAPI *)(SIZE_T, void **);
    static const auto create =
        reinterpret_cast<Create>(detail::host_export("d3dcompiler_47.dll", "D3DCreateBlob"));
    if (!blob)
        return E_INVALIDARG;
    *blob = nullptr;
    return create ? create(size, blob) : E_NOTIMPL;
}
HRESULT WINAPI create_device_and_swap_chain_11(
    IDXGIAdapter *adapter, D3D_DRIVER_TYPE driver_type, HMODULE software, UINT flags,
    const D3D_FEATURE_LEVEL *levels, UINT level_count, UINT sdk_version,
    const DXGI_SWAP_CHAIN_DESC *sc_desc, IDXGISwapChain **swap_chain, ID3D11Device **device,
    D3D_FEATURE_LEVEL *level_out, ID3D11DeviceContext **context) {
    if (swap_chain)
        *swap_chain = nullptr;
    ID3D11Device *made_dev = nullptr;
    const auto hr = create_device(adapter, driver_type, software, flags, levels, level_count,
                                  sdk_version, &made_dev, level_out, context);
    if (FAILED(hr))
        return hr;
    if (sc_desc && swap_chain && made_dev) {
        DXGI_SWAP_CHAIN_DESC1 desc1{};
        desc1.Width = sc_desc->BufferDesc.Width;
        desc1.Height = sc_desc->BufferDesc.Height;
        desc1.Format = sc_desc->BufferDesc.Format;
        desc1.SampleDesc = sc_desc->SampleDesc;
        desc1.BufferUsage = sc_desc->BufferUsage;
        desc1.BufferCount = std::max(sc_desc->BufferCount, 2u);
        desc1.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        IDXGIDevice *dxgi_dev = nullptr;
        IDXGIAdapter *dxgi_adapter = nullptr;
        IDXGIFactory2 *factory = nullptr;
        IDXGISwapChain1 *sc1 = nullptr;
        if (SUCCEEDED(made_dev->QueryInterface(&dxgi_dev)) &&
            SUCCEEDED(dxgi_dev->GetAdapter(&dxgi_adapter)) &&
            SUCCEEDED(dxgi_adapter->GetParent(IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->CreateSwapChainForHwnd(made_dev, sc_desc->OutputWindow, &desc1,
                                                      nullptr, nullptr, &sc1))) {
            *swap_chain = sc1;
        }
        if (factory)
            factory->Release();
        if (dxgi_adapter)
            dxgi_adapter->Release();
        if (dxgi_dev)
            dxgi_dev->Release();
    }
    if (device)
        *device = made_dev;
    else if (made_dev)
        made_dev->Release();
    return hr;
}

} // namespace

void d3d11x::signal_frame_notifications() {
    const std::lock_guard lock(notification_mutex);
    for (auto *const event : frame_events)
        if (event)
            SetEvent(event);
}

// IDXGIDevice of our device: the host's, with GetAdapter leading to our factory
HRESULT d3d11x::device_dxgi(IUnknown *host_device, REFIID, void **object) {
    IDXGIDevice1 *host = nullptr;
    const auto result = host_device->QueryInterface(&host);
    if (FAILED(result))
        return result;
    *object =
        make_forwarder(host, 14, &dxgi_device_query,
                       {{6, slot(&device_parent)}, {7, slot(&device_adapter)}}, dxgi_inserted);
    return S_OK;
}

void install_d3d11x(Registry &registry) {
    const std::pair<const char *, void *> functions[] = {
        {"D3D11CreateDevice", reinterpret_cast<void *>(&create_device)},
        {"D3D11CreateDeviceAndSwapChain",
         reinterpret_cast<void *>(&create_device_and_swap_chain_11)},
        {"D3D11XCreateDeviceX", reinterpret_cast<void *>(&create_device_x)},
        {"D3D11XCreateDeviceXAndSwapChain1",
         reinterpret_cast<void *>(&create_device_and_swap_chain)},
        {"D3D10CreateBlob", reinterpret_cast<void *>(&d3d10_create_blob)},
        {"DXGIXPresentArray", reinterpret_cast<void *>(&present_array)},
        {"DXGIXGetFrameStatistics", reinterpret_cast<void *>(&frame_statistics)},
        {"D3DMapEsramMemory", reinterpret_cast<void *>(&map_esram)},
        {"D3DUnmapEsramMemory", reinterpret_cast<void *>(&unmap_esram)},
        {"D3DConfigureVirtualMemory", reinterpret_cast<void *>(&ignored)},
        {"D3DFlushEntireCpuCache", reinterpret_cast<void *>(&ignored)},
        {"D3DUploadCustomMicrocode", reinterpret_cast<void *>(&upload_custom_microcode)},
        {"DXGIXSetVLineNotification", reinterpret_cast<void *>(&set_vline_notification)},
        {"DXGIXSetFrameNotification", reinterpret_cast<void *>(&set_frame_notification)}};
    for (const auto &[name, function] : functions)
        registry.add("d3d11_x.dll", name, function);
    // interface IDs the DLL exports as data, for titles built without their own copies
    const auto iid = []<class Interface>(const Interface *) {
        static const GUID value = __uuidof(Interface);
        return const_cast<GUID *>(&value);
    };
    static constexpr GUID dxgi_debug_all{
        0xe48ae283, 0xda80, 0x490b, {0x87, 0xe6, 0x43, 0xe9, 0xa9, 0xcf, 0xda, 0x08}};
    static constexpr GUID dxgi_debug_app{
        0x06cd6e01, 0x4219, 0x4ebd, {0x87, 0x09, 0x27, 0xed, 0x23, 0x36, 0x0c, 0x62}};
    static constexpr GUID dxgi_debug_d3d11{
        0x4b99317b, 0xac39, 0x4aa6, {0xbb, 0x0b, 0xba, 0xa0, 0x47, 0x84, 0x79, 0x8f}};
    static constexpr GUID dxgi_debug_dx{
        0x35cdd7fc, 0x13b2, 0x421d, {0xa5, 0xd7, 0x7e, 0x44, 0x51, 0x28, 0x7d, 0x64}};
    static constexpr GUID dxgi_debug_dxgi{
        0x25cddaa4, 0xb1c6, 0x47e1, {0xac, 0x3e, 0x98, 0x87, 0x5b, 0x5a, 0x2e, 0x2a}};
    static constexpr GUID iid_d2d_private_info{
        0xb79cc8da, 0x337f, 0x400f, {0xb0, 0x9d, 0xb2, 0xed, 0xf8, 0xa8, 0x4e, 0x47}};
    static constexpr GUID iid_counter_sample_x{
        0x806ceee4, 0x280b, 0x43d9, {0x90, 0x08, 0xb4, 0xfd, 0xf7, 0xfe, 0xbe, 0xe2}};
    static constexpr GUID iid_counter_set_x{
        0xf9f6a732, 0xc5f8, 0x4a57, {0xba, 0x36, 0xea, 0xe7, 0xc2, 0x7b, 0xa7, 0x4a}};
    static constexpr GUID iid_device_2{
        0x9d06dffa, 0xd1e5, 0x4d07, {0x83, 0xa8, 0x1b, 0xb1, 0x23, 0xf2, 0xf8, 0x41}};
    static constexpr GUID iid_device_context_2{
        0x420d5b32, 0xb90c, 0x4da4, {0xbe, 0xf0, 0x35, 0x9f, 0x6a, 0x24, 0xa8, 0x3a}};
    static constexpr GUID iid_device_context_x{
        0x48800095, 0x7134, 0x4be7, {0x91, 0x86, 0xb8, 0x6b, 0xec, 0xb2, 0x64, 0x77}};
    static constexpr GUID iid_device_x{
        0x177700f9, 0x876a, 0x4436, {0xb3, 0x68, 0x36, 0xa6, 0x04, 0xf8, 0x2c, 0xef}};
    static constexpr GUID iid_dma_engine_context_x{
        0xa6332ddb, 0x8e02, 0x427d, {0xb0, 0xb7, 0x34, 0xa1, 0xe6, 0x1a, 0x64, 0x88}};
    static constexpr GUID iid_compute_context_x{
        0x17c3009b, 0xd76d, 0x45a2, {0xad, 0xb3, 0x15, 0xd8, 0x3e, 0x79, 0xa0, 0x31}};
    static constexpr GUID iid_pix_playback_context_x{
        0xc9225b7a, 0x4d50, 0x4ee0, {0x8e, 0x02, 0x28, 0x4d, 0x18, 0xf8, 0x39, 0x5d}};
    static constexpr GUID iid_performance_context_x{
        0x9458fe06, 0xc78d, 0x47f7, {0x96, 0xa0, 0xec, 0x7b, 0x72, 0x7b, 0xe1, 0xe9}};
    static constexpr GUID iid_performance_device_x{
        0x88671610, 0x712e, 0x4f1e, {0x84, 0xab, 0x01, 0xb5, 0x94, 0x8b, 0xd3, 0x73}};
    static constexpr GUID iid_scratch{
        0x758ae3bb, 0xebec, 0x4c81, {0x82, 0x7c, 0xeb, 0x9b, 0x7a, 0xcd, 0x57, 0x4a}};
    static constexpr GUID iid_user_defined_annotation_x{
        0xb2daad8b, 0x03d4, 0x4dbf, {0x95, 0xeb, 0x32, 0xab, 0x4b, 0x63, 0xd0, 0xab}};
    static constexpr GUID iid_dxgi_info_queue{
        0xd67441c7, 0x672a, 0x476f, {0x9e, 0x82, 0xcd, 0x55, 0xb4, 0x49, 0x49, 0xce}};
    static constexpr GUID iid_dxgi_info_queue_1{
        0x2852dd88, 0xb484, 0x4c0c, {0xb6, 0xb1, 0x67, 0x16, 0x85, 0x00, 0xe6, 0x00}};
    static constexpr GUID iid_graphics_unknown{
        0xaceeea63, 0xe0a9, 0x4a1c, {0xbb, 0xec, 0x71, 0xb2, 0xf4, 0x85, 0xf7, 0x58}};
    static constexpr GUID iid_private_data{
        0x34dc21a0, 0x5dfc, 0x4c03, {0xb6, 0xa9, 0x8f, 0x75, 0x30, 0x5b, 0x85, 0xe6}};
#define XV_IID(Interface) {"IID_" #Interface, iid(static_cast<const Interface *>(nullptr))}
    const std::pair<const char *, void *> ids[] = {
        {"DXGI_DEBUG_ALL", const_cast<GUID *>(&dxgi_debug_all)},
        {"DXGI_DEBUG_APP", const_cast<GUID *>(&dxgi_debug_app)},
        {"DXGI_DEBUG_D3D11", const_cast<GUID *>(&dxgi_debug_d3d11)},
        {"DXGI_DEBUG_DX", const_cast<GUID *>(&dxgi_debug_dx)},
        {"DXGI_DEBUG_DXGI", const_cast<GUID *>(&dxgi_debug_dxgi)},
        {"IID_ID2DPrivateInfo", const_cast<GUID *>(&iid_d2d_private_info)},
        {"IID_ID3D11CounterSampleX", const_cast<GUID *>(&iid_counter_sample_x)},
        {"IID_ID3D11CounterSetX", const_cast<GUID *>(&iid_counter_set_x)},
        {"IID_ID3D11Device2", const_cast<GUID *>(&iid_device_2)},
        {"IID_ID3D11DeviceContext2", const_cast<GUID *>(&iid_device_context_2)},
        {"IID_ID3D11DeviceContextX", const_cast<GUID *>(&iid_device_context_x)},
        {"IID_ID3D11DeviceX", const_cast<GUID *>(&iid_device_x)},
        {"IID_ID3D11DmaEngineContextX", const_cast<GUID *>(&iid_dma_engine_context_x)},
        {"IID_ID3D11ComputeContextX", const_cast<GUID *>(&iid_compute_context_x)},
        {"IID_ID3D11PIXPlaybackContextX", const_cast<GUID *>(&iid_pix_playback_context_x)},
        {"IID_ID3D11PerformanceContextX", const_cast<GUID *>(&iid_performance_context_x)},
        {"IID_ID3D11PerformanceDeviceX", const_cast<GUID *>(&iid_performance_device_x)},
        {"IID_ID3D11Scratch", const_cast<GUID *>(&iid_scratch)},
        {"IID_ID3D11UserDefinedAnnotationX", const_cast<GUID *>(&iid_user_defined_annotation_x)},
        {"IID_IDXGIInfoQueue", const_cast<GUID *>(&iid_dxgi_info_queue)},
        {"IID_IDXGIInfoQueue1", const_cast<GUID *>(&iid_dxgi_info_queue_1)},
        {"IID_IGraphicsUnknown", const_cast<GUID *>(&iid_graphics_unknown)},
        {"IID_IPrivateData", const_cast<GUID *>(&iid_private_data)},
        XV_IID(ID3D10Blob),
        XV_IID(IDXGIObject),
        XV_IID(IDXGIDeviceSubObject),
        XV_IID(IDXGIResource),
        XV_IID(IDXGISurface),
        XV_IID(IDXGISurface1),
        XV_IID(IDXGIAdapter),
        XV_IID(IDXGIAdapter1),
        XV_IID(IDXGIAdapter2),
        XV_IID(IDXGIOutput),
        XV_IID(IDXGISwapChain),
        XV_IID(IDXGISwapChain1),
        XV_IID(IDXGIFactory),
        XV_IID(IDXGIFactory1),
        XV_IID(IDXGIFactory2),
        XV_IID(IDXGIDevice),
        XV_IID(IDXGIDevice1),
        XV_IID(IDXGIDevice2),
        XV_IID(ID3D11Device),
        XV_IID(ID3D11Device1),
        XV_IID(ID3D11DeviceContext),
        XV_IID(ID3D11DeviceContext1),
        XV_IID(ID3DDeviceContextState),
        XV_IID(ID3D11DeviceChild),
        XV_IID(ID3D11Resource),
        XV_IID(ID3D11Buffer),
        XV_IID(ID3D11Texture1D),
        XV_IID(ID3D11Texture2D),
        XV_IID(ID3D11Texture3D),
        XV_IID(ID3D11View),
        XV_IID(ID3D11ShaderResourceView),
        XV_IID(ID3D11RenderTargetView),
        XV_IID(ID3D11DepthStencilView),
        XV_IID(ID3D11UnorderedAccessView),
        XV_IID(ID3D11VertexShader),
        XV_IID(ID3D11PixelShader),
        XV_IID(ID3D11GeometryShader),
        XV_IID(ID3D11HullShader),
        XV_IID(ID3D11DomainShader),
        XV_IID(ID3D11ComputeShader),
        XV_IID(ID3D11InputLayout),
        XV_IID(ID3D11SamplerState),
        XV_IID(ID3D11BlendState),
        XV_IID(ID3D11BlendState1),
        XV_IID(ID3D11DepthStencilState),
        XV_IID(ID3D11RasterizerState),
        XV_IID(ID3D11RasterizerState1),
        XV_IID(ID3D11Query),
        XV_IID(ID3D11Predicate),
        XV_IID(ID3D11Counter),
        XV_IID(ID3D11CommandList),
        XV_IID(ID3D11ClassLinkage),
        XV_IID(ID3D11ClassInstance),
        XV_IID(ID3D11Asynchronous),
        XV_IID(ID3D11AuthenticatedChannel),
        XV_IID(ID3D11CryptoSession),
        XV_IID(ID3D11VideoContext),
        XV_IID(ID3D11VideoDecoder),
        XV_IID(ID3D11VideoDecoderOutputView),
        XV_IID(ID3D11VideoProcessor),
        XV_IID(ID3D11VideoProcessorEnumerator),
        XV_IID(ID3D11VideoProcessorInputView),
        XV_IID(ID3D11VideoProcessorOutputView),
        XV_IID(ID3D11VideoDevice),
        XV_IID(ID3D11Debug),
        XV_IID(ID3D11InfoQueue)};
#undef XV_IID
    for (const auto &[name, value] : ids)
        registry.add("d3d11_x.dll", name, value);
    // d3d12_x.dll: the device is the shared Direct3D 12 layer's, the swap chains are ours
    modules::d3d12x::set_adapter_wrapper(&wrap_adapter);
    modules::d3d12x::install(registry, "d3d12_x.dll", Target::durango);
    for (const auto &[name, function] : functions)
        if (std::string_view(name).starts_with("DXGIX") ||
            std::string_view(name) == "D3DMapEsramMemory")
            registry.add("d3d12_x.dll", name, function);
}
} // namespace xv::runtime::durango
