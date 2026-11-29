#include "backends/graphics/d3d11/host.hpp"
#include <cstdio>
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>

namespace xv::graphics::d3d11 {
HRESULT create_device(UINT flags, bool debug, const D3D_FEATURE_LEVEL *levels, UINT level_count,
                      ID3D11Device1 **device, D3D_FEATURE_LEVEL *level,
                      ID3D11DeviceContext **context, bool &debug_layer) {
    *device = nullptr;
    debug_layer = false;
    IDXGIAdapter1 *adapter = nullptr;
    if (IDXGIFactory6 *factory = nullptr;
        SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory) {
        IDXGIAdapter1 *candidate = nullptr;
        for (UINT idx = 0; SUCCEEDED(factory->EnumAdapterByGpuPreference(
                 idx, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&candidate)));
             ++idx, candidate = nullptr) {
            DXGI_ADAPTER_DESC1 desc{};
            candidate->GetDesc1(&desc);
            if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                adapter = candidate;
                break;
            }
            candidate->Release();
        }
        factory->Release();
    }
    const auto driver = adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
    ID3D11Device *host = nullptr;
    auto result = E_FAIL;
    if (debug) {
        result = D3D11CreateDevice(adapter, driver, nullptr, flags | D3D11_CREATE_DEVICE_DEBUG,
                                   levels, level_count, D3D11_SDK_VERSION, &host, level, context);
        debug_layer = SUCCEEDED(result);
        if (!debug_layer)
            std::fprintf(stderr, "[Runtime] no Direct3D debug layer on this host (0x%08lx)\n",
                         static_cast<unsigned long>(result));
    }
    if (FAILED(result))
        result = D3D11CreateDevice(adapter, driver, nullptr, flags, levels, level_count,
                                   D3D11_SDK_VERSION, &host, level, context);
    if (adapter)
        adapter->Release();
    if (SUCCEEDED(result)) {
        result = host->QueryInterface(device);
        host->Release();
    }
    if (FAILED(result))
        debug_layer = false;
    return result;
}

HRESULT create_device_on_12(UINT flags, bool debug, const D3D_FEATURE_LEVEL *levels,
                            UINT level_count, ID3D11Device1 **device, D3D_FEATURE_LEVEL *level,
                            ID3D11DeviceContext **context, bool &debug_layer) {
    *device = nullptr;
    debug_layer = false;
    using Create12 = HRESULT(WINAPI *)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
    using Create11On12 =
        HRESULT(WINAPI *)(IUnknown *, UINT, const D3D_FEATURE_LEVEL *, UINT, IUnknown *const *,
                          UINT, UINT, ID3D11Device **, ID3D11DeviceContext **, D3D_FEATURE_LEVEL *);
    const auto d3d12_lib = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto d3d11_lib = GetModuleHandleW(L"d3d11.dll");
    const auto create12 =
        d3d12_lib ? reinterpret_cast<Create12>(GetProcAddress(d3d12_lib, "D3D12CreateDevice"))
                  : nullptr;
    const auto create11on12 =
        d3d11_lib
            ? reinterpret_cast<Create11On12>(GetProcAddress(d3d11_lib, "D3D11On12CreateDevice"))
            : nullptr;
    if (!create12 || !create11on12)
        return create_device(flags, debug, levels, level_count, device, level, context,
                             debug_layer);

    IDXGIAdapter1 *adapter = nullptr;
    if (IDXGIFactory6 *factory = nullptr;
        SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory) {
        IDXGIAdapter1 *candidate = nullptr;
        for (UINT idx = 0; SUCCEEDED(factory->EnumAdapterByGpuPreference(
                 idx, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&candidate)));
             ++idx, candidate = nullptr) {
            DXGI_ADAPTER_DESC1 desc{};
            candidate->GetDesc1(&desc);
            if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                adapter = candidate;
                break;
            }
            candidate->Release();
        }
        factory->Release();
    }

    ID3D12Device *dev12 = nullptr;
    HRESULT result = create12(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev12));
    if (adapter)
        adapter->Release();
    if (FAILED(result) || !dev12)
        return create_device(flags, debug, levels, level_count, device, level, context,
                             debug_layer);

    D3D12_COMMAND_QUEUE_DESC qdesc{};
    qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue *queue = nullptr;
    result = dev12->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&queue));
    if (FAILED(result) || !queue) {
        dev12->Release();
        return create_device(flags, debug, levels, level_count, device, level, context,
                             debug_layer);
    }

    IUnknown *queues[] = {queue};
    ID3D11Device *host11 = nullptr;
    result = create11on12(dev12, flags, levels, level_count, queues, 1, 0, &host11, context, level);
    queue->Release();
    dev12->Release();
    if (SUCCEEDED(result) && host11) {
        result = host11->QueryInterface(device);
        host11->Release();
        if (SUCCEEDED(result))
            return result;
    }
    return create_device(flags, debug, levels, level_count, device, level, context, debug_layer);
}
} // namespace xv::graphics::d3d11
