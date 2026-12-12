#pragma once
#include "backends/graphics/backend.hpp"
#include "host/files.hpp"
#include "runtime/common/runtime.hpp"
#include "runtime/libs/d3d12_x/d3d12_x.hpp"
#include "runtime/libs/d3d12_x/d3d12_x_internal.hpp"
#include "runtime/libs/xg_x/xg_x.hpp"
#include "runtime/libs/xmem/xmem.hpp"
#include "runtime/libs/xmem/xmem_placement.hpp"
#include "shader/console_shader.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <intrin.h>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/implements.h>

namespace xv::runtime::modules::d3d12x::impl {
extern Target console;
extern AdapterWrapper adapter_wrapper;
template <class... Interfaces> bool is_any(REFIID iid) {
    return ((iid == __uuidof(Interfaces)) || ...);
}
extern std::atomic<ID3D12CommandQueue *> first_direct_queue;
extern std::atomic<bool> active_d3d12_vulkan;
struct VulkanD3D12Modules {
    HMODULE dxgi = nullptr;
    HMODULE d3d12 = nullptr;
};
const VulkanD3D12Modules &vulkan_d3d12_modules();
bool prefer_vulkan_d3d12();
template <class Function> Function host_d3d12_from(const char *name, bool use_vulkan) {
    if (use_vulkan) {
        if (const auto vk_lib = vulkan_d3d12_modules().d3d12) {
            if (auto *const fn = GetProcAddress(vk_lib, name))
                return reinterpret_cast<Function>(fn);
        }
    }
    static const auto library = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return library ? reinterpret_cast<Function>(GetProcAddress(library, name)) : nullptr;
}
template <class Function> Function host_d3d12(const char *name) {
    return host_d3d12_from<Function>(name, prefer_vulkan_d3d12());
}
HRESULT create_dxgi_factory_for(bool use_vulkan, UINT flags, REFIID iid, void **factory);
HRESULT WINAPI serialize_root_signature(const void *desc, UINT version, void **blob, void **errors);
HRESULT WINAPI serialize_versioned_root_signature(const void *desc, void **blob, void **errors);
HRESULT WINAPI root_signature_deserializer(const void *blob, SIZE_T size, REFIID iid,
                                           void **reader);
HRESULT WINAPI versioned_root_signature_deserializer(const void *blob, SIZE_T size, REFIID iid,
                                                     void **reader);
HRESULT WINAPI create_device_12(void *adapter, UINT level, REFIID iid, void **device);
struct ConsoleMode {
    UINT width, height;
    DXGI_RATIONAL refresh;
    DXGI_FORMAT format;
    DXGI_MODE_SCANLINE_ORDER scanline;
    DXGI_MODE_SCALING scaling;
    UINT flags;
};
class ConsoleOutput final : public IDXGIOutput {
  public:
    explicit ConsoleOutput(IDXGIOutput *host) : host_(host) {}
    ~ConsoleOutput() { host_->Release(); }
    STDMETHODIMP QueryInterface(REFIID iid, void **object) override {
        if (!object)
            return E_POINTER;
        if (!is_any<IUnknown, IDXGIObject, IDXGIOutput>(iid)) {
            *object = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        *object = this;
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++references_; }
    STDMETHODIMP_(ULONG) Release() override {
        const auto left = --references_;
        if (!left)
            delete this;
        return left;
    }
    STDMETHODIMP SetPrivateData(REFGUID id, UINT size, const void *data) override {
        return host_->SetPrivateData(id, size, data);
    }
    STDMETHODIMP SetPrivateDataInterface(REFGUID id, const IUnknown *object) override {
        return host_->SetPrivateDataInterface(id, object);
    }
    STDMETHODIMP GetPrivateData(REFGUID id, UINT *size, void *data) override {
        return host_->GetPrivateData(id, size, data);
    }
    STDMETHODIMP GetParent(REFIID iid, void **parent) override {
        return host_->GetParent(iid, parent);
    }
    STDMETHODIMP GetDesc(DXGI_OUTPUT_DESC *desc) override { return host_->GetDesc(desc); }
    STDMETHODIMP GetDisplayModeList(DXGI_FORMAT format, UINT flags, UINT *count,
                                    DXGI_MODE_DESC *modes) override {
        return host_->GetDisplayModeList(format, flags, count, modes);
    }
    STDMETHODIMP FindClosestMatchingMode(const DXGI_MODE_DESC *wanted, DXGI_MODE_DESC *closest,
                                         IUnknown *device) override {
        return host_->FindClosestMatchingMode(wanted, closest, device);
    }
    STDMETHODIMP WaitForVBlank() override { return host_->WaitForVBlank(); }
    STDMETHODIMP TakeOwnership(IUnknown *, BOOL) override { return S_OK; }
    STDMETHODIMP_(void) ReleaseOwnership() override {}
    STDMETHODIMP GetGammaControlCapabilities(DXGI_GAMMA_CONTROL_CAPABILITIES *caps) override {
        return host_->GetGammaControlCapabilities(caps);
    }
    STDMETHODIMP SetGammaControl(const DXGI_GAMMA_CONTROL *) override { return S_OK; }
    STDMETHODIMP GetGammaControl(DXGI_GAMMA_CONTROL *control) override {
        return host_->GetGammaControl(control);
    }
    STDMETHODIMP SetDisplaySurface(IDXGISurface *) override { return S_OK; }
    STDMETHODIMP GetDisplaySurfaceData(IDXGISurface *) override { return E_NOTIMPL; }
    STDMETHODIMP GetFrameStatistics(DXGI_FRAME_STATISTICS *statistics) override {
        return host_->GetFrameStatistics(statistics);
    }
    virtual HRESULT STDMETHODCALLTYPE GetRefreshRate(DXGI_RATIONAL *rate) {
        if (!rate)
            return E_POINTER;
        *rate = {60, 1};
        return S_OK;
    }
    virtual HRESULT STDMETHODCALLTYPE GetAspectRatio(DXGI_RATIONAL *ratio) {
        if (!ratio)
            return E_POINTER;
        *ratio = {16, 9};
        return S_OK;
    }
    // GetDisplayModeListX: the modes a television gives the console, at 60 Hz
    virtual HRESULT STDMETHODCALLTYPE GetDisplayModeListX(DXGI_FORMAT format, UINT, UINT *count,
                                                          ConsoleMode *modes) {
        if (!count)
            return E_POINTER;
        static constexpr UINT sizes[][2] = {{1920, 1080}, {2560, 1440}, {3840, 2160}};
        if (!modes) {
            *count = static_cast<UINT>(std::size(sizes));
            return S_OK;
        }
        const auto given = std::min<UINT>(*count, static_cast<UINT>(std::size(sizes)));
        for (UINT i = 0; i < given; ++i)
            modes[i] = {sizes[i][0],
                        sizes[i][1],
                        {60, 1},
                        format,
                        DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE,
                        DXGI_MODE_SCALING_UNSPECIFIED,
                        0};
        const bool all = given == std::size(sizes);
        *count = given;
        return all ? S_OK : DXGI_ERROR_MORE_DATA;
    }

  private:
    IDXGIOutput *host_;
    std::atomic<ULONG> references_{1};
};
class ConsoleAdapter final
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
          Microsoft::WRL::ChainInterfaces<IDXGIAdapter2, IDXGIAdapter1, IDXGIAdapter>> {
  public:
    // takes over `host`
    static HRESULT make(IDXGIAdapter *host, IDXGIAdapter **adapter) {
        IDXGIAdapter2 *latest = nullptr;
        const auto result = host->QueryInterface(&latest);
        host->Release();
        if (SUCCEEDED(result))
            *adapter = Microsoft::WRL::Make<ConsoleAdapter>(latest).Detach();
        return result;
    }
    explicit ConsoleAdapter(IDXGIAdapter2 *host) : host_(host) {}
    ~ConsoleAdapter() override { host_->Release(); }
    STDMETHODIMP SetPrivateData(REFGUID id, UINT size, const void *data) override {
        return host_->SetPrivateData(id, size, data);
    }
    STDMETHODIMP SetPrivateDataInterface(REFGUID id, const IUnknown *object) override {
        return host_->SetPrivateDataInterface(id, object);
    }
    STDMETHODIMP GetPrivateData(REFGUID id, UINT *size, void *data) override {
        return host_->GetPrivateData(id, size, data);
    }
    STDMETHODIMP GetParent(REFIID iid, void **parent) override {
        return host_->GetParent(iid, parent);
    }
    STDMETHODIMP EnumOutputs(UINT index, IDXGIOutput **output) override {
        if (!output)
            return E_POINTER;
        IDXGIOutput *host = nullptr;
        const auto result = host_->EnumOutputs(index, &host);
        *output = SUCCEEDED(result) ? new ConsoleOutput(host) : nullptr;
        return result;
    }
    STDMETHODIMP GetDesc(DXGI_ADAPTER_DESC *desc) override { return host_->GetDesc(desc); }
    STDMETHODIMP CheckInterfaceSupport(REFGUID name, LARGE_INTEGER *version) override {
        return host_->CheckInterfaceSupport(name, version);
    }
    STDMETHODIMP GetDesc1(DXGI_ADAPTER_DESC1 *desc) override { return host_->GetDesc1(desc); }
    STDMETHODIMP GetDesc2(DXGI_ADAPTER_DESC2 *desc) override { return host_->GetDesc2(desc); }

  private:
    IDXGIAdapter2 *host_;
};
class D3D12DxgiDevice final
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IDXGIDevice1> {
  public:
    explicit D3D12DxgiDevice(LUID luid) : luid_(luid) {}
    STDMETHODIMP GetAdapter(IDXGIAdapter **adapter) override {
        if (!adapter)
            return E_POINTER;
        *adapter = nullptr;
        IDXGIFactory4 *factory = nullptr;
        auto result =
            create_dxgi_factory_for(active_d3d12_vulkan.load(), 0, IID_PPV_ARGS(&factory));
        if (FAILED(result))
            return result;
        IDXGIAdapter *host = nullptr;
        result = factory->EnumAdapterByLuid(luid_, IID_PPV_ARGS(&host));
        factory->Release();
        if (SUCCEEDED(result) && !adapter_wrapper && console == Target::scarlett)
            return ConsoleAdapter::make(host, adapter);
        if (FAILED(result) || !adapter_wrapper) {
            *adapter = host;
            return result;
        }
        return adapter_wrapper(host, adapter);
    }
    STDMETHODIMP GetParent(REFIID iid, void **parent) override {
        if (!is_any<IDXGIAdapter, IDXGIAdapter1, IDXGIAdapter2, IDXGIAdapter3, IDXGIAdapter4>(iid))
            return E_NOINTERFACE;
        return GetAdapter(reinterpret_cast<IDXGIAdapter **>(parent));
    }
    STDMETHODIMP SetPrivateData(REFGUID, UINT, const void *) override { return S_OK; }
    STDMETHODIMP SetPrivateDataInterface(REFGUID, const IUnknown *) override { return S_OK; }
    STDMETHODIMP GetPrivateData(REFGUID, UINT *, void *) override { return DXGI_ERROR_NOT_FOUND; }
    STDMETHODIMP CreateSurface(const DXGI_SURFACE_DESC *, UINT, DXGI_USAGE,
                               const DXGI_SHARED_RESOURCE *, IDXGISurface **) override {
        return E_NOTIMPL;
    }
    STDMETHODIMP QueryResourceResidency(IUnknown *const *, DXGI_RESIDENCY *, UINT) override {
        return E_NOTIMPL;
    }
    STDMETHODIMP SetGPUThreadPriority(INT) override { return S_OK; }
    STDMETHODIMP GetGPUThreadPriority(INT *priority) override {
        *priority = 0;
        return S_OK;
    }
    STDMETHODIMP SetMaximumFrameLatency(UINT) override { return S_OK; }
    STDMETHODIMP GetMaximumFrameLatency(UINT *latency) override {
        *latency = 3;
        return S_OK;
    }

  private:
    LUID luid_;
};
using Slot = void *;
Slot *original_vtable(void *object);
template <class Method> Method original(void *object, std::size_t index) {
    return reinterpret_cast<Method>(original_vtable(object)[index]);
}
enum class Family { device, list, heap, queue, resource, allocator, fence };
inline constexpr std::size_t max_slots = 160;
template <Family Kind> inline std::array<Slot, max_slots> console_table{};
using Raw = std::uint64_t(STDMETHODCALLTYPE *)(void *, std::uint64_t, std::uint64_t, std::uint64_t,
                                               std::uint64_t, std::uint64_t, std::uint64_t,
                                               std::uint64_t, std::uint64_t, std::uint64_t,
                                               std::uint64_t);
struct CodeRange {
    std::atomic<const std::uint8_t *> start{nullptr}, end{nullptr};
};
extern std::array<CodeRange, 4> test_code;
extern std::mutex test_code_mutex;
bool title_code(const void *address);
bool title_called_slot(const void *address, std::size_t index);
template <Family Kind, std::size_t Index>
std::uint64_t STDMETHODCALLTYPE by_caller(void *first, std::uint64_t a, std::uint64_t b,
                                          std::uint64_t c, std::uint64_t d, std::uint64_t e,
                                          std::uint64_t f, std::uint64_t g, std::uint64_t h,
                                          std::uint64_t i, std::uint64_t j) {
    const auto method = title_called_slot(_ReturnAddress(), Index) ? console_table<Kind>[Index]
                                                                   : original_vtable(first)[Index];
    return reinterpret_cast<Raw>(method)(first, a, b, c, d, e, f, g, h, i, j);
}
template <Family Kind, std::size_t... Index>
std::array<Slot, max_slots> by_caller_slots(std::index_sequence<Index...>) {
    return {reinterpret_cast<Slot>(&by_caller<Kind, Index>)...};
}
template <Family Kind>
inline const auto dispatchers = by_caller_slots<Kind>(std::make_index_sequence<max_slots>{});
extern std::mutex console_vtables_mutex;
extern std::set<const void *> console_vtables;
bool console_vtable_at(const void *vtable);
template <Family Kind>
void console_vtable(void *object, std::size_t host_slots, std::size_t slots,
                    const std::vector<std::pair<std::size_t, Slot>> &overrides) {
    static std::mutex mutex;
    static std::map<Slot *, Slot *> blocks; // host vtable -> console vtable
    const std::lock_guard lock(mutex);
    auto *const host = *static_cast<Slot **>(object);
    for (const auto &[from, to] : blocks)
        if (to == host)
            return;
    auto &block = blocks[host];
    if (!block) {
        // The host's class has methods of its own after the interface's, which its runtime
        // calls on the object: they are copied as well, as far as its vtable's memory goes.
        std::size_t copied = host_slots;
        if (MEMORY_BASIC_INFORMATION region{}; VirtualQuery(host, &region, sizeof region))
            copied = std::min<std::size_t>(
                max_slots, (static_cast<const std::uint8_t *>(region.BaseAddress) +
                            region.RegionSize - reinterpret_cast<const std::uint8_t *>(host)) /
                               sizeof(Slot));
        copied = std::max(copied, host_slots);
        auto *const memory = new Slot[std::max(slots, copied) + 1]{};
        memory[0] = host;
        std::copy(host, host + copied, memory + 1);
        // a console method where the host has one of its own: by who calls
        for (std::size_t index = host_slots; index < slots; ++index)
            memory[1 + index] = dispatchers<Kind>[index];
        for (const auto &[index, function] : overrides) {
            console_table<Kind>[index] = function;
            memory[1 + index] = dispatchers<Kind>[index];
        }
        block = memory + 1;
        const std::lock_guard known(console_vtables_mutex);
        console_vtables.insert(block);
    }
    *static_cast<Slot **>(object) = block;
}
// An object the title got with the console's vtable, handed back to the host as an argument.
// Microsoft's runtime does not look at an argument's vtable; vkd3d-proton (the host's
// Direct3D 12 under Wine/Proton) knows its own command allocator by it and refuses any other
// ("Invalid command allocator", E_INVALIDARG). The object has the host's vtable for the call.
class AsHostObject {
  public:
    explicit AsHostObject(void *object) {
        if (!object)
            return;
        auto **const vtable = static_cast<Slot **>(object);
        const std::lock_guard known(console_vtables_mutex);
        if (console_vtables.count(*vtable)) {
            object_ = vtable;
            console_ = *vtable;
            *vtable = static_cast<Slot *>((*vtable)[-1]);
        }
    }
    ~AsHostObject() {
        if (object_)
            *object_ = console_;
    }
    AsHostObject(const AsHostObject &) = delete;
    AsHostObject &operator=(const AsHostObject &) = delete;

  private:
    Slot **object_ = nullptr;
    Slot *console_ = nullptr;
};
template <std::size_t Index> std::uint64_t STDMETHODCALLTYPE returned_in_rax(void *self) {
    std::uint64_t value = 0;
    original<void *(STDMETHODCALLTYPE *)(void *, std::uint64_t *)>(self, Index)(self, &value);
    return value;
}
inline constexpr auto XBOX_DXGI_FORMAT_R10G10B10_7E3_A2_FLOAT = static_cast<DXGI_FORMAT>(116);
inline constexpr auto XBOX_DXGI_FORMAT_R10G10B10_6E4_A2_FLOAT = static_cast<DXGI_FORMAT>(117);
inline constexpr auto XBOX_DXGI_FORMAT_D16_UNORM_S8_UINT = static_cast<DXGI_FORMAT>(118);
inline constexpr auto XBOX_DXGI_FORMAT_R16_UNORM_X8_TYPELESS = static_cast<DXGI_FORMAT>(119);
inline constexpr auto XBOX_DXGI_FORMAT_X16_TYPELESS_G8_UINT = static_cast<DXGI_FORMAT>(120);
inline constexpr auto XBOX_DXGI_FORMAT_R10G10B10_SNORM_A2_UNORM = static_cast<DXGI_FORMAT>(189);
inline constexpr auto XBOX_DXGI_FORMAT_R4G4_UNORM = static_cast<DXGI_FORMAT>(190);
enum class FormatUse {
    resource,
    shader_view, // a shader resource view
    target_view, // a render target or unordered access view
    depth_view   // a depth stencil view
};
bool small_colour(DXGI_FORMAT format);
bool host_draws(ID3D12Device *device, DXGI_FORMAT format);
DXGI_FORMAT host_format(ID3D12Device *device, DXGI_FORMAT format, FormatUse use,
                        D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE);
template <class Desc> void host_resource_format(ID3D12Device *device, Desc &desc) {
    desc.Format = host_format(device, desc.Format, FormatUse::resource, desc.Flags);
}
const D3D12_CLEAR_VALUE *host_clear_value(ID3D12Device *device, const D3D12_CLEAR_VALUE *clear,
                                          D3D12_RESOURCE_FLAGS flags, D3D12_CLEAR_VALUE &host);
D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE
resource_allocation_info(D3D12_RESOURCE_ALLOCATION_INFO *info, ID3D12Device *self, UINT mask,
                         UINT count, const D3D12_RESOURCE_DESC *descs);
D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE
resource_allocation_info_2(D3D12_RESOURCE_ALLOCATION_INFO *info, ID3D12Device *self, UINT mask,
                           UINT count, const std::uint8_t *descs, std::uint64_t *each);
D3D12_HEAP_PROPERTIES *STDMETHODCALLTYPE custom_heap_properties(D3D12_HEAP_PROPERTIES *properties,
                                                                ID3D12Device *self, UINT node,
                                                                D3D12_HEAP_TYPE type);
template <std::size_t Host>
std::uint64_t STDMETHODCALLTYPE moved_method(void *self, std::uint64_t a, std::uint64_t b,
                                             std::uint64_t c, std::uint64_t d, std::uint64_t e,
                                             std::uint64_t f, std::uint64_t g, std::uint64_t h,
                                             std::uint64_t i, std::uint64_t j) {
    return reinterpret_cast<Raw>(original_vtable(self)[Host])(self, a, b, c, d, e, f, g, h, i, j);
}
HRESULT STDMETHODCALLTYPE no_console_method(void *);
void console_resource(void *resource);
bool is_live_resource(const void *resource);
extern std::mutex scratch_mutex;
struct Scratch {
    void *memory = nullptr;
    std::uint64_t size = 0;
    ID3D12Resource *upload = nullptr; // of `size` bytes, mapped at `staged`
    void *staged = nullptr;
};
extern std::map<ID3D12Resource *, Scratch> scratch_maps;
void forget_scratch(void *resource);
std::uint64_t copyable_bytes(ID3D12Device *device, const D3D12_RESOURCE_DESC &desc);
void *scratch_memory(ID3D12Resource *self);
bool is_direct_queue(ID3D12CommandQueue *queue);
void upload_scratch(ID3D12CommandQueue *queue);
HRESULT STDMETHODCALLTYPE map_resource(ID3D12Resource *self, UINT subresource,
                                       const D3D12_RANGE *range, void **data);
void STDMETHODCALLTYPE unmap_resource(ID3D12Resource *self, UINT subresource,
                                      const D3D12_RANGE *range);
struct PlacedTexture {
    std::uint64_t address;
    D3D12_RESOURCE_DESC desc;
};
extern std::mutex placed_texture_mutex;
extern std::map<const void *, PlacedTexture> placed_textures;
void forget_aliased_involving(const void *resource);
void forget_placed_texture(void *resource);
void note_placed_texture(ID3D12Resource *resource, std::uint64_t address,
                         const D3D12_RESOURCE_DESC &desc);
bool placed_texture_address(const void *resource, std::uint64_t &address);
ID3D12Resource *texture_placed_at(std::uint64_t address, const D3D12_RESOURCE_DESC &of);
UINT element_bytes(DXGI_FORMAT format);
ID3D12Resource *texture_alias_at(std::uint64_t address, const D3D12_RESOURCE_DESC &of);
bool mapped_address(const void *resource, std::uint64_t &address);
std::uint64_t STDMETHODCALLTYPE resource_address(ID3D12Resource *self);
void mappable_resource(void *resource);
HRESULT STDMETHODCALLTYPE device_query(ID3D12Device *self, REFIID iid, void **object);
HRESULT STDMETHODCALLTYPE check_feature_support(ID3D12Device *self, D3D12_FEATURE feature,
                                                void *data, UINT size);
struct Twin {
    ID3D12Device *device;
    ID3D12DescriptorHeap *heap; // the twin, which the CPU reads
    D3D12_CPU_DESCRIPTOR_HANDLE visible, start;
    D3D12_DESCRIPTOR_HEAP_TYPE type;
    UINT count, step;
    // The title's slots under `limit` are the same ones of the heap shaders see. One the host
    // makes shorter than the title's has a ring of `ring_count` slots from `ring_first` instead
    // for the rest (visible_slot).
    UINT limit, ring_first = 0, ring_count = 0;
    std::atomic<UINT> ring_next{0};
    // a bit for each slot written, and a bit for each word of those that may have one
    std::unique_ptr<std::atomic<std::uint64_t>[]> written, words;
    std::atomic<bool> any{false};
    Twin(ID3D12Device *device, ID3D12DescriptorHeap *heap, D3D12_CPU_DESCRIPTOR_HANDLE visible,
         D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, UINT step)
        : device(device), heap(heap), visible(visible),
          start(heap->GetCPUDescriptorHandleForHeapStart()), type(type), count(count), step(step),
          limit(count), written(new std::atomic<std::uint64_t>[(count + 63) / 64] {}),
          words(new std::atomic<std::uint64_t>[(count + 4095) / 4096] {}) {}
    ~Twin() { heap->Release(); }
    void wrote(std::size_t index, std::size_t slots = 1) {
        for (const auto end = std::min<std::size_t>(index + slots, count); index < end; ++index) {
            written[index / 64].fetch_or(1ull << (index % 64), std::memory_order_relaxed);
            words[index / 4096].fetch_or(1ull << (index / 64 % 64), std::memory_order_release);
        }
        any.store(true, std::memory_order_release);
    }
};
struct ShadowHeap {
    std::uintptr_t base, end;
    D3D12_CPU_DESCRIPTOR_HANDLE host;
    UINT stride;
    D3D12_DESCRIPTOR_HEAP_TYPE type;
    ID3D12Device *device;
    bool shader_visible;
    std::uint64_t gpu; // the host's GPU handle of the start, for a shader-visible heap
    UINT host_stride;
    void *owner;                // the heap the title holds
    bool borrowed = false;      // the memory is the title's own, from its allocation hooks
    UINT host_count = ~0u;      // the host's descriptors, where it has fewer than the title
    std::shared_ptr<Twin> twin; // for a heap shaders see: where `host` is
};
UINT console_stride(D3D12_DESCRIPTOR_HEAP_TYPE type);
UINT STDMETHODCALLTYPE descriptor_increment(ID3D12Device *, D3D12_DESCRIPTOR_HEAP_TYPE type);
extern std::mutex shadow_mutex;
extern std::map<std::uintptr_t, ShadowHeap> shadow_heaps;
extern std::map<void *, std::uintptr_t> shadow_of;
inline constexpr std::uint64_t host_mark = 0x5853'4844'4553'4352; // "XSHDESCR"
void *low_memory(std::size_t bytes);
const ShadowHeap *shadow_heap(std::uintptr_t address);
D3D12_CPU_DESCRIPTOR_HANDLE host_slot(const ShadowHeap &heap, std::uintptr_t at);
D3D12_CPU_DESCRIPTOR_HANDLE host_handle(D3D12_CPU_DESCRIPTOR_HANDLE handle);
struct MemoryView {
    D3D12_CPU_DESCRIPTOR_HANDLE handle{}; // the title's
    bool constants = false;
    D3D12_CONSTANT_BUFFER_VIEW_DESC buffer{};
    std::uint8_t resource[sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC) + sizeof(std::uint64_t)]{};
};
extern std::mutex memory_view_mutex;
extern std::map<std::uint64_t, MemoryView> memory_views;
struct BufferView {
    ID3D12Resource *resource;
    D3D12_SHADER_RESOURCE_VIEW_DESC desc;
    std::uint64_t title_address = 0;
};
struct UavBufferView {
    ID3D12Resource *resource;
    D3D12_UNORDERED_ACCESS_VIEW_DESC desc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC raw_desc{};
    bool promoted_from_raw = false;
};
extern std::map<std::uint64_t, BufferView> buffer_views;
extern std::map<std::uint64_t, UavBufferView> uav_views;
extern std::atomic<bool> console_heap_shaders_active;
void activate_console_heap_shaders(ID3D12Device *device);
extern std::map<std::uint64_t, std::string> lost_views;
void wrote(const ShadowHeap &heap, std::uintptr_t at, std::size_t slots = 1);
void wrote(D3D12_CPU_DESCRIPTOR_HANDLE handle, std::size_t slots = 1);
void wrote_slot(std::uint64_t slot);
void copy_twins();
void set_mark(const ShadowHeap &heap, std::uintptr_t at);
void mark_host(D3D12_CPU_DESCRIPTOR_HANDLE handle);
void keep_memory_view(const MemoryView &view);
bool live_slot(D3D12_DESCRIPTOR_HEAP_TYPE type, std::uint64_t handle);
void resolve(const ShadowHeap &heap, std::uintptr_t at);
D3D12_CPU_DESCRIPTOR_HANDLE host_view(D3D12_CPU_DESCRIPTOR_HANDLE handle);
bool null_buffer(const std::uint32_t *words);
bool is_unmarked(std::uintptr_t at, const std::uint32_t *words);
std::uint64_t gpu_address(std::uint64_t address);
std::uint64_t readable_bytes(const void *address, std::uint64_t bytes);
std::uint64_t ring_copy(const void *source, std::uint64_t bytes, std::uint64_t most = 64 << 10,
                        std::uint64_t align = 0, ID3D12Resource **buffer = nullptr,
                        std::uint64_t *offset = nullptr);
void decode_written(D3D12_CPU_DESCRIPTOR_HANDLE handle);
struct AllocationHooks {
    void *(WINAPI *allocate)(SIZE_T, ULONGLONG);
    void(WINAPI *free)(void *, ULONGLONG);
};
inline constexpr ULONGLONG descriptor_heap_object = 4 | 128ull << 16;
const AllocationHooks *allocation_hooks(const void *caller);
void *title_heap_memory(const void *caller, std::size_t bytes);
void register_shadow(ID3D12Device *device, void *heap, const D3D12_DESCRIPTOR_HEAP_DESC &desc,
                     D3D12_CPU_DESCRIPTOR_HANDLE host, std::uint64_t gpu,
                     void *title_memory = nullptr, UINT host_count = ~0u);
void decode_written_heaps();
struct HeapProxy {
    Slot *vtable;
    ID3D12DescriptorHeap *host;
    std::atomic<ULONG> references;
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    std::uint64_t suballocated_gpu = 0;
};
void release_suballocated_visible_heap(ID3D12DescriptorHeap *backing, std::uint64_t gpu,
                                       UINT count);
extern std::mutex heap_proxy_mutex;
extern std::atomic<unsigned> shadows_released;
extern std::set<const void *> heap_proxies;
ID3D12DescriptorHeap *host_heap(void *heap);
std::uint64_t STDMETHODCALLTYPE cpu_heap_start(void *self);
std::uint64_t STDMETHODCALLTYPE gpu_heap_start(void *self);
HRESULT STDMETHODCALLTYPE heap_query(void *self, REFIID iid, void **object);
ULONG STDMETHODCALLTYPE heap_add_ref(void *self);
ULONG STDMETHODCALLTYPE heap_release(void *self);
extern std::array<Slot, 11> heap_vtable;
extern std::atomic<bool> later_queue;
struct BufferRange {
    std::uint64_t end;
    ID3D12Resource *resource;
};
extern std::mutex buffer_mutex;
extern std::map<std::uint64_t, BufferRange> buffers_at;
struct MappedBuffer {
    std::uint64_t end, gpu;
    const void *resource = nullptr;
};
extern std::map<std::uint64_t, MappedBuffer> mapped_at;
extern std::map<const void *, std::uint64_t> mapped_start;
extern std::atomic<bool> buffers_gone;
void forget_buffer(void *gone);
bool mapped_address(const void *resource, std::uint64_t &address);
extern std::atomic<ID3D12Device *> d3d12_device;
struct TitleHeap {
    ID3D12Heap *heap = nullptr;
    ID3D12Resource *buffer = nullptr;
    std::uint64_t gpu = 0;
    std::uint64_t size = 0;
};
struct ReleasedTitleHeap {
    TitleHeap entry;
    ULONGLONG when = 0;
};
extern std::mutex title_heap_mutex;
extern std::map<std::pair<ID3D12Device *, std::uint64_t>, TitleHeap> title_heaps;
extern std::deque<ReleasedTitleHeap> released_title_heaps;
extern std::once_flag title_heap_hooked;
void drain_released_title_heaps(ULONGLONG now);
bool title_memory_buffer(std::uint64_t address, ID3D12Resource *&resource, std::uint64_t &offset,
                         std::uint64_t &contiguous, std::uint64_t &gpu);
std::uint64_t gpu_address(std::uint64_t address);
// The address in a descriptor the title wrote: the format has 48 bits for it. A host whose
// GPU addresses lie in the upper half of the address space (Vulkan's on Linux:
// 0xffff8001'xxxxxxxx from vkd3d-proton on RADV) gave the title one with the top 16 bits
// set, which the descriptor dropped; nothing of the title's own is up there, so bit 47 tells.
inline std::uint64_t descriptor_address(std::uint64_t first) {
    const std::uint64_t address = first & 0xffff'ffff'ffffull;
    return address & 0x8000'0000'0000ull ? address | 0xffff'0000'0000'0000ull : address;
}
void track_buffer(ID3D12Resource *resource, bool mapped = false);
bool buffer_at(std::uint64_t address, ID3D12Resource *&resource, std::uint64_t &offset,
               std::uint64_t &size);
void check_address(const char *what, std::uint64_t address, std::uint64_t bytes);
struct TableRange {
    D3D12_DESCRIPTOR_RANGE_TYPE type;
    UINT offset, count;
};
extern std::mutex signature_mutex;
extern std::map<const void *, std::vector<std::vector<TableRange>>> tables_of;
extern std::map<const void *, std::string> signature_text;
struct RootParameter {
    D3D12_ROOT_PARAMETER_TYPE type;
    UINT constants; // how many words, for constants
};
extern std::map<const void *, std::vector<RootParameter>> root_parameters;
extern std::map<const void *, std::uint64_t> signature_keys;
extern std::map<const void *, std::vector<std::uint8_t>> signature_blobs;
std::uint64_t bytes_key(const void *bytes, std::size_t size,
                        std::uint64_t key = 0xcbf29ce484222325ull);
std::uint64_t signature_key(const void *signature);
void read_root_signature(const void *signature, const void *blob, SIZE_T size);
bool table_parameter(const void *signature, UINT parameter);
UINT constants_room(const void *signature, UINT parameter, UINT offset, UINT count);
UINT element_bytes(DXGI_FORMAT format);
template <class View> UINT view_element(const View &view) {
    // D3D12_BUFFER_SRV_FLAG_RAW and D3D12_BUFFER_UAV_FLAG_RAW
    return view.Buffer.StructureByteStride            ? view.Buffer.StructureByteStride
           : static_cast<UINT>(view.Buffer.Flags) & 1 ? 4
                                                      : element_bytes(view.Format);
}
template <class View> bool fit_buffer_view(ID3D12Resource *resource, View &view) {
    const std::uint64_t element = view_element(view);
    if (!resource || !element)
        return true;
    const auto elements = resource->GetDesc().Width / element;
    if (view.Buffer.FirstElement >= elements)
        return false;
    view.Buffer.NumElements = static_cast<UINT>(
        std::min<std::uint64_t>(view.Buffer.NumElements, elements - view.Buffer.FirstElement));
    return view.Buffer.NumElements != 0;
}
template <class View> bool raw_off_16(const View &view) {
    return static_cast<UINT>(view.Buffer.Flags) & 1 && view.Buffer.FirstElement % 4;
}
bool copy_raw_view(ID3D12Resource *&resource, D3D12_SHADER_RESOURCE_VIEW_DESC &view,
                   std::uint64_t &address);
void keep_raw_copy(D3D12_CPU_DESCRIPTOR_HANDLE handle, D3D12_SHADER_RESOURCE_VIEW_DESC view,
                   std::uint64_t address);
extern std::atomic<std::uint64_t> decoded[4];
struct Unmarked {
    std::array<std::uint32_t, 8> words;
    D3D12_DESCRIPTOR_RANGE_TYPE type;
    bool operator==(const Unmarked &) const = default;
};
extern std::mutex unmarked_mutex;
extern std::unordered_map<std::uintptr_t, Unmarked> unmarked;
bool is_unmarked(std::uintptr_t at, const std::uint32_t *words);
void decode_as(const ShadowHeap &heap, std::uintptr_t at, D3D12_DESCRIPTOR_RANGE_TYPE type);
void decode_table(const void *signature, UINT parameter, std::uint64_t gpu);
using Handle = D3D12_CPU_DESCRIPTOR_HANDLE;
DXGI_FORMAT host_format(DXGI_FORMAT format, bool resource = false);
bool packed_16(DXGI_FORMAT format);
DXGI_FORMAT target_format(DXGI_FORMAT format);
DXGI_FORMAT view_format(ID3D12Resource *resource, DXGI_FORMAT format);
const D3D12_CLEAR_VALUE *host_clear(const D3D12_CLEAR_VALUE *clear, D3D12_CLEAR_VALUE &host);
std::uint64_t root_address(std::uint64_t address);
std::uint64_t root_uav_address(std::uint64_t address);
std::uint32_t root_view_limit(std::uint64_t address);
std::uint64_t root_constants(std::uint64_t address);
void copy_title_memory(void *to, const void *from, std::size_t bytes);
void when_run(void *self, std::function<void()> work);
extern thread_local void *copying_for;
struct CopyingFor {
    void *before;
    explicit CopyingFor(void *list) : before(copying_for) { copying_for = list; }
    ~CopyingFor() { copying_for = before; }
    CopyingFor(const CopyingFor &) = delete;
    CopyingFor &operator=(const CopyingFor &) = delete;
};
std::uint64_t readable_bytes(const void *address, std::uint64_t bytes);
void STDMETHODCALLTYPE create_cbv(ID3D12Device *self, const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc,
                                  Handle handle);
DXGI_FORMAT typed_format(DXGI_FORMAT format, bool srgb = false);
D3D12_SHADER_RESOURCE_VIEW_DESC whole_shader_view(const D3D12_RESOURCE_DESC &of,
                                                  DXGI_FORMAT format);
template <class View> const View *null_view(View &view, const D3D12_RESOURCE_DESC *of);
struct DroppedLevels {
    UINT levels, title_mips;
};
extern std::mutex dropped_mutex;
extern std::map<const void *, DroppedLevels> dropped_textures;
UINT texture_lod();
UINT drop_levels(D3D12_RESOURCE_DESC &host);
void note_dropped(void *resource, UINT levels, UINT title_mips);
DroppedLevels dropped_of(const void *resource);
extern thread_local bool placed_for_reading;
inline constexpr UINT no_subresource = 0xfffffffeu;
UINT host_subresource(const void *resource, UINT index);
void STDMETHODCALLTYPE create_srv(ID3D12Device *self, ID3D12Resource *resource, const void *desc,
                                  Handle handle);
extern thread_local char lost_last[640];
void STDMETHODCALLTYPE create_uav(ID3D12Device *self, ID3D12Resource *resource,
                                  ID3D12Resource *counter, const void *desc, Handle handle);
void STDMETHODCALLTYPE create_placed_srv(ID3D12Device *self, ID3D12Resource *resource,
                                         const void *desc, Handle handle);
void STDMETHODCALLTYPE create_placed_uav(ID3D12Device *self, ID3D12Resource *resource,
                                         const void *desc, Handle handle);
HRESULT STDMETHODCALLTYPE default_msaa_parameters(void *, const DXGI_SAMPLE_DESC *samples,
                                                  std::int8_t (*locations)[16][2],
                                                  std::uint8_t *priorities,
                                                  std::uint32_t *parameters);
extern std::mutex target_mutex;
extern std::map<std::uint64_t, ID3D12Resource *> target_of;
extern std::atomic<ID3D12Resource *> last_target;
extern std::map<std::uint64_t, std::string> view_text;
extern std::vector<ID3D12Resource *> bound_targets;
DXGI_FORMAT depth_view_format(DXGI_FORMAT resource);
template <std::size_t Index>
void STDMETHODCALLTYPE create_target_view(ID3D12Device *self, ID3D12Resource *resource,
                                          const void *desc, Handle handle);
void STDMETHODCALLTYPE create_sampler(ID3D12Device *self, const D3D12_SAMPLER_DESC *desc,
                                      Handle handle);
struct ConsoleSampler {
    UINT flags, filter_mag, filter_min, filter_mip, filter_z, filter_mode;
    D3D12_TEXTURE_ADDRESS_MODE address_u, address_v, address_w;
    FLOAT min_lod, max_lod, lod_bias, lod_bias_secondary;
    UINT max_anisotropy;
    FLOAT anisotropy_bias;
    UINT anisotropy_threshold;
    D3D12_COMPARISON_FUNC comparison;
    FLOAT border[4];
};
void STDMETHODCALLTYPE create_sampler_x(ID3D12Device *self, const ConsoleSampler *desc,
                                        Handle handle);
void carry(Handle destination, Handle source, UINT stride);
void STDMETHODCALLTYPE copy_descriptors(ID3D12Device *self, UINT destination_ranges,
                                        const Handle *destinations, const UINT *destination_sizes,
                                        UINT source_ranges, const Handle *sources,
                                        const UINT *source_sizes, D3D12_DESCRIPTOR_HEAP_TYPE type);
void STDMETHODCALLTYPE copy_descriptors_simple(ID3D12Device *self, UINT count, Handle destination,
                                               Handle source, D3D12_DESCRIPTOR_HEAP_TYPE type);
HRESULT STDMETHODCALLTYPE create_descriptor_heap(ID3D12Device *self,
                                                 const D3D12_DESCRIPTOR_HEAP_DESC *desc, REFIID iid,
                                                 void **heap);
HRESULT STDMETHODCALLTYPE create_committed_resource(ID3D12Device *, const D3D12_HEAP_PROPERTIES *,
                                                    D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC *,
                                                    D3D12_RESOURCE_STATES,
                                                    const D3D12_CLEAR_VALUE *, REFIID, void **);
void report_messages();
struct TitleSignature {
    ID3D12RootSignature *signature;
    bool input_layout;
};
extern std::mutex title_signature_mutex;
extern std::vector<TitleSignature> title_signatures;
extern std::map<const void *, std::vector<std::uint8_t>> signature_parts;
std::span<const std::uint8_t> signature_part(const void *signature);
void remember_signature(ID3D12RootSignature *signature, const void *blob, SIZE_T size);
HRESULT STDMETHODCALLTYPE create_root_signature(ID3D12Device *self, UINT node, const void *blob,
                                                SIZE_T size, REFIID iid, void **signature);
D3D12_RESOURCE_DESC host_resource_desc(ID3D12Device *device, const D3D12_RESOURCE_DESC &desc);
D3D12_RESOURCE_STATES host_state(D3D12_RESOURCE_STATES state);
extern std::mutex unbacked_mutex;
extern std::set<const void *> unbacked;
HRESULT unbacked_texture(ID3D12Device *self, std::uint64_t address, const D3D12_RESOURCE_DESC *desc,
                         D3D12_RESOURCE_STATES state, REFIID iid, void **resource);
void back_texture(ID3D12CommandQueue *queue, ID3D12Device *device, ID3D12Resource *texture);
HRESULT STDMETHODCALLTYPE create_placed_resource_x(ID3D12Device *self, std::uint64_t address,
                                                   const D3D12_RESOURCE_DESC *desc,
                                                   D3D12_RESOURCE_STATES state,
                                                   const D3D12_CLEAR_VALUE *clear, REFIID iid,
                                                   void **resource);
D3D12_RESOURCE_STATES legacy_state(UINT layout);
D3D12_RESOURCE_STATES layout_state(UINT layout, const void *caller);
void remember_state(ID3D12Resource *resource, D3D12_RESOURCE_STATES state);
HRESULT made_in_layout(HRESULT result, const D3D12_RESOURCE_DESC *desc, UINT layout,
                       void **resource);
HRESULT STDMETHODCALLTYPE create_placed_resource_x_layout(ID3D12Device *self, std::uint64_t address,
                                                          const D3D12_RESOURCE_DESC *desc,
                                                          UINT layout,
                                                          const D3D12_CLEAR_VALUE *clear,
                                                          REFIID iid, void **resource);
HRESULT STDMETHODCALLTYPE create_placed_resource_2(ID3D12Device *self, ID3D12Heap *heap,
                                                   UINT64 offset, const D3D12_RESOURCE_DESC *desc,
                                                   UINT layout, const D3D12_CLEAR_VALUE *clear,
                                                   UINT, const DXGI_FORMAT *, REFIID iid,
                                                   void **resource);
HRESULT STDMETHODCALLTYPE create_reserved_resource_2(ID3D12Device *self,
                                                     const D3D12_RESOURCE_DESC *desc, UINT layout,
                                                     const D3D12_CLEAR_VALUE *clear, void *, UINT,
                                                     const DXGI_FORMAT *, REFIID iid,
                                                     void **resource);
HRESULT STDMETHODCALLTYPE create_component_placed_resource_x2(
    ID3D12Device *self, const std::uint64_t *addresses, const D3D12_RESOURCE_DESC *desc,
    UINT layout, const D3D12_CLEAR_VALUE *clear, REFIID iid, void **resource);
void STDMETHODCALLTYPE create_sampler_2(ID3D12Device *self, const D3D12_SAMPLER_DESC *desc,
                                        Handle handle);
HRESULT STDMETHODCALLTYPE create_command_queue_1(ID3D12Device *self,
                                                 const D3D12_COMMAND_QUEUE_DESC *desc, REFIID,
                                                 REFIID iid, void **queue);
HRESULT STDMETHODCALLTYPE create_committed_resource_layout(
    ID3D12Device *self, const D3D12_HEAP_PROPERTIES *heap, D3D12_HEAP_FLAGS flags,
    const D3D12_RESOURCE_DESC *desc, UINT layout, const D3D12_CLEAR_VALUE *clear, void *, UINT,
    const DXGI_FORMAT *, REFIID iid, void **resource);
UINT element_bytes(DXGI_FORMAT format);
void view_at(const char *what, const D3D12_RESOURCE_DESC *of, UINT dimension, std::uint64_t address,
             const void *caller);
struct MemoryTexture {
    ID3D12Resource *resource;
    D3D12_RESOURCE_DESC desc;
};
extern std::mutex memory_texture_mutex;
extern std::map<std::uint64_t, MemoryTexture> memory_textures;
struct AliasedTexture {
    ID3D12Resource *dest = nullptr;
    ID3D12Resource *source = nullptr;
    ID3D12Resource *through = nullptr;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> src_fp;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> dst_fp;
};
extern std::mutex aliased_texture_mutex;
extern std::map<ID3D12Resource *, AliasedTexture> aliased_textures;
void forget_aliased_involving(const void *resource);
void forget_aliased_texture(ID3D12Resource *dest);
void register_aliased_texture(ID3D12Device *device, ID3D12Resource *dest, ID3D12Resource *source,
                              std::uint64_t address);
ID3D12Resource *texture_at(ID3D12Device *self, std::uint64_t address,
                           const D3D12_RESOURCE_DESC *of);
template <class View> const View *null_view(View &view, const D3D12_RESOURCE_DESC *of) {
    // D3D12_SRV_DIMENSION_BUFFER and D3D12_UAV_DIMENSION_BUFFER
    const bool buffer = static_cast<int>(view.ViewDimension) == 1;
    if (view.Format == DXGI_FORMAT_UNKNOWN && !(buffer && view.Buffer.StructureByteStride)) {
        const auto format = of && !buffer ? typed_format(of->Format) : DXGI_FORMAT_UNKNOWN;
        view.Format = format != DXGI_FORMAT_UNKNOWN ? format : DXGI_FORMAT_R32_UINT;
    }
    if (buffer)
        view.Buffer.FirstElement = 0;
    return &view;
}
void STDMETHODCALLTYPE create_srv_at(ID3D12Device *self, const D3D12_RESOURCE_DESC *of,
                                     const void *desc, Handle handle);
void structured_view(ID3D12Device *device, std::uint64_t slot, std::uint32_t stride);
void structured_uav_view(ID3D12Device *device, std::uint64_t slot, std::uint32_t stride);
void activate_console_heap_shaders(ID3D12Device *device);
extern std::atomic<bool> lost_again;
void refresh_memory_view(std::uint64_t slot);
void STDMETHODCALLTYPE create_uav_at(ID3D12Device *self, const D3D12_RESOURCE_DESC *of,
                                     const void *desc, Handle handle);
inline constexpr D3D12_PRIMITIVE_TOPOLOGY_TYPE rectangle_type =
    static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(19);
D3D12_PRIMITIVE_TOPOLOGY_TYPE host_topology_type(D3D12_PRIMITIVE_TOPOLOGY_TYPE type);
void describe_shader(const char *stage, const D3D12_SHADER_BYTECODE &code);
std::span<const std::uint8_t> shader_bytes(const D3D12_SHADER_BYTECODE &code);
bool dred_marks();
extern thread_local wchar_t shaders_made[64];
extern std::map<const void *, std::wstring> pipeline_marks;
// A shader of the usual kind with instructions only the console's compiler makes is given
// to the host without them (see shader/console_opcodes.hpp); `code` then points at a copy
// that is kept as long as the process runs
void without_console_opcodes(D3D12_SHADER_BYTECODE &code);
bool host_bytecode(modules::ShaderStage stage, D3D12_SHADER_BYTECODE &code,
                   modules::HostShaderModel model = modules::HostShaderModel::sm5,
                   std::span<const modules::PackedInput> packed = {},
                   const void *signature = nullptr);
bool host_graphics_pair(ID3D12Device *device, D3D12_SHADER_BYTECODE &vs, D3D12_SHADER_BYTECODE &ps,
                        bool allow_sm6, std::span<const modules::PackedInput> packed = {},
                        const void *signature = nullptr);
ID3D12RootSignature *shader_root_signature(ID3D12Device *self, bool drawing,
                                           std::initializer_list<D3D12_SHADER_BYTECODE> shaders);
ID3D12PipelineState *host_pipeline(ID3D12PipelineState *state);
ID3D12PipelineState *list_pipeline(ID3D12PipelineState *state);
HRESULT STDMETHODCALLTYPE deferred_graphics_pipeline(ID3D12Device *self,
                                                     const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
                                                     REFIID iid, void **state);
HRESULT STDMETHODCALLTYPE deferred_compute_pipeline(ID3D12Device *self,
                                                    const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc,
                                                    REFIID iid, void **state);
HRESULT wrap_ready_pipeline(ID3D12Device *self, ID3D12PipelineState *host, REFIID iid,
                            void **state);
struct KeptPipeline {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
    std::deque<std::string> names;
    // the same pipeline for 1, 2, 4 and 8 samples, where it was set against targets of a
    // count it was not made for (pipeline_for_samples), and which of them were tried
    std::array<ID3D12PipelineState *, 4> for_samples{};
    std::uint8_t tried_samples = 0;
};
extern std::mutex kept_mutex;
extern std::map<const void *, KeptPipeline> kept_pipelines;
struct HeapUses {
    // per stage (vertex, pixel): what its user registers hold - `kind` 1 a table, 2 a root
    // view, 5 constants; the first register, how many, the title's root parameter - then the
    // descriptors read and the registers that have a sampler's number
    struct Entry {
        int kind = 0;
        std::uint32_t reg = 8, count = 1, slot = 0;
    };
    struct Use {
        std::uint32_t reg, place;
        D3D12_DESCRIPTOR_RANGE_TYPE type;
        std::uint32_t stride = 0; // of a buffer's elements, as the shader reads them
    };
    struct Stage {
        std::vector<Entry> entries;
        std::vector<Use> uses;
        std::vector<std::uint32_t> samplers;
    };
    Stage stages[2];
    bool compute = false; // a compute pipeline's, whose one stage is the first
    std::string made;     // XV_D3D_LOST: what its shaders are kept as in the shader cache
};
HeapUses::Stage heap_stage(const D3D12_SHADER_BYTECODE &code);
extern std::map<const void *, std::shared_ptr<const HeapUses>> heap_pipelines;
std::shared_ptr<const HeapUses> heap_uses(const void *pipeline);
ID3D12RootSignature *heap_signature(ID3D12Device *device);
extern thread_local bool heap_shaders_refused;
bool retry_without_heaps(HRESULT result, bool heaps);
bool heap_shaders_wanted(ID3D12Device *device);
bool heap_layout_known(const D3D12_SHADER_BYTECODE &code);
bool heap_compute_shader(ID3D12Device *device, const D3D12_SHADER_BYTECODE &code);
std::shared_ptr<const HeapUses> compute_heap_uses(const D3D12_SHADER_BYTECODE &code);
ID3D12RootSignature *heap_signature(ID3D12Device *device);
extern std::map<std::uint64_t, std::vector<std::uint8_t>> kept_shaders;
D3D12_SHADER_BYTECODE keep_shader(const D3D12_SHADER_BYTECODE &code);
extern std::map<const void *, std::string> made_pipelines;
void lost_pipeline(const char *how, void *const *pipeline, const void *root);
void keep_pipeline(const void *pipeline, const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc);
struct DerivedState {
    UINT type; // 0 depth and stencil, 1 rasterizer, 2 blend, 3 sample mask, 4 and up: what
               // only the console's GPU has a use for
    union {
        D3D12_DEPTH_STENCIL_DESC depth_stencil;
        D3D12_RASTERIZER_DESC rasterizer;
        D3D12_BLEND_DESC blend;
        UINT sample_mask;
    };
};
HRESULT STDMETHODCALLTYPE create_derived_graphics_pipeline(ID3D12Device *self,
                                                           ID3D12PipelineState *source, UINT count,
                                                           const DerivedState *states, REFIID iid,
                                                           void **state);
bool rectangle_pipeline(D3D12_GRAPHICS_PIPELINE_STATE_DESC &host);
void report_half_rectangles();
struct PipelineTime {
    std::atomic<std::uint64_t> count{0}, total{0}, host{0};
};
extern PipelineTime pipeline_times[3];
std::uint64_t microseconds();
struct PipelineClock {
    int kind;
    std::uint64_t started = microseconds();
    static thread_local int depth;
    PipelineClock(int which) : kind(which) { ++depth; }
    ~PipelineClock() {
        if (--depth)
            return;
        static const bool timing = std::getenv("XV_PSO_TIME") != nullptr;
        if (!timing)
            return;
        auto &time = pipeline_times[kind];
        ++time.count;
        time.total += microseconds() - started;
        static std::atomic<std::uint64_t> said{0};
        const auto now = microseconds();
        if (auto last = said.load();
            now - last > 5'000'000 && said.compare_exchange_strong(last, now)) {
            std::fprintf(stderr, "[Runtime] pipelines at frame %llu:",
                         static_cast<unsigned long long>(frames_shown()));
            const char *const names[] = {"graphics", "compute", "stream"};
            for (int i = 0; i < 3; ++i)
                std::fprintf(stderr, " %s %llu in %.1f s (host %.1f s);", names[i],
                             static_cast<unsigned long long>(pipeline_times[i].count.load()),
                             pipeline_times[i].total / 1e6, pipeline_times[i].host / 1e6);
            std::fprintf(stderr, "\n");
            std::fflush(stderr);
        }
    }
};
struct HostClock {
    int kind;
    std::uint64_t started = microseconds();
    ~HostClock() { pipeline_times[kind].host += microseconds() - started; }
};
struct DriverBlobs {
    std::atomic<std::uint64_t> given{0}, kept{0}, refused{0}, lib_hits{0}, lib_stored{0};
};
extern DriverBlobs driver_blobs;
std::filesystem::path driver_blob_path(std::uint64_t key);
HRESULT call_create_pso(HRESULT (*invoke)(void *), void *context);
bool try_load_graphics_pso_library(ID3D12Device *device, std::uint64_t key,
                                   const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc, REFIID iid,
                                   void **state);
bool try_load_compute_pso_library(ID3D12Device *device, std::uint64_t key,
                                  const D3D12_COMPUTE_PIPELINE_STATE_DESC &desc, REFIID iid,
                                  void **state);
bool try_load_stream_pso_library(ID3D12Device *device, std::uint64_t key,
                                 const D3D12_PIPELINE_STATE_STREAM_DESC &desc, REFIID iid,
                                 void **state);
void store_pso_in_library(ID3D12Device *device, std::uint64_t key, void *state);
std::uint64_t graphics_pipeline_key(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc);
template <class Create>
HRESULT with_driver_blob(std::uint64_t key, D3D12_CACHED_PIPELINE_STATE &cached, void **state,
                         Create create) {
    const auto safe_create = [&] {
        return call_create_pso(+[](void *ctx) { return (*static_cast<Create *>(ctx))(); }, &create);
    };
    const auto path = driver_blob_path(key);
    if (path.empty() || cached.pCachedBlob)
        return safe_create();
    std::error_code error;
    if (std::ifstream file(path, std::ios::binary | std::ios::ate); file) {
        std::vector<char> blob(static_cast<std::size_t>(std::max<std::streamoff>(file.tellg(), 0)));
        file.seekg(0);
        if (!blob.empty() && file.read(blob.data(), static_cast<std::streamsize>(blob.size()))) {
            cached = {blob.data(), blob.size()};
            const auto result = safe_create();
            cached = {};
            if (SUCCEEDED(result)) {
                ++driver_blobs.given;
                return result;
            }
            ++driver_blobs.refused;
        }
        file.close();
        std::filesystem::remove(path, error);
    }
    const auto started = std::chrono::steady_clock::now();
    const auto result = safe_create();
    if (FAILED(result) || !state || !*state ||
        std::chrono::steady_clock::now() - started < std::chrono::milliseconds(15))
        return result;
    ID3D12PipelineState *made = nullptr;
    ID3DBlob *blob = nullptr;
    if (SUCCEEDED(static_cast<IUnknown *>(*state)->QueryInterface(IID_PPV_ARGS(&made)))) {
        if (SUCCEEDED(made->GetCachedBlob(&blob)) && blob && blob->GetBufferSize()) {
            std::filesystem::create_directories(path.parent_path(), error);
            auto part = path;
            part += ".part";
            if (std::ofstream file(part, std::ios::binary); file) {
                file.write(static_cast<const char *>(blob->GetBufferPointer()),
                           static_cast<std::streamsize>(blob->GetBufferSize()));
                file.close();
                std::filesystem::rename(part, path, error);
                if (!error)
                    ++driver_blobs.kept;
            }
        }
        if (blob)
            blob->Release();
        made->Release();
    }
    return result;
}
bool host_set_pipeline(ID3D12GraphicsCommandList *list, ID3D12PipelineState *state);
bool faults_when_set(ID3D12Device *device, ID3D12PipelineState *state,
                     ID3D12RootSignature *signature, bool graphics = false);
HRESULT STDMETHODCALLTYPE create_graphics_pipeline(ID3D12Device *self,
                                                   const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
                                                   REFIID iid, void **state);
HRESULT STDMETHODCALLTYPE register_page_pool(ID3D12Device *, std::uint64_t address, UINT,
                                             HANDLE *handle);
bool ends_host_driver(const D3D12_SHADER_BYTECODE &code);
bool from_bvh_builder(void *caller);
extern thread_local bool bvh_pipeline;
bool console_driver_program(const D3D12_SHADER_BYTECODE &code);
bool host_set_pipeline(ID3D12GraphicsCommandList *list, ID3D12PipelineState *state);
bool host_set_table(ID3D12GraphicsCommandList *list, UINT parameter,
                    D3D12_GPU_DESCRIPTOR_HANDLE table);
bool faults_when_set(ID3D12Device *device, ID3D12PipelineState *state,
                     ID3D12RootSignature *signature, bool graphics);
HRESULT STDMETHODCALLTYPE create_compute_pipeline(ID3D12Device *self,
                                                  const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc,
                                                  REFIID iid, void **state);
void lost_check(const char *kind, std::size_t index, void *from, void *object = nullptr);
void STDMETHODCALLTYPE execute_command_lists(ID3D12CommandQueue *self, UINT count,
                                             ID3D12CommandList *const *lists);
HRESULT STDMETHODCALLTYPE ignored_queue_method(void *);
HRESULT STDMETHODCALLTYPE signal_x(ID3D12CommandQueue *self, ID3D12Fence *fence, UINT64 value,
                                   UINT);
inline constexpr std::size_t host_queue_slots = 19, queue_slots = 48;
HRESULT STDMETHODCALLTYPE create_compute_pipeline_x(ID3D12Device *self,
                                                    const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc,
                                                    void *, void *, REFIID iid, void **state);
struct QueueProxy {
    Slot *vtable;
    ID3D12CommandQueue *host;
    std::atomic<ULONG> references;
    D3D12_COMMAND_LIST_TYPE title_type = D3D12_COMMAND_LIST_TYPE_DIRECT;
};
ID3D12CommandQueue *queue_host(void *self);
HRESULT STDMETHODCALLTYPE queue_query(void *self, REFIID iid, void **object);
ULONG STDMETHODCALLTYPE queue_add_ref(void *self);
void note_queue_wait(ID3D12CommandQueue *queue, ID3D12Fence *fence, UINT64 value);
void forget_queue(ID3D12CommandQueue *queue);
ULONG STDMETHODCALLTYPE queue_release(void *self);
HRESULT STDMETHODCALLTYPE queue_wait(void *self, ID3D12Fence *fence, UINT64 value);
void STDMETHODCALLTYPE queue_execute(void *self, UINT count, ID3D12CommandList *const *lists);
HRESULT STDMETHODCALLTYPE queue_signal_x(void *self, ID3D12Fence *fence, UINT64 value, UINT);
D3D12_COMMAND_QUEUE_DESC *STDMETHODCALLTYPE queue_get_desc(void *self,
                                                           D3D12_COMMAND_QUEUE_DESC *desc);
struct PageRun {
    UINT kind, start, count;
};
struct PageBatch {
    std::uint64_t destination;
    UINT count;
    const PageRun *runs;
};
HRESULT STDMETHODCALLTYPE queue_copy_page_mappings(void *, UINT count, const PageBatch *batches,
                                                   std::uint64_t pool, UINT pool_pages, UINT);
HRESULT STDMETHODCALLTYPE queue_present_x(void *self, UINT planes, const void *plane_parameters,
                                          const void *present_parameters);
extern std::array<Slot, 48> queue_vtable;
bool is_object(std::uint64_t address);
extern std::array<Slot, 48> layout_queue_vtable;
D3D12_COMMAND_LIST_TYPE host_list_type(UINT type);
void remember_copy_queue(ID3D12CommandQueue *queue);
void *make_queue_proxy(ID3D12CommandQueue *host, D3D12_COMMAND_LIST_TYPE title_type);
HRESULT STDMETHODCALLTYPE create_command_queue(ID3D12Device *self,
                                               const D3D12_COMMAND_QUEUE_DESC *desc, REFIID iid,
                                               void **queue);
HRESULT STDMETHODCALLTYPE create_command_queue_x(ID3D12Device *self, const UINT *desc, REFIID iid,
                                                 void **queue);
void host_rules(const D3D12_HEAP_PROPERTIES *heap, D3D12_RESOURCE_FLAGS &flags,
                D3D12_RESOURCE_STATES &state);
HRESULT STDMETHODCALLTYPE create_committed_resource(
    ID3D12Device *self, const D3D12_HEAP_PROPERTIES *heap, D3D12_HEAP_FLAGS flags,
    const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE *clear,
    REFIID iid, void **resource);
HRESULT STDMETHODCALLTYPE create_committed_resource_x(
    ID3D12Device *self, const D3D12_HEAP_PROPERTIES *heap, D3D12_HEAP_FLAGS flags, const void *desc,
    D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE *clear, REFIID iid, void **resource);
extern std::atomic<ID3D12InfoQueue *> debug_messages;
void report_messages();
struct ListProxy {
    Slot *vtable;
    std::uint8_t fields[0x600 - sizeof(Slot *)];
    ID3D12GraphicsCommandList *host;
    std::atomic<ULONG> references;
    ID3D12Resource *target = nullptr; // bound last, for XV_D3D_PROBE's draw counts
    const void *graphics_root = nullptr, *compute_root = nullptr;
    ID3D12DescriptorHeap *heaps[2]{};  // the host's, as bound: views, then samplers
    UINT topology = 0;                 // as the title set it, the console's own included
    D3D12_INDEX_BUFFER_VIEW indices{}; // the title's, to put back after a quad draw
    std::uint64_t title_index_address = 0;
    ID3D12PipelineState *pipeline = nullptr; // set last, the host's
    // what the host's list has for `pipeline`: the same made for the samples of the targets
    // bound (`target_samples`, 0 where that is not known), see d3d12_x_samples.cpp
    ID3D12PipelineState *drawn = nullptr;
    UINT target_samples = 0;
    // the title's pipeline set last has none of the host's: what it draws or computes is left out
    bool no_pipeline = false;
    // The title's root arguments for drawing, by parameter, kept so that they can be set
    // again: a draw with a pipeline that reads the heap itself (HeapUses) puts a root
    // signature of ours on the host's list, which takes none of them.
    struct RootArgument {
        int kind = 0; // 1 table, 2 constant buffer, 3 shader resource, 4 unordered access,
                      // 5 constants
        std::uint64_t value = 0;
        std::vector<std::uint32_t> words;
    };
    std::vector<RootArgument> graphics_arguments, compute_arguments;
    std::shared_ptr<const HeapUses> heap_uses; // of `pipeline`
    bool ours_bound = false;                   // the host's list has heap_signature
    bool compute_ours_bound = false;           // and for computing
    D3D12_VERTEX_BUFFER_VIEW vertices{};       // XV_D3D_LOST: the title's first stream, set last
    UINT vertex_calls = 0;
    bool legacy_barriers = false; // Barrier as on a host without enhanced barriers
    bool waits_memory = false;    // it has a Wait32BitValueX or Wait64BitValueX
    struct MemoryWait {
        std::uint64_t address = 0, value = 0;
    };
    std::vector<MemoryWait> memory_waits;
    std::vector<std::uint64_t> memory_writes;
    // the host's driver faulted on what it was given: the list is not executed, as the host
    // drops the device for it
    bool broken = false;
    // what it does to memory by address, in order, done when a queue is given it (when_run)
    std::vector<std::function<void()>> on_memory;
    // XV_D3D_DRED: the markers of the pipelines it was given (mark_pipeline), of each of its
    // last recordings, as a list may be recorded again while the GPU still runs the last one
    std::deque<std::vector<std::wstring>> marks;
    bool clamp_ring_used = false; // the ring of bounded indirect records moved out of common
    UINT title_type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    // a bundle's calls since its last Reset, as store_indirect_bundle writes them out
    std::vector<std::uint64_t> recorded;
    ID3D12Fence *inflight_fence = nullptr;
    UINT64 inflight_value = 0;
    ID3D12CommandAllocator *private_allocator = nullptr;
    bool is_dma = false;
    RootArgument &argument(UINT parameter, bool compute = false) {
        auto &arguments = compute ? compute_arguments : graphics_arguments;
        if (arguments.size() <= parameter)
            arguments.resize(std::min<std::size_t>(parameter, 63) + 1);
        return arguments[std::min<std::size_t>(parameter, 63)];
    }
};
extern std::mutex proxy_mutex;
extern std::set<const void *> list_proxies;
// the samples of what a target or depth view of the host's is a view of, and a view copied
void note_view_samples(std::uint64_t host_view, ID3D12Resource *resource);
void copy_view_samples(std::uint64_t to_host_view, std::uint64_t from_host_view);
// `state` as the host takes it for targets of `samples`: itself, or the same made for them
ID3D12PipelineState *pipeline_for_samples(ID3D12PipelineState *state, UINT samples);
// the list's targets were set, the first of them (or the depth, with none) this view
void bind_targets(ListProxy *list, std::uint64_t first_host_view);
void mark_pipeline(ListProxy *list, ID3D12PipelineState *state);
void STDMETHODCALLTYPE ignored_list_marker(void *, UINT, const void *, UINT);
std::wstring marked_pipeline(const void *host, const D3D12_AUTO_BREADCRUMB_OP *history, UINT count,
                             UINT done);
ID3D12CommandList *host_list(void *list);
using List = ID3D12GraphicsCommandList;
List *host_of(void *self);
inline constexpr std::size_t host_list_slots = 60, list_slots = 160, unmapped = ~std::size_t{0};
extern std::array<std::size_t, list_slots> list_map;
void map_list_slots();
HRESULT STDMETHODCALLTYPE list_query(void *self, REFIID iid, void **object);
ULONG STDMETHODCALLTYPE list_add_ref(void *self);
ULONG STDMETHODCALLTYPE list_release(void *self);
void lost_check(const char *kind, std::size_t index, void *from, void *object);
HRESULT STDMETHODCALLTYPE close_list(void *self);
D3D12_RESOURCE_STATES host_state(D3D12_RESOURCE_STATES state);
extern std::mutex state_mutex;
extern std::map<ID3D12Resource *, D3D12_RESOURCE_STATES> target_states;
void STDMETHODCALLTYPE resource_barrier(void *self, UINT count,
                                        const D3D12_RESOURCE_BARRIER *barriers);
void remember_state(ID3D12Resource *resource, D3D12_RESOURCE_STATES state);
bool host_has_enhanced_barriers(List *host);
inline constexpr auto known_sync = static_cast<D3D12_BARRIER_SYNC>(0x81f0ffff);
inline constexpr auto known_access = static_cast<D3D12_BARRIER_ACCESS>(0x807fffff);
std::vector<UINT> range_subresources(ID3D12Resource *resource,
                                     const D3D12_BARRIER_SUBRESOURCE_RANGE &range);
void STDMETHODCALLTYPE enhanced_barriers(void *self, UINT32 count,
                                         const D3D12_BARRIER_GROUP *groups);
struct Staging {
    ID3D12Resource *buffer;
    ULONGLONG made;
};
extern std::mutex staging_mutex;
extern std::deque<Staging> staging;
struct DecodedFeedback {
    ID3D12Resource *texture;
    UINT64 width;
    UINT height;
};
extern std::mutex decoded_feedback_mutex;
extern std::map<ID3D12Resource *, DecodedFeedback> decoded_feedback;
bool copy_feedback_map(void *self, List *host, const D3D12_TEXTURE_COPY_LOCATION *target,
                       const D3D12_TEXTURE_COPY_LOCATION *source);
bool foreign_footprint(const D3D12_TEXTURE_COPY_LOCATION *footprint,
                       const D3D12_TEXTURE_COPY_LOCATION *texture);
void STDMETHODCALLTYPE copy_texture_region(void *self, const D3D12_TEXTURE_COPY_LOCATION *target,
                                           UINT x, UINT y, UINT z,
                                           const D3D12_TEXTURE_COPY_LOCATION *source,
                                           const D3D12_BOX *box);
void STDMETHODCALLTYPE copy_texture_region_x(void *self, const D3D12_TEXTURE_COPY_LOCATION *target,
                                             UINT x, UINT y, UINT z,
                                             const D3D12_TEXTURE_COPY_LOCATION *source,
                                             const D3D12_BOX *box, UINT);
void STDMETHODCALLTYPE execute_bundle(void *self, ID3D12GraphicsCommandList *bundle);
void trace_handle(const char *method, Handle handle);
void STDMETHODCALLTYPE set_descriptor_heaps(void *self, UINT count,
                                            ID3D12DescriptorHeap *const *heaps);
void bind_heap_of(void *self, std::uint64_t handle);
HRESULT STDMETHODCALLTYPE reset_list(void *self, ID3D12CommandAllocator *allocator,
                                     ID3D12PipelineState *state);
UINT visible_slot(ListProxy *list, const ShadowHeap &heap, std::uint64_t index, UINT span);
D3D12_GPU_DESCRIPTOR_HANDLE host_gpu(ListProxy *list, D3D12_GPU_DESCRIPTOR_HANDLE handle,
                                     UINT span = 1);
UINT table_span(const void *signature, UINT parameter);
void STDMETHODCALLTYPE set_compute_root_signature(void *self, ID3D12RootSignature *signature);
void STDMETHODCALLTYPE set_graphics_root_signature(void *self, ID3D12RootSignature *signature);
void STDMETHODCALLTYPE set_compute_root_table(void *self, UINT parameter,
                                              D3D12_GPU_DESCRIPTOR_HANDLE table);
void STDMETHODCALLTYPE set_graphics_root_table(void *self, UINT parameter,
                                               D3D12_GPU_DESCRIPTOR_HANDLE table);
void keep_constants(ListProxy *list, bool compute, UINT parameter, UINT count, const void *data,
                    UINT offset);
void host_constants(ListProxy *list, bool compute, UINT parameter, UINT count, const void *data,
                    UINT offset, void *from);
void STDMETHODCALLTYPE set_graphics_root_constant(void *self, UINT parameter, UINT value,
                                                  UINT offset);
void STDMETHODCALLTYPE set_graphics_root_constants(void *self, UINT parameter, UINT count,
                                                   const void *data, UINT offset);
void STDMETHODCALLTYPE set_compute_root_constant(void *self, UINT parameter, UINT value,
                                                 UINT offset);
void STDMETHODCALLTYPE set_compute_root_constants(void *self, UINT parameter, UINT count,
                                                  const void *data, UINT offset);
void STDMETHODCALLTYPE set_graphics_root_cbv(void *self, UINT index, std::uint64_t address);
void STDMETHODCALLTYPE set_graphics_root_srv(void *self, UINT index, std::uint64_t address);
void STDMETHODCALLTYPE set_graphics_root_uav(void *self, UINT index, std::uint64_t address);
void STDMETHODCALLTYPE set_compute_root_cbv(void *self, UINT index, std::uint64_t address);
void STDMETHODCALLTYPE set_compute_root_srv(void *self, UINT index, std::uint64_t address);
void STDMETHODCALLTYPE set_compute_root_uav(void *self, UINT index, std::uint64_t address);
void title_compute_back(ListProxy *list);
void prepare_dispatch(ListProxy *list);
void prepare_draw(ListProxy *list);
extern std::mutex draw_mutex;
extern std::map<ID3D12Resource *, std::uint64_t> draws_into;
void capture_call(void *self, const char *method, UINT count, UINT instances, UINT first, INT base);
void count_draw(void *self);
inline constexpr UINT rectangle_list = 17, quad_list = 19;
void STDMETHODCALLTYPE set_topology(void *self, UINT topology);
D3D12_INDEX_BUFFER_VIEW quad_indices(UINT quads);
bool host_set_pipeline(ID3D12GraphicsCommandList *list, ID3D12PipelineState *state);
bool host_set_table(ID3D12GraphicsCommandList *list, UINT parameter,
                    D3D12_GPU_DESCRIPTOR_HANDLE table);
void STDMETHODCALLTYPE set_pipeline_state(void *self, ID3D12PipelineState *state);
void lost_draw(void *self, const char *method, UINT count);
bool skipped_work(char kind);
void STDMETHODCALLTYPE draw_instanced(void *self, UINT vertices, UINT instances, UINT first,
                                      UINT first_instance);
void STDMETHODCALLTYPE draw_indexed_instanced(void *self, UINT indices, UINT instances, UINT first,
                                              INT base, UINT first_instance);
void trace_address(const char *method, std::uint64_t address);
std::uint64_t within_buffer(std::uint64_t address, std::uint64_t bytes);
std::uint64_t geometry_address(const char *what, std::uint64_t address, UINT &bytes);
void STDMETHODCALLTYPE set_vertex_buffers(void *self, UINT start, UINT count,
                                          const D3D12_VERTEX_BUFFER_VIEW *views);
void STDMETHODCALLTYPE set_index_buffer(void *self, const D3D12_INDEX_BUFFER_VIEW *view);
inline constexpr std::uint64_t most_copied = 64 << 10;
void copy_title_memory(void *to, const void *from, std::size_t bytes);
std::uint64_t ring_copy(const void *source, std::uint64_t bytes, std::uint64_t most,
                        std::uint64_t align, ID3D12Resource **buffer, std::uint64_t *offset);
std::uint64_t unseen_root_address(bool written);
std::uint64_t root_address(std::uint64_t address);
std::uint32_t root_view_limit(std::uint64_t address);
std::uint64_t root_uav_address(std::uint64_t address);
std::uint64_t root_constants(std::uint64_t address);
void STDMETHODCALLTYPE set_graphics_root_cbv(void *self, UINT index, std::uint64_t address);
void STDMETHODCALLTYPE set_compute_root_cbv(void *self, UINT index, std::uint64_t address);
void STDMETHODCALLTYPE set_compute_root_srv(void *self, UINT index, std::uint64_t address);
void STDMETHODCALLTYPE set_graphics_root_srv(void *self, UINT index, std::uint64_t address);
void STDMETHODCALLTYPE set_compute_root_uav(void *self, UINT index, std::uint64_t address);
void STDMETHODCALLTYPE dispatch(void *self, UINT x, UINT y, UINT z);
void STDMETHODCALLTYPE dispatch_x(void *self, UINT x, UINT y, UINT z, UINT);
void STDMETHODCALLTYPE set_graphics_root_uav(void *self, UINT index, std::uint64_t address);
void STDMETHODCALLTYPE so_set_targets(void *self, UINT start, UINT count,
                                      const D3D12_STREAM_OUTPUT_BUFFER_VIEW *views);
void STDMETHODCALLTYPE set_viewports(void *self, UINT count, const D3D12_VIEWPORT *viewports);
void STDMETHODCALLTYPE set_scissors(void *self, UINT count, const D3D12_RECT *rects);
void STDMETHODCALLTYPE om_set_render_targets(void *self, UINT count, const Handle *targets,
                                             BOOL single, const Handle *depth);
void STDMETHODCALLTYPE clear_depth_stencil(void *self, Handle view, D3D12_CLEAR_FLAGS flags,
                                           FLOAT depth, UINT8 stencil, UINT count,
                                           const D3D12_RECT *rects);
void STDMETHODCALLTYPE clear_render_target(void *self, Handle view, const FLOAT *color, UINT count,
                                           const D3D12_RECT *rects);
extern std::mutex feedback_mutex;
extern std::map<ID3D12Resource *, ID3D12Resource *> feedback_texture;
struct FeedbackViews {
    ID3D12DescriptorHeap *heap = nullptr;
    UINT stride = 0, next = 0;
};
inline FeedbackViews feedback_views{};
Handle feedback_clear_view(List *host, Handle view, ID3D12Resource *map);
inline constexpr char uav_clear_source[] = R"(
cbuffer C : register(b0) { uint count; uint v0; uint v1; uint v2; uint v3; uint stride; };
RWByteAddressBuffer dst : register(u0);
[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
    for (uint i = id.x; i < count; i += stride) {
        uint lane = i & 3u;
        uint v = lane == 0u ? v0 : lane == 1u ? v1 : lane == 2u ? v2 : v3;
        dst.Store(i * 4u, v);
    }
}
)";
struct UavClearer {
    ID3D12RootSignature *signature = nullptr;
    ID3D12PipelineState *pipeline = nullptr;
    bool tried = false;
};
extern std::mutex uav_clearer_mutex;
extern UavClearer uav_clearer;
bool make_uav_clearer(ID3D12Device *device);
bool clear_promoted_raw_uav(void *self, D3D12_GPU_DESCRIPTOR_HANDLE gpu, Handle hcpu,
                            ID3D12Resource *resource, const UINT values[4], UINT rect_count);
void STDMETHODCALLTYPE clear_uav_uint(void *self, D3D12_GPU_DESCRIPTOR_HANDLE gpu, Handle cpu,
                                      ID3D12Resource *resource, const UINT *values, UINT count,
                                      const D3D12_RECT *rects);
void STDMETHODCALLTYPE clear_uav_float(void *self, D3D12_GPU_DESCRIPTOR_HANDLE gpu, Handle cpu,
                                       ID3D12Resource *resource, const FLOAT *values, UINT count,
                                       const D3D12_RECT *rects);
void STDMETHODCALLTYPE ignored_list_method(void *);
void STDMETHODCALLTYPE flush_pipeline_x(void *self, UINT, std::uint64_t, std::uint64_t);
UINT STDMETHODCALLTYPE list_get_type(void *self);
extern std::array<Slot, list_slots> list_vtable;
extern std::array<Slot, list_slots> layout_list_vtable;
void STDMETHODCALLTYPE begin_render_pass(void *self, UINT count,
                                         const D3D12_RENDER_PASS_RENDER_TARGET_DESC *targets,
                                         const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *depth,
                                         D3D12_RENDER_PASS_FLAGS flags);
void STDMETHODCALLTYPE dispatch_mesh_x(void *self, UINT groups, UINT64 flags, UINT64 arguments,
                                       UINT64 payload);
std::uint32_t argument_kinds(const void *signature);
struct RecordLayout {
    UINT stride, kind, at; // the record's bytes, its draw's or dispatch's type and place
};
bool record_layout(const void *signature, RecordLayout &layout);
inline constexpr char clamp_source[] = R"(
cbuffer C : register(b0) { uint records; uint stride; uint at; uint kind; uint counted; };
ByteAddressBuffer src : register(t0);
ByteAddressBuffer cnt : register(t1);
RWByteAddressBuffer dst : register(u0);
[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint r = id.x;
    if (r >= records) return;
    uint n = counted != 0 ? min(records, cnt.Load(0)) : records;
    uint base = r * stride;
    for (uint w = 0; w < stride; w += 4) dst.Store(base + w, src.Load(base + w));
    if (r >= n) return;
    uint b = base + at;
    if (kind == 0 || kind == 1) {
        uint v = src.Load(b), i = src.Load(b + 4);
        if (v > (1u << 23) || i > (1u << 20) || (v != 0 && i > (1u << 26) / v)) {
            dst.Store(b, 0u); dst.Store(b + 4, 0u);
        }
    } else if (kind == 2 || kind == 10) {
        uint x = src.Load(b), y = src.Load(b + 4), z = src.Load(b + 8);
        if (kind == 10 && x != 0u) {
            if (y == 0u) { y = 1u; dst.Store(b + 4, 1u); }
            if (z == 0u) { z = 1u; dst.Store(b + 8, 1u); }
        }
        bool bad = x > (kind == 10 ? 2048u : 65535u) || y > 65535u || z > 65535u;
        if (!bad && kind == 10 && x != 0 && y != 0 && (x * y > 4194304u || z > 4194304u / (x * y)))
            bad = true;
        if (!bad && kind == 2 && x != 0 && y != 0 && (x * y > 16777216u || z > 16777216u / (x * y)))
            bad = true;
        if (bad) { dst.Store(b, 0u); dst.Store(b + 4, 0u); dst.Store(b + 8, 0u); }
    }
}
)";
struct Clamper {
    ID3D12RootSignature *signature = nullptr;
    ID3D12PipelineState *pipeline = nullptr;
    ID3D12Resource *rings[2]{}; // for direct lists, for compute lists
    std::uint64_t next[2]{};
    bool tried = false;
};
extern std::mutex clamper_mutex;
extern Clamper clamper;
inline constexpr std::uint64_t clamp_ring = 64ull << 20;
bool make_clamper(ID3D12Device *device);
void STDMETHODCALLTYPE execute_indirect(void *self, ID3D12CommandSignature *signature, UINT count,
                                        ID3D12Resource *arguments, UINT64 offset,
                                        ID3D12Resource *counts, UINT64 counts_offset);
void STDMETHODCALLTYPE dispatch_mesh(void *self, UINT x, UINT y, UINT z);
void STDMETHODCALLTYPE ray_tracing_method(void *);
bool title_memory(std::uint64_t address, std::uint64_t size, bool write);
void when_run(void *self, std::function<void()> work);
std::uint64_t host_clock();
void STDMETHODCALLTYPE write_64_bottom_of_pipe(void *self, std::uint64_t destination,
                                               std::uint64_t value, UINT, UINT flags);
void STDMETHODCALLTYPE write_32_bottom_of_pipe(void *self, std::uint64_t destination, UINT value,
                                               UINT, UINT);
void STDMETHODCALLTYPE write_64_top_of_pipe(void *self, std::uint64_t destination,
                                            std::uint64_t value, UINT flags);
void STDMETHODCALLTYPE write_32(void *self, std::uint64_t destination, UINT value, UINT);
void STDMETHODCALLTYPE copy_memory(void *self, std::uint64_t destination, std::uint64_t source,
                                   std::uint64_t size, UINT);
void fill_memory(std::uint64_t destination, std::uint64_t size, const void *value,
                 std::size_t width);
void STDMETHODCALLTYPE fill_memory_32(void *self, std::uint64_t destination, std::uint64_t size,
                                      UINT value, UINT);
void STDMETHODCALLTYPE fill_memory_64(void *self, std::uint64_t destination, std::uint64_t size,
                                      std::uint64_t value, UINT);
void STDMETHODCALLTYPE fill_memory_128(void *self, std::uint64_t destination, std::uint64_t size,
                                       const UINT *value, UINT);
void STDMETHODCALLTYPE write_buffer_immediate(
    void *self, UINT count, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *parameters,
    const D3D12_WRITEBUFFERIMMEDIATE_MODE *modes);
void STDMETHODCALLTYPE flush_pipeline_x(void *self, UINT, std::uint64_t, std::uint64_t);
bool barrier_groups(std::uint64_t count, std::uint64_t address);
void *list_memory(std::uint64_t size, std::uint64_t alignment);
void STDMETHODCALLTYPE wait_memory(void *self);
void note_acceleration_structure_address(std::uint64_t guest_va);
bool is_known_acceleration_structure(std::uint64_t guest_va);
std::uint64_t empty_tlas_gpu_va(ID3D12Device *device = nullptr);
std::uint64_t resolve_acceleration_structure_gpu_va(ID3D12Device *device, std::uint64_t guest_va);
void note_default_visible_heap(ID3D12DescriptorHeap *host_heap, D3D12_DESCRIPTOR_HEAP_TYPE type,
                               bool removing = false);
void configure_lists();
extern std::array<Slot, list_slots> checked_list_vtable;
// d3d12_x_indirect_bundle.cpp
extern std::array<Slot, list_slots> recorded_list_vtable;
UINT STDMETHODCALLTYPE indirect_bundle_size(void *self);
HRESULT STDMETHODCALLTYPE store_indirect_bundle(void *self, const std::uint64_t *address,
                                                UINT bytes);
void STDMETHODCALLTYPE execute_indirect_bundle(void *self, ID3D12Resource *buffer,
                                               std::uint64_t offset, UINT bytes);
void note_placed_buffer(ID3D12Resource *buffer, std::uint64_t address);
bool committed_memory(std::uint64_t address, std::uint64_t size);
void *make_list_proxy(List *host, UINT title_type = UINT_MAX);
inline constexpr UINT dma_list_type = 16;
inline constexpr std::size_t dma_slots = 32;
struct DmaProxy : ListProxy {
    ID3D12CommandAllocator *allocator = nullptr;
};
bool title_memory(std::uint64_t address, std::uint64_t size, bool write);
HRESULT STDMETHODCALLTYPE dma_ok(void *);
UINT STDMETHODCALLTYPE dma_type(void *);
HRESULT STDMETHODCALLTYPE dma_device(void *self, REFIID iid, void **device);
HRESULT STDMETHODCALLTYPE dma_reset(void *self, ID3D12CommandAllocator *, ID3D12PipelineState *);
void STDMETHODCALLTYPE dma_copy_buffer(void *self, ID3D12Resource *target, UINT64 target_offset,
                                       ID3D12Resource *source, UINT64 source_offset, UINT64 bytes);
void STDMETHODCALLTYPE dma_copy_texture(void *self, const D3D12_TEXTURE_COPY_LOCATION *target,
                                        UINT x, UINT y, UINT z,
                                        const D3D12_TEXTURE_COPY_LOCATION *source,
                                        const D3D12_BOX *box);
void STDMETHODCALLTYPE dma_copy_resource(void *self, ID3D12Resource *target,
                                         ID3D12Resource *source);
void STDMETHODCALLTYPE dma_last_error(void *self, std::uint64_t target);
void STDMETHODCALLTYPE dma_nothing(void *);
HRESULT make_dma_list(ID3D12Device *device, void **list);
HRESULT STDMETHODCALLTYPE create_command_list(ID3D12Device *self, const UINT *desc,
                                              ID3D12CommandAllocator *allocator,
                                              ID3D12PipelineState *state, REFIID, void **list);
float small_float(std::uint32_t bits, int mantissa, int bias);
std::uint16_t half(float value);
bool convert_row(DXGI_FORMAT format, const std::uint8_t *source, std::uint8_t *target, UINT width);
struct Uploader {
    // the lists take turns, so that a submission waits for the uploads of one some
    // submissions back, which the GPU is past, and not for the last ones
    struct Turn {
        ID3D12CommandAllocator *allocator = nullptr;
        ID3D12GraphicsCommandList *list = nullptr;
        UINT64 value = 0; // the fence's once the GPU is past this turn's uploads
        // the texels, in a buffer kept mapped and grown as needed
        ID3D12Resource *staging = nullptr;
        UINT64 size = 0;
        std::uint8_t *mapped = nullptr;
        std::vector<ID3D12Resource *> textures; // until the GPU is past them
    };
    ID3D12Fence *fence = nullptr;
    UINT64 value = 0;
    std::array<Turn, 4> turns;
    std::size_t next = 0;
};
extern std::mutex uploader_mutex;
void upload_placements_d3d12(ID3D12CommandQueue *queue);
struct QueueOrder {
    ID3D12Fence *fence = nullptr;
    UINT64 submitted = 0; // the fence's value after the last submission
    struct Pending {
        UINT64 after; // the submissions before it
        ID3D12Fence *fence;
        UINT64 value;
    };
    std::deque<Pending> waits;
};
extern std::mutex order_mutex;
extern std::map<ID3D12CommandQueue *, QueueOrder> queue_orders;
UINT64 free_until(QueueOrder &order);
void note_wait(QueueOrder &order, ID3D12Fence *fence, UINT64 value);
void note_queue_wait(ID3D12CommandQueue *queue, ID3D12Fence *fence, UINT64 value);
extern std::set<ID3D12CommandQueue *> copy_queues;
void remember_copy_queue(ID3D12CommandQueue *queue);
bool is_direct_queue(ID3D12CommandQueue *queue);
void forget_queue(ID3D12CommandQueue *queue);
void order_before(ID3D12CommandQueue *queue, UINT count, ID3D12CommandList *const *lists);
void order_after(ID3D12CommandQueue *queue);
void sync_aliased_textures(ID3D12CommandQueue *queue);
void STDMETHODCALLTYPE execute_command_lists(ID3D12CommandQueue *self, UINT count,
                                             ID3D12CommandList *const *lists);
HRESULT STDMETHODCALLTYPE set_allocator_callback_x(void *, void *, void *);
HRESULT STDMETHODCALLTYPE ignored_allocator_method(void *);
HRESULT STDMETHODCALLTYPE create_command_allocator(ID3D12Device *self, UINT type, REFIID iid,
                                                   void **allocator);
struct alignas(64) CompletedValue { // a cache line of its own, which the title watches
    std::atomic<std::uint64_t> value{0};
};
struct FollowedFence {
    std::unique_ptr<CompletedValue> completed = std::make_unique<CompletedValue>();
    std::uint64_t armed = 0; // the value the event is set for
};
extern std::mutex fence_mutex;
extern std::map<ID3D12Fence *, FollowedFence> followed_fences;
extern HANDLE fence_moved;
void copy_completed_value(ID3D12Fence *fence, FollowedFence &followed);
void follow_fences();
D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE fence_gpu_address(ID3D12Fence *self);
HRESULT STDMETHODCALLTYPE signal_fence(ID3D12Fence *self, UINT64 value);
ULONG STDMETHODCALLTYPE release_fence(ID3D12Fence *self);
HRESULT STDMETHODCALLTYPE create_fence(ID3D12Device *self, UINT64 initial, D3D12_FENCE_FLAGS flags,
                                       REFIID iid, void **fence);
HRESULT STDMETHODCALLTYPE create_command_list_desktop(ID3D12Device *self, UINT node,
                                                      D3D12_COMMAND_LIST_TYPE type,
                                                      ID3D12CommandAllocator *allocator,
                                                      ID3D12PipelineState *state, REFIID,
                                                      void **list);
HRESULT STDMETHODCALLTYPE create_command_list_1(ID3D12Device *self, UINT node,
                                                D3D12_COMMAND_LIST_TYPE type,
                                                D3D12_COMMAND_LIST_FLAGS flags, REFIID,
                                                void **list);
D3D12_RESOURCE_DESC host_resource_desc(ID3D12Device *device, const D3D12_RESOURCE_DESC &desc);
HRESULT STDMETHODCALLTYPE create_placed_resource(ID3D12Device *self, ID3D12Heap *heap,
                                                 UINT64 offset, const D3D12_RESOURCE_DESC *desc,
                                                 D3D12_RESOURCE_STATES state,
                                                 const D3D12_CLEAR_VALUE *clear, REFIID iid,
                                                 void **resource);
HRESULT STDMETHODCALLTYPE create_reserved_resource(ID3D12Device *self,
                                                   const D3D12_RESOURCE_DESC *desc,
                                                   D3D12_RESOURCE_STATES state,
                                                   const D3D12_CLEAR_VALUE *clear, REFIID iid,
                                                   void **resource);
HRESULT STDMETHODCALLTYPE create_graphics_pipeline_x(ID3D12Device *self,
                                                     const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
                                                     UINT, const void *, REFIID iid, void **state);
HRESULT STDMETHODCALLTYPE ignored_device_method(void *);
void STDMETHODCALLTYPE gpu_hardware_configuration(void *, std::uint64_t *configuration);
inline constexpr std::size_t host_device_slots = 44, device_slots = 160;
HRESULT STDMETHODCALLTYPE create_committed_resource_2(
    ID3D12Device *self, const D3D12_HEAP_PROPERTIES *heap, D3D12_HEAP_FLAGS flags,
    const D3D12_RESOURCE_DESC1 *desc, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE *clear,
    void *session, REFIID iid, void **resource);
void STDMETHODCALLTYPE create_feedback_view(ID3D12Device *self, ID3D12Resource *target,
                                            ID3D12Resource *feedback,
                                            const D3D12_UNORDERED_ACCESS_VIEW_DESC *,
                                            D3D12_CPU_DESCRIPTOR_HANDLE handle);
void STDMETHODCALLTYPE copyable_footprints(ID3D12Device *self, const D3D12_RESOURCE_DESC *desc,
                                           UINT first, UINT count, UINT64 offset,
                                           D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layouts, UINT *rows,
                                           UINT64 *row_sizes, UINT64 *total);
HRESULT STDMETHODCALLTYPE device_removed_reason(ID3D12Device *self);
HRESULT STDMETHODCALLTYPE create_heap(ID3D12Device *self, const D3D12_HEAP_DESC *desc, REFIID iid,
                                      void **heap);
extern std::mutex argument_kinds_mutex;
extern std::map<const void *, std::uint32_t> argument_kinds_of;
extern std::map<const void *, RecordLayout> record_layout_of;
bool record_layout(const void *signature, RecordLayout &layout);
std::uint32_t argument_kinds(const void *signature);
HRESULT STDMETHODCALLTYPE create_command_signature(ID3D12Device *self,
                                                   const D3D12_COMMAND_SIGNATURE_DESC *desc,
                                                   ID3D12RootSignature *root, REFIID iid,
                                                   void **signature);
inline constexpr std::size_t subobject_sizes[] = {
    16, 24, 24, 24, 24, 24, 24, 40, 336, 8, 48, 56, 24, 8, 8, 40, 8, 16, 8, 24, 8, 64, 32, 24, 24};
std::uint64_t stream_key(const std::vector<std::uint8_t> &stream);
HRESULT STDMETHODCALLTYPE create_pipeline_state(ID3D12Device *self,
                                                const D3D12_PIPELINE_STATE_STREAM_DESC *desc,
                                                REFIID iid, void **state);
struct DeferredPipeline {
    Slot *vtable;
    // the title's SetPipelineState copies 32 bytes from +0x10 of the pipeline into the list
    std::uint8_t packet[0x38]{};
    std::atomic<ULONG> references{1};
    ID3D12Device *device = nullptr;
    int kind = 0; // 0 graphics, 1 compute, 2 a stream
    D3D12_GRAPHICS_PIPELINE_STATE_DESC graphics{};
    D3D12_COMPUTE_PIPELINE_STATE_DESC compute{};
    std::vector<std::uint8_t> stream;
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
    std::deque<std::string> names;
    std::vector<ID3D12RootSignature *> signatures;                         // held until made
    std::vector<std::shared_ptr<const std::vector<std::uint8_t>>> shaders; // likewise
    std::wstring name;
    std::once_flag once;
    ID3D12PipelineState *host = nullptr;
    std::atomic<bool> ready{false};  // `host` is made, or turned down
    std::atomic<bool> queued{false}; // given to the threads that make pipelines
    bool bvh = false;                // made by the ray tracing structures' library
};
bool deferrable(REFIID iid);
extern std::mutex held_mutex;
extern std::map<std::pair<const void *, SIZE_T>, std::weak_ptr<const std::vector<std::uint8_t>>>
    held_shaders;
D3D12_SHADER_BYTECODE hold_shader(DeferredPipeline &pipeline, const D3D12_SHADER_BYTECODE &code);
void hold_signature(DeferredPipeline &pipeline, ID3D12RootSignature *signature);
D3D12_INPUT_LAYOUT_DESC hold_layout(DeferredPipeline &pipeline,
                                    const D3D12_INPUT_LAYOUT_DESC &layout);
void let_go(DeferredPipeline &pipeline);
DeferredPipeline *deferred_of(const void *pipeline);
ID3D12PipelineState *made_pipeline(DeferredPipeline &pipeline);
ID3D12PipelineState *host_pipeline(ID3D12PipelineState *state);
HRESULT STDMETHODCALLTYPE deferred_query(void *self, REFIID iid, void **object);
ULONG STDMETHODCALLTYPE deferred_add_ref(void *self);
ULONG STDMETHODCALLTYPE deferred_release(void *self);
extern std::mutex making_mutex;
extern std::condition_variable to_make_added, pipeline_made;
extern std::deque<DeferredPipeline *> to_make_compute, to_make, to_make_heavy;
void make_pipelines();
void record_pipeline(const DeferredPipeline &pipeline);
ID3D12PipelineState *list_pipeline(ID3D12PipelineState *state);
HRESULT STDMETHODCALLTYPE deferred_get_data(void *, REFGUID, UINT *size, void *);
HRESULT STDMETHODCALLTYPE deferred_set_data(void *, REFGUID, UINT, const void *);
HRESULT STDMETHODCALLTYPE deferred_set_name(void *self, const wchar_t *name);
HRESULT STDMETHODCALLTYPE deferred_get_device(void *self, REFIID iid, void **device);
HRESULT STDMETHODCALLTYPE deferred_cached_blob(void *self, ID3DBlob **blob);
extern std::array<Slot, 24> deferred_vtable;
DeferredPipeline *deferred_of(const void *pipeline);
HRESULT hand_out_deferred(std::unique_ptr<DeferredPipeline> pipeline, REFIID iid, void **state);
HRESULT wrap_ready_pipeline(ID3D12Device *self, ID3D12PipelineState *host, REFIID iid,
                            void **state);
HRESULT STDMETHODCALLTYPE deferred_graphics_pipeline(ID3D12Device *self,
                                                     const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
                                                     REFIID iid, void **state);
HRESULT STDMETHODCALLTYPE deferred_compute_pipeline(ID3D12Device *self,
                                                    const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc,
                                                    REFIID iid, void **state);
HRESULT STDMETHODCALLTYPE deferred_pipeline_state(ID3D12Device *self,
                                                  const D3D12_PIPELINE_STATE_STREAM_DESC *desc,
                                                  REFIID iid, void **state);
inline constexpr char recipe_magic[] = "XVPR";
std::filesystem::path recipe_folder();
struct Recipe {
    std::vector<std::pair<std::uint8_t, std::vector<std::uint8_t>>> parts;
    std::vector<std::uint8_t> desc;
    bool complete = true;
    std::uint64_t signature(const void *signature) {
        if (!signature)
            return 0;
        std::vector<std::uint8_t> blob;
        {
            const std::lock_guard lock(signature_mutex);
            if (const auto found = signature_blobs.find(signature); found != signature_blobs.end())
                blob = found->second;
        }
        complete &= !blob.empty();
        parts.emplace_back(1, std::move(blob));
        return parts.size();
    }
    std::uint64_t shader(const D3D12_SHADER_BYTECODE &code) {
        if (!code.pShaderBytecode)
            return 0;
        const auto *const bytes = static_cast<const std::uint8_t *>(code.pShaderBytecode);
        parts.emplace_back(2, std::vector<std::uint8_t>(bytes, bytes + code.BytecodeLength));
        return parts.size();
    }
    std::uint64_t layout(const D3D12_INPUT_LAYOUT_DESC &layout) {
        if (!layout.NumElements)
            return 0;
        std::vector<std::uint8_t> bytes(4);
        std::memcpy(bytes.data(), &layout.NumElements, 4);
        for (UINT n = 0; n < layout.NumElements; ++n) {
            auto element = layout.pInputElementDescs[n];
            const std::string_view name = element.SemanticName ? element.SemanticName : "";
            bytes.insert(bytes.end(), name.begin(), name.end());
            bytes.push_back(0);
            element.SemanticName = nullptr;
            const auto *const raw = reinterpret_cast<const std::uint8_t *>(&element);
            bytes.insert(bytes.end(), raw, raw + sizeof element);
        }
        parts.emplace_back(3, std::move(bytes));
        return parts.size();
    }
};
void record_pipeline(const DeferredPipeline &pipeline);
HRESULT WINAPI xbox_create_device(void *, const UINT *parameters, REFIID iid, void **device);
bool warm_pipeline(ID3D12Device *device, const std::vector<std::uint8_t> &file);
HRESULT WINAPI xbox_create_device(void *, const UINT *parameters, REFIID iid, void **device);
HRESULT WINAPI succeeded();
HRESULT WINAPI no_debug_interface(REFIID, void **debug);
inline constexpr GUID graphics_unknown{
    0xaceeea63, 0xe0a9, 0x4a1c, {0xbb, 0xec, 0x71, 0xb2, 0xf4, 0x85, 0xf7, 0x58}};
inline constexpr GUID dma_command_list{
    0x30bc77b9, 0x8379, 0x4b25, {0x95, 0xde, 0xb8, 0x58, 0x8c, 0x42, 0x27, 0x5d}};
inline constexpr GUID debug_object_name{
    0x4cca5fd8, 0x921f, 0x42c8, {0x85, 0x66, 0x70, 0xca, 0xf2, 0xa9, 0xb7, 0x41}};
inline constexpr GUID era_d3d12_device{
    0x13f7b9bd, 0x7113, 0x46ff, {0xac, 0x01, 0xb3, 0xe1, 0x09, 0x21, 0xf2, 0x3d}};
inline constexpr GUID era_d3d12_command_queue{
    0xc93c8c3d, 0xbf95, 0x441a, {0xb0, 0xcd, 0x56, 0xea, 0x3c, 0x32, 0x87, 0xf1}};
inline constexpr GUID era_d3d12_descriptor_heap{
    0x3c2922d5, 0xf9eb, 0x41a8, {0x9a, 0x15, 0x9e, 0x70, 0x76, 0x10, 0x98, 0x4a}};
inline constexpr GUID era_d3d12_graphics_command_list{
    0x4d7c95e8, 0xb784, 0x418b, {0x8a, 0x05, 0xa7, 0x0b, 0xd4, 0xc6, 0xfa, 0x55}};
inline constexpr GUID durango_d3d12_device3{
    0x4609acf9, 0xab9d, 0x4392, {0x97, 0x1d, 0xa5, 0xe2, 0x59, 0xca, 0x4d, 0x98}};
inline REFIID host_d3d12_iid(REFIID iid) {
    if (iid == era_d3d12_device)
        return __uuidof(ID3D12Device);
    if (iid == durango_d3d12_device3)
        return __uuidof(ID3D12Device3);
    if (iid == era_d3d12_command_queue)
        return __uuidof(ID3D12CommandQueue);
    if (iid == era_d3d12_descriptor_heap)
        return __uuidof(ID3D12DescriptorHeap);
    if (iid == era_d3d12_graphics_command_list)
        return __uuidof(ID3D12GraphicsCommandList);
    if (iid == graphics_unknown)
        return __uuidof(IUnknown);
    return iid;
}
} // namespace xv::runtime::modules::d3d12x::impl
