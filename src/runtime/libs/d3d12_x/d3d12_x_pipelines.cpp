#include "runtime/libs/d3d12_x/d3d12_x_detail.hpp"

namespace xv::runtime::modules::d3d12x {
namespace impl {
std::mutex kept_mutex;
std::map<const void *, KeptPipeline> kept_pipelines;
HeapUses::Stage heap_stage(const D3D12_SHADER_BYTECODE &code) {
    if (auto *const dev = d3d12_device.load())
        activate_console_heap_shaders(dev);
    HeapUses::Stage stage;
    if (!code.pShaderBytecode)
        return stage;
    const auto layout = modules::shader_heap_layout(
        {static_cast<const std::uint8_t *>(code.pShaderBytecode), code.BytecodeLength});
    for (const auto &entry : layout.entries)
        stage.entries.push_back({entry.type == 3   ? 1
                                 : entry.type == 1 ? 2
                                                   : 5,
                                 entry.reg, entry.count, entry.slot});
    for (const auto &read : layout.reads)
        if (read.type == 3)
            stage.samplers.push_back(read.reg);
        else
            stage.uses.push_back({read.reg, read.place,
                                  static_cast<D3D12_DESCRIPTOR_RANGE_TYPE>(read.type),
                                  read.stride});
    return stage;
}
std::map<const void *, std::shared_ptr<const HeapUses>> heap_pipelines; // under kept_mutex
std::shared_ptr<const HeapUses> heap_uses(const void *pipeline) {
    const std::lock_guard lock(kept_mutex);
    const auto found = heap_pipelines.find(pipeline);
    return found == heap_pipelines.end() ? nullptr : found->second;
}
thread_local bool heap_shaders_refused = false;
bool retry_without_heaps(HRESULT result, bool heaps) {
    if (SUCCEEDED(result) || !heaps || heap_shaders_refused)
        return false;
    static std::atomic<unsigned> refused{0};
    if (const auto count = ++refused; std::has_single_bit(count)) {
        std::fprintf(stderr,
                     "[Runtime] %u pipelines whose shaders read the heaps themselves the host "
                     "turns down (0x%08lx): they are made the title's way%c",
                     count, static_cast<unsigned long>(result), 10);
        std::fflush(stderr);
    }
    return true;
}
bool heap_shaders_wanted(ID3D12Device *device) {
    if (heap_shaders_refused)
        return false;
    // what the host turns down this way is made again the title's way (retry_without_heaps);
    // XV_HEAP_SHADERS=0 keeps every pipeline the title's way
    static const bool on = [] {
        const auto *const text = std::getenv("XV_HEAP_SHADERS");
        return !text || *text != '0';
    }();
    return on && console == Target::scarlett && heap_signature(device);
}
bool heap_layout_known(const D3D12_SHADER_BYTECODE &code) {
    return code.pShaderBytecode && modules::console_only_shader(shader_bytes(code)) &&
           !modules::shader_heap_layout(shader_bytes(code)).entries.empty();
}
bool heap_compute_shader(ID3D12Device *device, const D3D12_SHADER_BYTECODE &code) {
    return heap_shaders_wanted(device) && heap_layout_known(code);
}
std::shared_ptr<const HeapUses> compute_heap_uses(const D3D12_SHADER_BYTECODE &code) {
    auto uses = std::make_shared<HeapUses>();
    uses->stages[0] = heap_stage(code);
    uses->compute = true;
    uses->made = "a container's";
    return uses;
}
ID3D12RootSignature *heap_signature(ID3D12Device *device) {
    static std::once_flag once;
    static ID3D12RootSignature *signature = nullptr;
    std::call_once(once, [&] {
        using Serialize = HRESULT(WINAPI *)(const void *, void **, void **);
        const auto serialize = host_d3d12<Serialize>("D3D12SerializeVersionedRootSignature");
        D3D12_ROOT_PARAMETER1 parameters[6]{};
        for (UINT n = 0; n < 2; ++n) {
            parameters[n].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            parameters[n].Constants = {n, 200, 24};
            parameters[n].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        parameters[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        for (UINT n = 2; n < 5; ++n) {
            parameters[n].Descriptor = {0, 201, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
            parameters[n].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        // b2 of space 200: the last word of the root views' buffers there is to read and to
        // write (fill_user), which shaders keep their offsets within
        parameters[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameters[5].Constants = {2, 200, 2};
        parameters[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        // s0: the one shaders sample with when they make a sampler of words in their code;
        // s1: the same, for a shader that compares with it (a shadow map's)
        D3D12_STATIC_SAMPLER_DESC samplers[2]{};
        for (UINT n = 0; n < 2; ++n) {
            auto &sampler = samplers[n];
            sampler.Filter = n ? D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT
                               : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            sampler.AddressU = sampler.AddressV = sampler.AddressW =
                n ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            sampler.ComparisonFunc =
                n ? D3D12_COMPARISON_FUNC_LESS_EQUAL : D3D12_COMPARISON_FUNC_NEVER;
            sampler.MaxLOD = D3D12_FLOAT32_MAX;
            sampler.ShaderRegister = n;
            sampler.RegisterSpace = 200;
        }
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
        desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        desc.Desc_1_1.NumParameters = 6;
        desc.Desc_1_1.pParameters = parameters;
        desc.Desc_1_1.NumStaticSamplers = 2;
        desc.Desc_1_1.pStaticSamplers = samplers;
        // ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT, CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED and
        // SAMPLER_HEAP_DIRECTLY_INDEXED
        desc.Desc_1_1.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(0x1 | 0x400 | 0x800);
        ID3DBlob *blob = nullptr, *said = nullptr;
        auto result = serialize ? serialize(&desc, reinterpret_cast<void **>(&blob),
                                            reinterpret_cast<void **>(&said))
                                : E_NOTIMPL;
        if (SUCCEEDED(result)) {
            using Create =
                HRESULT(STDMETHODCALLTYPE *)(void *, UINT, const void *, SIZE_T, REFIID, void **);
            result = original<Create>(device, 16)(device, 0, blob->GetBufferPointer(),
                                                  blob->GetBufferSize(), IID_PPV_ARGS(&signature));
            if (SUCCEEDED(result)) {
                const std::lock_guard lock(signature_mutex);
                signature_keys[signature] =
                    bytes_key(blob->GetBufferPointer(), blob->GetBufferSize());
            }
        }
        if (FAILED(result)) {
            std::fprintf(stderr,
                         "[Runtime] no root signature with heaps the shaders index (0x%08lx): "
                         "the pipelines of the title's cache draw nothing%c",
                         static_cast<unsigned long>(result), 10);
            std::fflush(stderr);
        }
        if (blob)
            blob->Release();
        if (said)
            said->Release();
    });
    return signature;
}
std::map<std::uint64_t, std::vector<std::uint8_t>> kept_shaders;
D3D12_SHADER_BYTECODE keep_shader(const D3D12_SHADER_BYTECODE &code) {
    if (!code.pShaderBytecode || !code.BytecodeLength)
        return {};
    const auto *const bytes = static_cast<const std::uint8_t *>(code.pShaderBytecode);
    std::uint64_t hash = 0xcbf29ce484222325ull ^ code.BytecodeLength;
    for (SIZE_T i = 0; i < code.BytecodeLength; ++i)
        hash = (hash ^ bytes[i]) * 0x100000001b3ull;
    auto &kept = kept_shaders[hash];
    if (kept.empty())
        kept.assign(bytes, bytes + code.BytecodeLength);
    return {kept.data(), kept.size()};
}
std::map<const void *, std::string> made_pipelines;
std::atomic<bool> lost_again{false};
void lost_pipeline(const char *how, void *const *pipeline, const void *root) {
    // What is kept of a pipeline that was at this address before is not of this one: a
    // pipeline that computes would be taken for the one that drew (pipeline_for_samples).
    // The pipelines made of it for other sample counts are not let go of, as a list not
    // yet run may draw with one.
    if (pipeline && *pipeline) {
        const std::lock_guard lock(kept_mutex);
        kept_pipelines.erase(*pipeline);
    }
    if (dred_marks() && pipeline && *pipeline) {
        const std::lock_guard lock(kept_mutex);
        pipeline_marks[*pipeline] = shaders_made;
    }
    shaders_made[0] = 0;
    static const bool checking = std::getenv("XV_D3D_LOST") != nullptr;
    if (!checking || !pipeline || !*pipeline)
        return;
    char text[40];
    std::snprintf(text, sizeof text, ", root signature %p", root);
    const std::lock_guard lock(kept_mutex);
    made_pipelines[*pipeline] = std::string(how) + text;
}
void keep_pipeline(const void *pipeline, const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc) {
    const std::lock_guard lock(kept_mutex);
    auto &kept = kept_pipelines[pipeline];
    kept = {};
    kept.desc = desc;
    for (auto *const shader :
         {&kept.desc.VS, &kept.desc.PS, &kept.desc.DS, &kept.desc.HS, &kept.desc.GS})
        *shader = keep_shader(*shader);
    kept.desc.StreamOutput = {};
    kept.desc.CachedPSO = {};
    for (UINT i = 0; i < desc.InputLayout.NumElements && desc.InputLayout.pInputElementDescs; ++i) {
        auto element = desc.InputLayout.pInputElementDescs[i];
        element.SemanticName = kept.names.emplace_back(element.SemanticName).c_str();
        kept.elements.push_back(element);
    }
    kept.desc.InputLayout.pInputElementDescs = kept.elements.data();
    if (kept.desc.pRootSignature)
        kept.desc.pRootSignature->AddRef(); // for as long as it may be derived from
}
HRESULT STDMETHODCALLTYPE create_derived_graphics_pipeline(ID3D12Device *self,
                                                           ID3D12PipelineState *source, UINT count,
                                                           const DerivedState *states, REFIID iid,
                                                           void **state) {
    using Create = HRESULT(STDMETHODCALLTYPE *)(void *, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *,
                                                REFIID, void **);
    if (!source || !state || (count && !states))
        return E_INVALIDARG;
    auto *const orig_source = source;
    source = host_pipeline(source);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc;
    {
        const std::lock_guard lock(kept_mutex);
        const auto found = source ? kept_pipelines.find(source) : kept_pipelines.end();
        if (found == kept_pipelines.end()) {
            auto *const fallback = source ? source : orig_source;
            fallback->AddRef();
            *state = fallback;
            return S_OK;
        }
        desc = found->second.desc;
    }
    for (UINT i = 0; i < count; ++i)
        if (states[i].type == 0)
            desc.DepthStencilState = states[i].depth_stencil;
        else if (states[i].type == 1)
            desc.RasterizerState = states[i].rasterizer;
        else if (states[i].type == 2)
            desc.BlendState = states[i].blend;
        else if (states[i].type == 3)
            desc.SampleMask = states[i].sample_mask;
    ID3D12PipelineState *made_host = nullptr;
    desc.CachedPSO = {};
    const auto pso_key = graphics_pipeline_key(desc);
    HRESULT result = E_FAIL;
    if (pso_key && try_load_graphics_pso_library(self, pso_key, desc, IID_PPV_ARGS(&made_host)) &&
        made_host) {
        result = S_OK;
    } else {
        result =
            with_driver_blob(pso_key, desc.CachedPSO, reinterpret_cast<void **>(&made_host), [&] {
                return original<Create>(self, 10)(self, &desc, IID_PPV_ARGS(&made_host));
            });
        if (SUCCEEDED(result) && made_host && pso_key)
            store_pso_in_library(self, pso_key, made_host);
    }
    if (SUCCEEDED(result) && made_host) {
        void *raw_host = made_host;
        lost_pipeline("derived", &raw_host, desc.pRootSignature);
        keep_pipeline(made_host, desc);
        if (const auto uses = heap_uses(source)) {
            const std::lock_guard lock(kept_mutex);
            heap_pipelines[made_host] = uses;
        }
        return wrap_ready_pipeline(self, made_host, iid, state);
    } else {
        std::fprintf(stderr, "[Runtime] CreateDerivedGraphicsPipelineStateX: 0x%08lx\n",
                     static_cast<unsigned long>(result));
        report_messages();
    }
    return result;
}
bool rectangle_pipeline(D3D12_GRAPHICS_PIPELINE_STATE_DESC &host) {
    if (!host.GS.pShaderBytecode && host.VS.pShaderBytecode) {
        const auto corner = modules::rectangle_shader(
            {static_cast<const std::uint8_t *>(host.VS.pShaderBytecode), host.VS.BytecodeLength});
        if (!corner.empty()) {
            host.GS = {corner.data(), corner.size()};
            host.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            return true;
        }
    }
    return false;
}
void report_half_rectangles() {
    if (static std::atomic<bool> shown{false}; !shown.exchange(true)) {
        std::fprintf(stderr, "[Runtime] a rectangle list is drawn as the triangles of its three "
                             "corners: half of each rectangle is missing\n");
        std::fflush(stderr);
    }
}
PipelineTime pipeline_times[3]; // graphics, compute, stream
std::uint64_t microseconds() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}
thread_local int PipelineClock::depth = 0;
DriverBlobs driver_blobs;
std::filesystem::path driver_blob_path(std::uint64_t key) {
    const auto &folder = shader_cache_directory();
    if (!key || folder.empty())
        return {};
    char name[32];
    std::snprintf(name, sizeof name, "%016llx.pso", static_cast<unsigned long long>(key));
    return folder / "driver" / name;
}
HRESULT call_create_pso(HRESULT (*invoke)(void *), void *context) {
    XV_TRY { return invoke(context); }
    XV_EXCEPT(GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                               : EXCEPTION_CONTINUE_SEARCH) {
        return E_FAIL;
    }
}
namespace {
struct HostPipelineLibrary {
    ID3D12Device *device = nullptr;
    ID3D12PipelineLibrary1 *lib1 = nullptr;
    ID3D12PipelineLibrary *lib = nullptr;
    std::vector<std::uint8_t> backing;
    std::filesystem::path cache_root;
    std::filesystem::path file_path;
    std::size_t unsaved = 0;
    ULONGLONG last_flush = 0;
};
std::mutex pso_lib_mutex;
HostPipelineLibrary active_pso_lib;
std::once_flag pso_lib_exit_hooked;

void flush_pso_lib_locked(bool force) {
    if (!active_pso_lib.lib || active_pso_lib.file_path.empty() || !active_pso_lib.unsaved)
        return;
    const auto now = GetTickCount64();
    if (!force && (active_pso_lib.unsaved < 24 || now - active_pso_lib.last_flush < 3000))
        return;
    const auto sz = active_pso_lib.lib->GetSerializedSize();
    if (!sz)
        return;
    std::vector<char> serialized(sz);
    if (FAILED(active_pso_lib.lib->Serialize(serialized.data(), serialized.size())))
        return;
    std::error_code ec;
    std::filesystem::create_directories(active_pso_lib.file_path.parent_path(), ec);
    auto part = active_pso_lib.file_path;
    part += ".part";
    if (std::ofstream out(part, std::ios::binary); out) {
        out.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
        out.close();
        std::filesystem::rename(part, active_pso_lib.file_path, ec);
        if (!ec) {
            active_pso_lib.unsaved = 0;
            active_pso_lib.last_flush = now;
        }
    }
}

void close_pso_lib_locked() {
    flush_pso_lib_locked(true);
    if (active_pso_lib.lib1)
        active_pso_lib.lib1->Release();
    if (active_pso_lib.lib)
        active_pso_lib.lib->Release();
    active_pso_lib = {};
}

HostPipelineLibrary *ensure_pso_lib_locked(ID3D12Device *device) {
    if (!device)
        return nullptr;
    const auto &cache_dir = shader_cache_directory();
    if (cache_dir.empty())
        return nullptr;
    std::call_once(pso_lib_exit_hooked, [] {
        std::atexit([] {
            const std::lock_guard lock(pso_lib_mutex);
            close_pso_lib_locked();
        });
    });
    if (active_pso_lib.device == device && active_pso_lib.lib &&
        active_pso_lib.cache_root == cache_dir)
        return &active_pso_lib;
    close_pso_lib_locked();

    LUID luid{};
    using GetLuidFn = LUID *(STDMETHODCALLTYPE *)(void *, LUID *);
    original<GetLuidFn>(device, 43)(device, &luid);
    char fname[64];
    std::snprintf(fname, sizeof fname, "pipeline_library_%08lx_%08lx.bin",
                  static_cast<unsigned long>(luid.HighPart), luid.LowPart);
    active_pso_lib.device = device;
    active_pso_lib.cache_root = cache_dir;
    active_pso_lib.file_path = cache_dir / "driver" / fname;
    active_pso_lib.last_flush = GetTickCount64();

    if (std::ifstream in(active_pso_lib.file_path, std::ios::binary | std::ios::ate); in) {
        const auto len = static_cast<std::size_t>(std::max<std::streamoff>(in.tellg(), 0));
        in.seekg(0);
        if (len && len <= (12ull << 20)) {
            active_pso_lib.backing.resize(len);
            if (!in.read(reinterpret_cast<char *>(active_pso_lib.backing.data()),
                         static_cast<std::streamsize>(len)))
                active_pso_lib.backing.clear();
        } else if (len > (12ull << 20)) {
            in.close();
            std::error_code ec;
            std::filesystem::remove(active_pso_lib.file_path, ec);
        }
    }

    using CreateLibFn = HRESULT(STDMETHODCALLTYPE *)(void *, const void *, SIZE_T, REFIID, void **);
    auto *const create_lib = original<CreateLibFn>(device, 44);
    HRESULT hr = E_FAIL;
    if (!active_pso_lib.backing.empty()) {
        auto open_lib = [&] {
            return create_lib(device, active_pso_lib.backing.data(), active_pso_lib.backing.size(),
                              IID_PPV_ARGS(&active_pso_lib.lib));
        };
        hr = call_create_pso(
            +[](void *ctx) { return (*static_cast<decltype(open_lib) *>(ctx))(); }, &open_lib);
        if (FAILED(hr)) {
            active_pso_lib.backing.clear();
            std::error_code ec;
            std::filesystem::remove(active_pso_lib.file_path, ec);
        }
    }
    if (!active_pso_lib.lib)
        hr = create_lib(device, nullptr, 0, IID_PPV_ARGS(&active_pso_lib.lib));
    if (FAILED(hr) || !active_pso_lib.lib) {
        active_pso_lib.lib = nullptr;
        return nullptr;
    }
    active_pso_lib.lib->QueryInterface(IID_PPV_ARGS(&active_pso_lib.lib1));
    return &active_pso_lib;
}

void format_pso_name(std::uint64_t key, wchar_t (&out)[24]) {
    std::swprintf(out, std::size(out), L"%016llx", static_cast<unsigned long long>(key));
}
} // namespace

std::uint64_t graphics_pipeline_key(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc) {
    const auto sig = signature_key(desc.pRootSignature);
    if (!sig || desc.StreamOutput.NumEntries || desc.StreamOutput.NumStrides)
        return 0;
    std::uint64_t key = bytes_key(&sig, sizeof sig);
    for (const auto *sh : {&desc.VS, &desc.PS, &desc.DS, &desc.HS, &desc.GS}) {
        key = bytes_key(&sh->BytecodeLength, sizeof sh->BytecodeLength, key);
        if (sh->pShaderBytecode && sh->BytecodeLength)
            key = bytes_key(sh->pShaderBytecode, sh->BytecodeLength, key);
    }
    key = bytes_key(&desc.BlendState, sizeof desc.BlendState, key);
    key = bytes_key(&desc.SampleMask, sizeof desc.SampleMask, key);
    key = bytes_key(&desc.RasterizerState, sizeof desc.RasterizerState, key);
    key = bytes_key(&desc.DepthStencilState, sizeof desc.DepthStencilState, key);
    key = bytes_key(&desc.InputLayout.NumElements, sizeof desc.InputLayout.NumElements, key);
    for (UINT i = 0; i < desc.InputLayout.NumElements && desc.InputLayout.pInputElementDescs; ++i) {
        auto el = desc.InputLayout.pInputElementDescs[i];
        const char *const sname = el.SemanticName ? el.SemanticName : "";
        key = bytes_key(sname, std::strlen(sname), key);
        el.SemanticName = nullptr;
        key = bytes_key(&el, sizeof el, key);
    }
    key = bytes_key(&desc.IBStripCutValue, sizeof desc.IBStripCutValue, key);
    key = bytes_key(&desc.PrimitiveTopologyType, sizeof desc.PrimitiveTopologyType, key);
    key = bytes_key(&desc.NumRenderTargets, sizeof desc.NumRenderTargets, key);
    key = bytes_key(desc.RTVFormats, sizeof desc.RTVFormats, key);
    key = bytes_key(&desc.DSVFormat, sizeof desc.DSVFormat, key);
    key = bytes_key(&desc.SampleDesc, sizeof desc.SampleDesc, key);
    return key;
}

bool try_load_graphics_pso_library(ID3D12Device *device, std::uint64_t key,
                                   const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc, REFIID iid,
                                   void **state) {
    if (!key || !state)
        return false;
    const std::lock_guard lock(pso_lib_mutex);
    auto *const pl = ensure_pso_lib_locked(device);
    if (!pl || !pl->lib)
        return false;
    wchar_t name[24];
    format_pso_name(key, name);
    auto load = [&] {
        return pl->lib->LoadGraphicsPipeline(name, &desc, host_d3d12_iid(iid), state);
    };
    if (SUCCEEDED(call_create_pso(
            +[](void *ctx) { return (*static_cast<decltype(load) *>(ctx))(); }, &load)) &&
        *state) {
        ++driver_blobs.lib_hits;
        return true;
    }
    return false;
}

bool try_load_compute_pso_library(ID3D12Device *device, std::uint64_t key,
                                  const D3D12_COMPUTE_PIPELINE_STATE_DESC &desc, REFIID iid,
                                  void **state) {
    if (!key || !state)
        return false;
    const std::lock_guard lock(pso_lib_mutex);
    auto *const pl = ensure_pso_lib_locked(device);
    if (!pl || !pl->lib)
        return false;
    wchar_t name[24];
    format_pso_name(key, name);
    auto load = [&] {
        return pl->lib->LoadComputePipeline(name, &desc, host_d3d12_iid(iid), state);
    };
    if (SUCCEEDED(call_create_pso(
            +[](void *ctx) { return (*static_cast<decltype(load) *>(ctx))(); }, &load)) &&
        *state) {
        ++driver_blobs.lib_hits;
        return true;
    }
    return false;
}

bool try_load_stream_pso_library(ID3D12Device *device, std::uint64_t key,
                                 const D3D12_PIPELINE_STATE_STREAM_DESC &desc, REFIID iid,
                                 void **state) {
    if (!key || !state)
        return false;
    const std::lock_guard lock(pso_lib_mutex);
    auto *const pl = ensure_pso_lib_locked(device);
    if (!pl || !pl->lib1)
        return false;
    wchar_t name[24];
    format_pso_name(key, name);
    auto load = [&] { return pl->lib1->LoadPipeline(name, &desc, host_d3d12_iid(iid), state); };
    if (SUCCEEDED(call_create_pso(
            +[](void *ctx) { return (*static_cast<decltype(load) *>(ctx))(); }, &load)) &&
        *state) {
        ++driver_blobs.lib_hits;
        return true;
    }
    return false;
}

void store_pso_in_library(ID3D12Device *device, std::uint64_t key, void *state) {
    if (!key || !state)
        return;
    ID3D12PipelineState *pso = nullptr;
    if (FAILED(static_cast<IUnknown *>(state)->QueryInterface(IID_PPV_ARGS(&pso))) || !pso)
        return;
    {
        const std::lock_guard lock(pso_lib_mutex);
        if (auto *const pl = ensure_pso_lib_locked(device);
            pl && pl->lib && pl->lib->GetSerializedSize() < (12ull << 20)) {
            wchar_t name[24];
            format_pso_name(key, name);
            if (SUCCEEDED(pl->lib->StorePipeline(name, pso))) {
                ++pl->unsaved;
                ++driver_blobs.lib_stored;
                flush_pso_lib_locked(false);
            }
        }
    }
    pso->Release();
}
HRESULT STDMETHODCALLTYPE create_graphics_pipeline(ID3D12Device *self,
                                                   const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
                                                   REFIID iid, void **state) {
    using Create = HRESULT(STDMETHODCALLTYPE *)(void *, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *,
                                                REFIID, void **);
    const PipelineClock clock{0};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC host{};
    ID3D12RootSignature *from_shader = nullptr;
    std::shared_ptr<const HeapUses> uses;
    bool tried_heaps = false;
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
    std::vector<modules::PackedInput> packed;
    if (desc) {
        host = *desc;
        for (auto *code : {&host.VS, &host.PS, &host.DS, &host.HS, &host.GS})
            without_console_opcodes(*code);
        host.CachedPSO = {};
        host.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
        host.DSVFormat = host_format(host.DSVFormat);
        for (auto &target : host.RTVFormats)
            target = target_format(target);
        // The console's R10G10B10_SNORM_A2_UNORM (189), what packed normals are in, is no
        // vertex format of the host's: its bits are read unsigned there, and a vertex shader
        // made here makes them signed again
        if (host.InputLayout.pInputElementDescs) {
            elements.assign(host.InputLayout.pInputElementDescs,
                            host.InputLayout.pInputElementDescs + host.InputLayout.NumElements);
            for (auto &element : elements)
                if (element.Format == XBOX_DXGI_FORMAT_R10G10B10_SNORM_A2_UNORM) {
                    element.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
                    if (element.SemanticName)
                        packed.push_back({element.SemanticName, element.SemanticIndex});
                }
            host.InputLayout.pInputElementDescs = elements.data();
        }
        host.PrimitiveTopologyType = host_topology_type(host.PrimitiveTopologyType);
        // the formats it draws to, the host's (see host_format)
        for (auto &format : host.RTVFormats)
            format = host_format(self, format, FormatUse::target_view);
        host.DSVFormat = host_format(self, host.DSVFormat, FormatUse::depth_view);
        const auto geometry = host.PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                                  ? modules::ShaderStage::geometry_points
                              : host.PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                                  ? modules::ShaderStage::geometry_lines
                                  : modules::ShaderStage::geometry_triangles;
        const bool simple = desc->PrimitiveTopologyType != rectangle_type &&
                            !host.GS.pShaderBytecode && !host.HS.pShaderBytecode &&
                            !host.DS.pShaderBytecode;
        // On the Series console the two are translated to read the heaps themselves, and
        // the pipeline is under a root signature of ours (see HeapUses), with
        // XV_HEAP_SHADERS=1; else the title's signature and its ranges are kept.
        const bool heaps = simple && heap_shaders_wanted(self) && host.VS.pShaderBytecode &&
                           host.PS.pShaderBytecode && heap_layout_known(host.VS) &&
                           heap_layout_known(host.PS);
        tried_heaps = heaps;
        modules::use_heap_shaders(heaps);
        const bool pair =
            host_graphics_pair(self, host.VS, host.PS, simple, packed, host.pRootSignature);
        modules::use_heap_shaders(false);
        if (heaps && pair) {
            auto reads = std::make_shared<HeapUses>();
            reads->stages[0] = heap_stage(desc->VS);
            reads->stages[1] = heap_stage(desc->PS);
            reads->made = "a container's";
            uses = std::move(reads);
            host.pRootSignature = heap_signature(self);
        }
        const bool made = host_bytecode(geometry, host.GS) || pair;
        if (made && !host.pRootSignature)
            host.pRootSignature = from_shader =
                shader_root_signature(self, true, {desc->VS, desc->PS, desc->GS});
    }
    const bool rectangles = desc && desc->PrimitiveTopologyType == rectangle_type;
    const auto cull = host.RasterizerState.CullMode;
    const bool cornered = rectangles && rectangle_pipeline(host);
    HRESULT result = E_FAIL;
    const auto pso_key = desc ? graphics_pipeline_key(host) : 0;
    bool loaded_from_lib = false;
    {
        const HostClock timed{0};
        if (pso_key && try_load_graphics_pso_library(self, pso_key, host, iid, state)) {
            result = S_OK;
            loaded_from_lib = true;
        } else {
            result = with_driver_blob(pso_key, host.CachedPSO, state, [&] {
                return original<Create>(self, 10)(self, desc ? &host : nullptr, host_d3d12_iid(iid),
                                                  state);
            });
        }
    }
    // the host's compiler may lay the shader's inputs out another way than the title's
    // vertex shader its outputs: the pipeline is then made without it
    if (FAILED(result) && cornered) {
        host.GS = {};
        host.RasterizerState.CullMode = cull;
        result = original<Create>(self, 10)(self, &host, iid, state);
    }
    if (rectangles && (!cornered || !host.GS.pShaderBytecode))
        report_half_rectangles();
    if (retry_without_heaps(result, tried_heaps)) {
        if (from_shader)
            from_shader->Release();
        heap_shaders_refused = true;
        result = create_graphics_pipeline(self, desc, iid, state);
        heap_shaders_refused = false;
        return result;
    }
    bool standin_used = false;
    if (!loaded_from_lib && SUCCEEDED(result) && state && *state && desc &&
        faults_when_set(self, static_cast<ID3D12PipelineState *>(*state), host.pRootSignature,
                        true)) {
        const auto vs = modules::empty_vertex_shader();
        const auto ps = modules::empty_pixel_shader();
        if (!vs.empty() && (!host.PS.pShaderBytecode || !ps.empty())) {
            static_cast<IUnknown *>(*state)->Release();
            *state = nullptr;
            host.VS = {vs.data(), vs.size()};
            if (host.PS.pShaderBytecode)
                host.PS = {ps.data(), ps.size()};
            host.GS = {};
            host.HS = {};
            host.DS = {};
            host.InputLayout = {};
            uses.reset();
            standin_used = true;
            result = original<Create>(self, 10)(self, &host, host_d3d12_iid(iid), state);
        }
    }
    if (!loaded_from_lib && !standin_used && SUCCEEDED(result) && state && *state && pso_key)
        store_pso_in_library(self, pso_key, *state);
    if (SUCCEEDED(result) && state)
        lost_pipeline(from_shader ? "graphics, signature from its shaders" : "graphics", state,
                      host.pRootSignature);
    if (SUCCEEDED(result) && desc && state && *state)
        keep_pipeline(*state, host);
    if (SUCCEEDED(result) && state && *state && uses) {
        const std::lock_guard lock(kept_mutex);
        heap_pipelines[*state] = uses;
    }
    if (from_shader)
        from_shader->Release();
    if (FAILED(result)) {
        std::fprintf(stderr, "[Runtime] CreateGraphicsPipelineState: 0x%08lx\n",
                     static_cast<unsigned long>(result));
        // the device went before this: what the host knows of why
        if (static std::atomic<bool> told{false};
            result == DXGI_ERROR_DEVICE_REMOVED && !told.exchange(true))
            report_failure();
        if (static std::atomic<int> shown{0}; desc && shown++ < 2) {
            describe_shader("vertex", desc->VS);
            describe_shader("pixel", desc->PS);
            const auto bytes = [](const D3D12_SHADER_BYTECODE &code) {
                return std::span<const std::uint8_t>(
                    static_cast<const std::uint8_t *>(code.pShaderBytecode), code.BytecodeLength);
            };
            std::fprintf(stderr, "[Runtime]   vertex %s\n[Runtime]   pixel %s\n",
                         modules::shader_signature(bytes(desc->VS)).c_str(),
                         modules::shader_signature(bytes(desc->PS)).c_str());
            if (desc->GS.pShaderBytecode)
                std::fprintf(stderr, "[Runtime]   geometry %s\n",
                             modules::shader_signature(bytes(desc->GS)).c_str());
            std::fprintf(stderr,
                         "[Runtime]   topology %d, %u targets of format %d, depth %d, "
                         "samples %u, layout:",
                         host.PrimitiveTopologyType, host.NumRenderTargets, host.RTVFormats[0],
                         host.DSVFormat, host.SampleDesc.Count);
            for (UINT i = 0; i < host.InputLayout.NumElements; ++i)
                std::fprintf(stderr, " %s%u/%d",
                             host.InputLayout.pInputElementDescs[i].SemanticName,
                             host.InputLayout.pInputElementDescs[i].SemanticIndex,
                             host.InputLayout.pInputElementDescs[i].Format);
            std::fprintf(stderr, "\n");
            describe_shader("geometry", desc->GS);
            describe_shader("hull", desc->HS);
            describe_shader("domain", desc->DS);
        }
        report_messages();
    }
    return result;
}
HRESULT STDMETHODCALLTYPE register_page_pool(ID3D12Device *, std::uint64_t address, UINT,
                                             HANDLE *handle) {
    if (!handle)
        return E_POINTER;
    *handle = reinterpret_cast<HANDLE>(address);
    return S_OK;
}
bool ends_host_driver(const D3D12_SHADER_BYTECODE &code) {
    static constexpr std::uint8_t digests[][16]{{0x79, 0x8a, 0x9e, 0xfc, 0xf0, 0xc2, 0x44, 0x93,
                                                 0x71, 0xee, 0xde, 0xf4, 0xa4, 0xb8, 0x35, 0xf0}};
    const auto *const bytes = static_cast<const std::uint8_t *>(code.pShaderBytecode);
    if (!bytes || code.BytecodeLength < 20 || std::memcmp(bytes, "DXBC", 4))
        return false;
    for (const auto &digest : digests)
        if (!std::memcmp(bytes + 4, digest, sizeof digest))
            return true;
    return false;
}
bool from_bvh_builder(void *caller) {
    return detail::guest_location(caller).starts_with("xboxbvhbuilder.dll+");
}
thread_local bool bvh_pipeline = false;
bool console_driver_program(const D3D12_SHADER_BYTECODE &code) {
    const auto *const bytes = static_cast<const std::uint8_t *>(code.pShaderBytecode);
    const auto size = code.BytecodeLength;
    if (!bytes || size < 32 || std::memcmp(bytes, "DXBC", 4))
        return false;
    std::uint32_t parts = 0;
    std::memcpy(&parts, bytes + 28, 4);
    for (std::uint32_t n = 0; n < parts && n < 64 && 36 + 4 * n <= size; ++n) {
        std::uint32_t at = 0;
        std::memcpy(&at, bytes + 32 + 4 * n, 4);
        if (std::size_t{at} + 12 <= size && !std::memcmp(bytes + at, "ACCC", 4) &&
            !std::memcmp(bytes + at + 8, "FSPX", 4))
            return true;
    }
    return false;
}
bool faults_when_set(ID3D12Device *device, ID3D12PipelineState *state,
                     ID3D12RootSignature *signature, bool graphics) {
    static std::mutex mutex;
    static ID3D12CommandAllocator *allocator = nullptr;
    static ID3D12GraphicsCommandList *list = nullptr;
    static ID3D12Device *list_device = nullptr;
    static unsigned set = 0;
    const std::lock_guard lock(mutex);
    if (list_device != device) {
        list = nullptr;
        allocator = nullptr;
        list_device = device;
    }
    // what the list records is never run: it is begun again now and then
    if (list && ++set % 1024 == 0 &&
        (FAILED(list->Close()) || FAILED(allocator->Reset()) ||
         FAILED(list->Reset(allocator, nullptr))))
        return false;
    if (!list) {
        if (!allocator && FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                                IID_PPV_ARGS(&allocator))))
            return false;
        if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr,
                                             IID_PPV_ARGS(&list))))
            return false;
    }
    if (signature) {
        if (graphics)
            list->SetGraphicsRootSignature(signature);
        else
            list->SetComputeRootSignature(signature);
    }
    if (host_set_pipeline(list, state))
        return false;
    // what the driver had of the list is not to be trusted after that
    list = nullptr;
    allocator = nullptr;
    return true;
}
HRESULT STDMETHODCALLTYPE create_compute_pipeline(ID3D12Device *self,
                                                  const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc,
                                                  REFIID iid, void **state) {
    using Create = HRESULT(STDMETHODCALLTYPE *)(void *, const D3D12_COMPUTE_PIPELINE_STATE_DESC *,
                                                REFIID, void **);
    const PipelineClock clock{1};
    // the console's pipeline flags mean nothing to the host, which takes none of them
    D3D12_COMPUTE_PIPELINE_STATE_DESC host{};
    ID3D12RootSignature *from_shader = nullptr;
    std::shared_ptr<const HeapUses> uses;
    bool heaps = false;
    bool made = false;
    if (desc) {
        host = *desc;
        without_console_opcodes(host.CS);
        host.CachedPSO = {};
        host.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
        heaps = heap_compute_shader(self, desc->CS);
        modules::use_heap_shaders(heaps);
        made = host_bytecode(modules::ShaderStage::compute, host.CS, modules::HostShaderModel::sm5,
                             {}, host.pRootSignature);
        modules::use_heap_shaders(false);
        if (made && heaps) {
            uses = compute_heap_uses(desc->CS);
            host.pRootSignature = heap_signature(self);
        } else if (made && !host.pRootSignature) {
            host.pRootSignature = from_shader = shader_root_signature(self, false, {desc->CS});
        }
    }
    // a shader of the title's own that the host's driver cannot make gets an empty one in
    // its place, with the title's root signature: the title goes on, and what the shader
    // computes is missing
    bool emptied = false;
    const auto empty = [&] {
        const auto shader = modules::empty_compute_shader();
        if (shader.empty() || !desc || !desc->CS.pShaderBytecode)
            return false;
        if (!host.pRootSignature)
            host.pRootSignature = from_shader = shader_root_signature(self, false, {desc->CS});
        if (!host.pRootSignature)
            return false;
        host.CS = {shader.data(), shader.size()};
        return emptied = true;
    };
    if (desc && (ends_host_driver(desc->CS) || bvh_pipeline ||
                 (!made && (console_driver_program(desc->CS) ||
                            modules::console_only_shader(
                                {static_cast<const std::uint8_t *>(desc->CS.pShaderBytecode),
                                 desc->CS.BytecodeLength})))))
        empty();
    HRESULT result = E_FAIL;
    std::uint64_t pso_key = 0;
    bool loaded_from_lib = false;
    {
        const HostClock timed{1};
        const auto signature = desc && !emptied ? signature_key(host.pRootSignature) : 0;
        pso_key =
            signature ? bytes_key(host.CS.pShaderBytecode, host.CS.BytecodeLength, signature) : 0;
        if (pso_key && try_load_compute_pso_library(self, pso_key, host, iid, state)) {
            result = S_OK;
            loaded_from_lib = true;
        } else {
            result = with_driver_blob(pso_key, host.CachedPSO, state, [&] {
                return original<Create>(self, 11)(self, desc ? &host : nullptr, host_d3d12_iid(iid),
                                                  state);
            });
        }
    }
    if (retry_without_heaps(result, heaps)) {
        if (from_shader)
            from_shader->Release();
        heap_shaders_refused = true;
        result = create_compute_pipeline(self, desc, iid, state);
        heap_shaders_refused = false;
        return result;
    }
    if (FAILED(result) && !emptied && desc && host.CS.pShaderBytecode == desc->CS.pShaderBytecode &&
        empty())
        result = original<Create>(self, 11)(self, &host, iid, state);
    if (!loaded_from_lib && SUCCEEDED(result) && state && *state && !emptied && !made &&
        faults_when_set(self, static_cast<ID3D12PipelineState *>(*state), host.pRootSignature) &&
        empty()) {
        static_cast<IUnknown *>(*state)->Release();
        *state = nullptr;
        result = original<Create>(self, 11)(self, &host, iid, state);
    }
    if (!loaded_from_lib && !emptied && SUCCEEDED(result) && state && *state && pso_key)
        store_pso_in_library(self, pso_key, *state);
    if (SUCCEEDED(result) && state)
        lost_pipeline("compute", state, host.pRootSignature);
    if (SUCCEEDED(result) && state && *state && uses && !emptied) {
        const std::lock_guard lock(kept_mutex);
        heap_pipelines[*state] = uses;
    }
    if (from_shader)
        from_shader->Release();
    if (emptied) {
        std::fprintf(stderr,
                     "[Runtime] a compute shader of %zu bytes that the host's driver cannot "
                     "make has an empty one in its place: 0x%08lx\n",
                     desc->CS.BytecodeLength, static_cast<unsigned long>(result));
        std::fflush(stderr);
    }
    if (from_shader)
        from_shader->Release();
    if (FAILED(result) && desc) {
        const auto *bytes = static_cast<const std::uint8_t *>(desc->CS.pShaderBytecode);
        std::fprintf(stderr,
                     "[Runtime] CreateComputePipelineState: 0x%08lx, shader of %zu bytes "
                     "starting %02x %02x %02x %02x %02x %02x %02x %02x\n",
                     static_cast<unsigned long>(result), desc->CS.BytecodeLength,
                     bytes ? bytes[0] : 0, bytes ? bytes[1] : 0, bytes ? bytes[2] : 0,
                     bytes ? bytes[3] : 0, bytes ? bytes[4] : 0, bytes ? bytes[5] : 0,
                     bytes ? bytes[6] : 0, bytes ? bytes[7] : 0);
        // DXBC: magic, digest, version, size, chunk count, chunk offsets; each chunk a tag
        if (bytes && desc->CS.BytecodeLength >= 32) {
            std::uint32_t chunks = 0;
            std::memcpy(&chunks, bytes + 28, 4);
            std::string tags;
            for (std::uint32_t i = 0; i < chunks && 32 + i * 4 + 4 <= desc->CS.BytecodeLength;
                 ++i) {
                std::uint32_t offset = 0;
                std::memcpy(&offset, bytes + 32 + i * 4, 4);
                if (offset + 8 <= desc->CS.BytecodeLength) {
                    std::uint32_t size = 0;
                    std::memcpy(&size, bytes + offset + 4, 4);
                    tags += ' ';
                    tags.append(reinterpret_cast<const char *>(bytes + offset), 4);
                    tags += ':' + std::to_string(size);
                }
            }
            std::fprintf(stderr, "[Runtime] its chunks:%s\n", tags.c_str());
        }
        // XV_D3D_TRACE: the first shaders the host turned down, to look at
        if (static std::atomic<int> dumped{0};
            bytes && std::getenv("XV_D3D_TRACE") && std::getenv("TEMP") && dumped < 4)
            if (auto *const file = std::fopen((std::string(std::getenv("TEMP")) + "\\xv_shader_" +
                                               std::to_string(dumped++) + ".bin")
                                                  .c_str(),
                                              "wb")) {
                std::fwrite(bytes, 1, desc->CS.BytecodeLength, file);
                std::fclose(file);
            }
        std::fflush(stderr);
        report_messages();
    }
    return result;
}
template <std::size_t Index>
std::uint64_t STDMETHODCALLTYPE unknown_queue_method(void *, std::uint64_t a, std::uint64_t b,
                                                     std::uint64_t c) {
    if (static std::atomic<bool> shown{false}; !shown.exchange(true)) {
        std::fprintf(stderr,
                     "[Runtime] unimplemented Direct3D 12 call: command queue slot %zu (%llx, "
                     "%llx, %llx) from %s\n",
                     Index, a, b, c, detail::guest_location(_ReturnAddress()).c_str());
        std::fflush(stderr);
    }
    return E_NOTIMPL;
}
HRESULT STDMETHODCALLTYPE ignored_queue_method(void *) { return S_OK; }
HRESULT STDMETHODCALLTYPE signal_x(ID3D12CommandQueue *self, ID3D12Fence *fence, UINT64 value,
                                   UINT) {
    return self->Signal(fence, value);
}
template <std::size_t... Index>
std::vector<std::pair<std::size_t, Slot>> unknown_queue_methods(std::index_sequence<Index...>) {
    return {{host_queue_slots + Index,
             reinterpret_cast<Slot>(&unknown_queue_method<host_queue_slots + Index>)}...};
}
HRESULT STDMETHODCALLTYPE create_compute_pipeline_x(ID3D12Device *self,
                                                    const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc,
                                                    void *, void *, REFIID iid, void **state) {
    return deferred_compute_pipeline(self, desc, iid, state);
}
ID3D12CommandQueue *queue_host(void *self) { return static_cast<QueueProxy *>(self)->host; }
template <std::size_t Index>
std::uint64_t STDMETHODCALLTYPE queue_method(void *self, std::uint64_t a, std::uint64_t b,
                                             std::uint64_t c, std::uint64_t d, std::uint64_t e,
                                             std::uint64_t f, std::uint64_t g, std::uint64_t h,
                                             std::uint64_t i, std::uint64_t j) {
    auto *const host = queue_host(self);
    return reinterpret_cast<Raw>((*reinterpret_cast<Slot **>(host))[Index])(host, a, b, c, d, e, f,
                                                                            g, h, i, j);
}
HRESULT STDMETHODCALLTYPE queue_query(void *self, REFIID iid, void **object) {
    if (!object)
        return E_POINTER;
    const auto &mapped = host_d3d12_iid(iid);
    if (is_any<IUnknown, ID3D12Object, ID3D12DeviceChild, ID3D12Pageable, ID3D12CommandQueue>(
            mapped)) {
        ++static_cast<QueueProxy *>(self)->references;
        *object = self;
        return S_OK;
    }
    return queue_host(self)->QueryInterface(mapped, object);
}
ULONG STDMETHODCALLTYPE queue_add_ref(void *self) {
    return ++static_cast<QueueProxy *>(self)->references;
}
ULONG STDMETHODCALLTYPE queue_release(void *self) {
    auto *const proxy = static_cast<QueueProxy *>(self);
    const auto left = --proxy->references;
    if (left == 0) {
        forget_queue(proxy->host);
        proxy->host->Release();
        delete proxy;
    }
    return left;
}
HRESULT STDMETHODCALLTYPE queue_wait(void *self, ID3D12Fence *fence, UINT64 value) {
    const auto result = queue_host(self)->Wait(fence, value);
    if (SUCCEEDED(result))
        note_queue_wait(queue_host(self), fence, value);
    return result;
}
void STDMETHODCALLTYPE queue_execute(void *self, UINT count, ID3D12CommandList *const *lists) {
    execute_command_lists(queue_host(self), count, lists);
    // what the debug layer has to say of the draws, which no call's result shows
    report_messages();
}
HRESULT STDMETHODCALLTYPE queue_signal_x(void *self, ID3D12Fence *fence, UINT64 value, UINT) {
    return queue_host(self)->Signal(fence, value);
}
D3D12_COMMAND_QUEUE_DESC *STDMETHODCALLTYPE queue_get_desc(void *self,
                                                           D3D12_COMMAND_QUEUE_DESC *desc) {
    using Get = D3D12_COMMAND_QUEUE_DESC *(STDMETHODCALLTYPE *)(void *, D3D12_COMMAND_QUEUE_DESC *);
    auto *const proxy = static_cast<QueueProxy *>(self);
    auto *const host = proxy->host;
    auto *const out = reinterpret_cast<Get>((*reinterpret_cast<Slot **>(host))[18])(host, desc);
    if (out)
        out->Type = proxy->title_type;
    return out;
}
HRESULT STDMETHODCALLTYPE queue_copy_page_mappings(void *, UINT count, const PageBatch *batches,
                                                   std::uint64_t pool, UINT pool_pages, UINT) {
    constexpr std::uint64_t page = 1 << 16;
    if (count && !batches)
        return E_INVALIDARG;
    bool mapped = true;
    for (const auto &batch : std::span(batches, count)) {
        auto at = batch.destination;
        for (const auto &run : std::span(batch.runs, batch.runs ? batch.count : 0)) {
            const auto bytes = std::uint64_t{run.count} * page;
            const auto source = pool + std::uint64_t{run.start} * page;
            const auto inside = [&](std::uint64_t pages) {
                return std::uint64_t{run.start} + pages <= pool_pages;
            };
            switch (run.kind) {
            case 0:
                mapped = inside(run.count) && map_alias(at, source, bytes) && mapped;
                break;
            case 1:
                for (UINT i = 0; i < run.count; ++i)
                    mapped = inside(1) && map_alias(at + i * page, source, page) && mapped;
                break;
            case 2:
                map_alias(at, 0, bytes);
                break;
            default:
                break;
            }
            at += bytes;
        }
    }
    if (static std::atomic<bool> shown{false}; !mapped && !shown.exchange(true)) {
        std::fprintf(stderr, "[Runtime] a GPU page mapping from the pool at %llx failed\n",
                     static_cast<unsigned long long>(pool));
        std::fflush(stderr);
    }
    return S_OK;
}
HRESULT STDMETHODCALLTYPE queue_present_x(void *self, UINT planes, const void *plane_parameters,
                                          const void *present_parameters) {
    return present_x(queue_host(self), planes, plane_parameters, present_parameters);
}
template <std::size_t Index>
std::uint64_t STDMETHODCALLTYPE unknown_queue_slot(void *, std::uint64_t a, std::uint64_t b) {
    if (static std::atomic<bool> shown{false}; !shown.exchange(true)) {
        std::fprintf(stderr,
                     "[Runtime] unimplemented Direct3D 12 call: command queue slot %zu (%llx, "
                     "%llx) from %s\n",
                     Index, a, b, detail::guest_location(_ReturnAddress()).c_str());
        std::fflush(stderr);
    }
    return E_NOTIMPL;
}
template <std::size_t... Index>
std::array<Slot, 48> queue_vtable_of(std::index_sequence<Index...>) {
    std::array<Slot, 48> vtable{(Index < 18
                                     ? reinterpret_cast<Slot>(&queue_method<Index>)
                                     : reinterpret_cast<Slot>(&unknown_queue_slot<Index>))...};
    vtable[0] = reinterpret_cast<Slot>(&queue_query);
    vtable[1] = reinterpret_cast<Slot>(&queue_add_ref);
    vtable[2] = reinterpret_cast<Slot>(&queue_release);
    vtable[10] = reinterpret_cast<Slot>(&queue_execute);
    vtable[15] = reinterpret_cast<Slot>(&queue_wait);
    // The later layout's 35 (33 here, see queue_by_layout): ExecuteCommandListsX(count,
    // lists, a value, flags), which a title of the later kits submits all its lists with
    vtable[33] = reinterpret_cast<Slot>(&queue_execute);
    for (const std::size_t ignored : {18, 19, 20, 21, 22, 24, 25})
        vtable[ignored] = reinterpret_cast<Slot>(&ignored_queue_method);
    vtable[23] = reinterpret_cast<Slot>(&queue_signal_x);
    vtable[26] = reinterpret_cast<Slot>(&queue_get_desc);
    vtable[29] = reinterpret_cast<Slot>(&queue_copy_page_mappings);
    vtable[30] = reinterpret_cast<Slot>(&queue_present_x);
    // SetHDRToneMapperX: the picture goes to the host's display as the title made it
    vtable[31] = reinterpret_cast<Slot>(&ignored_queue_method);
    vtable[32] = reinterpret_cast<Slot>(&queue_signal_x);
    vtable[34] = reinterpret_cast<Slot>(&ignored_queue_method);
    vtable[35] = reinterpret_cast<Slot>(&queue_wait);
    return vtable;
}
std::array<Slot, 48> queue_vtable = queue_vtable_of(std::make_index_sequence<48>{});
bool is_object(std::uint64_t address) {
    MEMORY_BASIC_INFORMATION region{};
    if (!address || !VirtualQuery(reinterpret_cast<void *>(address), &region, sizeof region) ||
        region.State != MEM_COMMIT || (region.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
    const auto vtable = *reinterpret_cast<const void *const *>(address);
    // a host object, or one whose vtable is a console one of ours (a fence's: see console_fence)
    return vtable && VirtualQuery(vtable, &region, sizeof region) && region.State == MEM_COMMIT &&
           (region.Type == MEM_IMAGE || console_vtable_at(vtable));
}
template <std::size_t Index>
std::uint64_t STDMETHODCALLTYPE queue_by_layout(void *self, std::uint64_t a, std::uint64_t b,
                                                std::uint64_t c, std::uint64_t d, std::uint64_t e,
                                                std::uint64_t f, std::uint64_t g, std::uint64_t h,
                                                std::uint64_t i, std::uint64_t j) {
    const bool fence = (Index >= 14 && Index <= 17) && is_object(a);
    if (Index >= 32 || (Index >= 16 && fence))
        later_queue = true;
    std::size_t slot = Index;
    if (later_queue) {
        if (Index < 16)
            return 0; // markers, and the two methods that are not known
        slot = Index - 2;
    } else if (Index < 16 && !fence) {
        return 0; // a marker of a later title that has not signalled yet
    }
    const auto result =
        reinterpret_cast<Raw>(queue_vtable[slot])(self, a, b, c, d, e, f, g, h, i, j);
    lost_check("queue", slot, _ReturnAddress(), self);
    return result;
}
template <std::size_t... Index>
std::array<Slot, 48> layout_queue_vtable_of(std::index_sequence<Index...>) {
    auto vtable = queue_vtable;
    ((vtable[14 + Index] = reinterpret_cast<Slot>(&queue_by_layout<14 + Index>)), ...);
    return vtable;
}
std::array<Slot, 48> layout_queue_vtable = layout_queue_vtable_of(std::make_index_sequence<34>{});
D3D12_COMMAND_LIST_TYPE host_list_type(UINT type) {
    return type == D3D12_COMMAND_LIST_TYPE_COPY || type == 16
               ? D3D12_COMMAND_LIST_TYPE_DIRECT
               : static_cast<D3D12_COMMAND_LIST_TYPE>(type);
}
void *make_queue_proxy(ID3D12CommandQueue *host, D3D12_COMMAND_LIST_TYPE title_type) {
    return new QueueProxy{layout_queue_vtable.data(), host, 1, title_type};
}
} // namespace impl
ID3D12CommandQueue *unwrap_command_queue(ID3D12CommandQueue *queue) {
    if (!queue)
        return nullptr;
    const auto *const vtable = *reinterpret_cast<const impl::Slot *const *>(queue);
    if (vtable == impl::layout_queue_vtable.data() || vtable == impl::queue_vtable.data())
        return reinterpret_cast<const impl::QueueProxy *>(queue)->host;
    return queue;
}
namespace impl {
HRESULT STDMETHODCALLTYPE create_command_queue(ID3D12Device *self,
                                               const D3D12_COMMAND_QUEUE_DESC *desc, REFIID iid,
                                               void **queue) {
    using Create =
        HRESULT(STDMETHODCALLTYPE *)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
    D3D12_COMMAND_QUEUE_DESC host_desc{};
    if (desc) {
        host_desc = *desc;
        host_desc.Type = host_list_type(static_cast<UINT>(desc->Type));
    }
    const auto result =
        original<Create>(self, 8)(self, desc ? &host_desc : nullptr, host_d3d12_iid(iid), queue);
    if ((FAILED(result) || std::getenv("XV_D3D_TRACE")) && desc) {
        std::fprintf(stderr,
                     "[Runtime] CreateCommandQueue type %d (host %d) priority %d flags 0x%x node "
                     "0x%x -> %p: 0x%08lx%c",
                     desc->Type, host_desc.Type, desc->Priority, desc->Flags, desc->NodeMask,
                     SUCCEEDED(result) && queue ? *queue : nullptr,
                     static_cast<unsigned long>(result), 10);
        std::fflush(stderr);
    }
    auto *const host =
        SUCCEEDED(result) && queue ? static_cast<ID3D12CommandQueue *>(*queue) : nullptr;
    const auto title_type = desc ? desc->Type : D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (host) {
        if (title_type != D3D12_COMMAND_LIST_TYPE_DIRECT &&
            host_desc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT)
            remember_copy_queue(host);
        *queue = make_queue_proxy(host, title_type);
    }
    if (SUCCEEDED(result) && queue && *queue && desc &&
        desc->Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        ID3D12CommandQueue *expected = nullptr;
        if (first_direct_queue.compare_exchange_strong(expected, host))
            first_direct_queue.load()->AddRef();
    }
    return result;
}
HRESULT STDMETHODCALLTYPE create_command_queue_x(ID3D12Device *self, const UINT *desc, REFIID iid,
                                                 void **queue) {
    if (!desc)
        return E_INVALIDARG;
    if (std::getenv("XV_D3D_TRACE"))
        std::fprintf(stderr, "[Runtime] CreateCommandQueueX raw (%u, 0x%x, 0x%x, 0x%x)\n", desc[0],
                     desc[1], desc[2], desc[3]);
    const D3D12_COMMAND_QUEUE_DESC host{static_cast<D3D12_COMMAND_LIST_TYPE>(desc[0]), 0,
                                        static_cast<D3D12_COMMAND_QUEUE_FLAGS>(desc[1] & 1), 0};
    return create_command_queue(self, &host, iid, queue);
}
void host_rules(const D3D12_HEAP_PROPERTIES *heap, D3D12_RESOURCE_FLAGS &flags,
                D3D12_RESOURCE_STATES &state) {
    // 0x100000, which later kits give a display target and the host has no state for
    state &= ~static_cast<D3D12_RESOURCE_STATES>(0x100000);
    if (heap && heap->Type == D3D12_HEAP_TYPE_UPLOAD)
        state = D3D12_RESOURCE_STATE_GENERIC_READ;
    else if (heap && heap->Type == D3D12_HEAP_TYPE_READBACK)
        state = D3D12_RESOURCE_STATE_COPY_DEST;
    if (!(flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
        flags &= ~D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    // A depth buffer of the console's may be written by compute shaders and drawn to as a
    // colour as well; the host makes none that is (E_INVALIDARG). It stays a depth buffer:
    // what the title writes to it any other way is lost.
    constexpr auto others = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
                            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                            D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    if (flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL && flags & others) {
        if (static std::atomic<bool> shown{false}; !shown.exchange(true)) {
            std::fprintf(stderr,
                         "[Runtime] a depth buffer that is also written without being drawn to "
                         "(flags 0x%x) is only a depth buffer on the host\n",
                         static_cast<unsigned>(flags));
            std::fflush(stderr);
        }
        flags &= ~others;
        if (state & (D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_RENDER_TARGET))
            state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    }
}
HRESULT STDMETHODCALLTYPE create_committed_resource(
    ID3D12Device *self, const D3D12_HEAP_PROPERTIES *heap, D3D12_HEAP_FLAGS flags,
    const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE *clear,
    REFIID iid, void **resource) {
    using Create = HRESULT(STDMETHODCALLTYPE *)(
        void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC *,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
    // the console's D3D12_RESOURCE_STATE_GENERIC_READ (0x8c3) has no indirect argument bit, the
    // desktop's (0xac3), which upload heaps require, does
    constexpr auto console_generic_read = static_cast<D3D12_RESOURCE_STATES>(0x8c3);
    if (state == console_generic_read)
        state = D3D12_RESOURCE_STATE_GENERIC_READ;
    // resource flags above the desktop's (0x100000, 0x200000 on Unreal's render targets) are
    // the console's own
    // The console keeps a texture in a heap the CPU writes to as well: Forza Horizon 4 makes
    // a 64x64x64 one in an upload heap and maps it. The host has only buffers there
    // (E_INVALIDARG), so the texture goes in the default heap, and what the title writes
    // through Map is copied in (map_resource).
    D3D12_HEAP_PROPERTIES for_texture{};
    if (heap && desc && desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
        (heap->Type == D3D12_HEAP_TYPE_UPLOAD || heap->Type == D3D12_HEAP_TYPE_READBACK)) {
        for_texture = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                       D3D12_MEMORY_POOL_UNKNOWN, heap->CreationNodeMask, heap->VisibleNodeMask};
        heap = &for_texture;
        state = D3D12_RESOURCE_STATE_COMMON;
    }
    D3D12_RESOURCE_DESC host_desc{};
    if (desc) {
        host_desc = *desc;
        host_desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(host_desc.Flags & 0xff);
        host_desc.Format = host_format(host_desc.Format, true);
        if (host_desc.Flags &
            (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
            host_desc.Format = target_format(host_desc.Format);
        // a console layout names a tile mode (0x100 | mode): the host picks its own
        if (host_desc.Layout >= 0x100)
            host_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        // the console takes any alignment for a buffer (a title asks for 64 bytes); the
        // host only its own
        // and a constant buffer view of 256 bytes on a smaller buffer, which the host drops
        // the device for: the buffer is made to hold it
        if (host_desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            host_desc.Alignment = 0;
            host_desc.Width = (host_desc.Width + 255) & ~std::uint64_t{255};
        }
        host_rules(heap, host_desc.Flags, state);
        host_resource_format(self, host_desc);
    }
    // a texture the title fills in its memory (see create_placed_resource_x), which shaders
    // only read: as the texture quality setting has it
    UINT title_mips = 0, dropped = 0;
    if (placed_for_reading && desc && heap && heap->Type == D3D12_HEAP_TYPE_DEFAULT) {
        title_mips = host_desc.MipLevels
                         ? host_desc.MipLevels
                         : std::bit_width(std::max<UINT64>(host_desc.Width, host_desc.Height));
        dropped = drop_levels(host_desc);
    }
    D3D12_CLEAR_VALUE cleared{}, cleared_host{};
    clear = host_clear_value(self, host_clear(clear, cleared), host_desc.Flags, cleared_host);
    // All of the console's memory is the CPU's as well: a title maps a buffer of the default
    // heap and writes to it. The host only maps what is in a heap the CPU can reach, so such
    // a buffer goes in one (unless it is written by the GPU, which those heaps do not take).
    // That is so on both consoles: Forza Horizon 4, of the Xbox One, maps some forty such
    // buffers a frame, and what it wrote to them was never drawn with.
    D3D12_HEAP_PROPERTIES mappable{};
    const auto *const asked = heap;
    if (heap && desc && heap->Type == D3D12_HEAP_TYPE_DEFAULT &&
        desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        mappable = {D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK,
                    D3D12_MEMORY_POOL_L0, heap->CreationNodeMask, heap->VisibleNodeMask};
        heap = &mappable;
    }
    if (static std::atomic<int> shown{0};
        std::getenv("XV_D3D_TRACE") && heap && desc && shown++ < 40)
        std::fprintf(stderr,
                     "[Runtime] CreateCommittedResource heap %d flags 0x%x dimension %d %llux%u "
                     "format %d flags 0x%x state 0x%x\n",
                     heap->Type, flags, desc->Dimension, desc->Width, desc->Height, desc->Format,
                     desc->Flags, state);
    auto result = original<Create>(self, 27)(self, heap, flags, desc ? &host_desc : nullptr, state,
                                             clear, iid, resource);
    // a buffer the host does not make there is made where the title asked
    if (FAILED(result) && heap != asked) {
        heap = asked;
        result =
            original<Create>(self, 27)(self, heap, flags, &host_desc, state, clear, iid, resource);
    }
    if (SUCCEEDED(result) && resource && *resource) {
        note_dropped(*resource, dropped, title_mips);
        console_resource(*resource);
        track_buffer(static_cast<ID3D12Resource *>(*resource), console == Target::scarlett);
        mappable_resource(*resource);
    }
    if (FAILED(result) && heap && desc) {
        std::fprintf(stderr,
                     "[Runtime] CreateCommittedResource heap %d/%d/%d flags 0x%x dimension %d "
                     "alignment %llu %llux%ux%u mips %u format %d samples %u layout %d flags "
                     "0x%x state 0x%x: 0x%08lx\n",
                     heap->Type, heap->CPUPageProperty, heap->MemoryPoolPreference, flags,
                     desc->Dimension, desc->Alignment, desc->Width, desc->Height,
                     desc->DepthOrArraySize, desc->MipLevels, desc->Format, desc->SampleDesc.Count,
                     desc->Layout, desc->Flags, state, static_cast<unsigned long>(result));
        std::fflush(stderr);
        // the first thing to be turned down for a device the host has dropped says why it did
        if (static std::atomic<bool> told{false};
            result == DXGI_ERROR_DEVICE_REMOVED && !told.exchange(true))
            report_failure();
    }
    return result;
}
HRESULT STDMETHODCALLTYPE create_committed_resource_x(
    ID3D12Device *self, const D3D12_HEAP_PROPERTIES *heap, D3D12_HEAP_FLAGS flags, const void *desc,
    D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE *clear, REFIID iid, void **resource) {
    constexpr std::size_t desktop =
        offsetof(D3D12_RESOURCE_DESC, Flags) + sizeof(D3D12_RESOURCE_FLAGS);
    static_assert(desktop == 0x34 && sizeof(D3D12_RESOURCE_DESC) == 0x38);
    D3D12_RESOURCE_DESC host{};
    if (desc)
        std::memcpy(&host, desc, desktop);
    if (static std::atomic<int> shown{0}; desc && shown++ < 4) {
        const auto *const bytes = static_cast<const std::uint8_t *>(desc);
        std::uint32_t options = 0;
        std::uint64_t more = 0;
        std::memcpy(&options, bytes + desktop, sizeof options);
        std::memcpy(&more, bytes + sizeof host, sizeof more);
        std::fprintf(stderr,
                     "[Runtime] CreateCommittedResourceX from %s: dimension %d %llux%u format %d "
                     "layout 0x%x flags 0x%x, the console's own 0x%x 0x%llx\n",
                     detail::guest_location(_ReturnAddress()).c_str(), host.Dimension,
                     static_cast<unsigned long long>(host.Width), host.Height, host.Format,
                     host.Layout, host.Flags, options, static_cast<unsigned long long>(more));
        std::fflush(stderr);
    }
    return create_committed_resource(self, heap, flags, desc ? &host : nullptr, state, clear, iid,
                                     resource);
}
std::atomic<ID3D12InfoQueue *> debug_messages{nullptr};
void report_messages() {
    auto *const queue = debug_messages.load();
    if (!queue)
        return;
    // one thread at a time: another one's clearing would take away the messages this one counted
    static std::mutex reporting;
    const std::lock_guard lock(reporting);
    for (UINT64 i = 0, count = queue->GetNumStoredMessages(); i < count; ++i) {
        SIZE_T size = 0;
        queue->GetMessage(i, nullptr, &size);
        // nothing there to read: the size is left at 0 when the call fails
        if (size < sizeof(D3D12_MESSAGE))
            continue;
        std::vector<std::uint8_t> buffer(size);
        auto *const message = reinterpret_cast<D3D12_MESSAGE *>(buffer.data());
        if (SUCCEEDED(queue->GetMessage(i, message, &size)) &&
            message->Severity <= D3D12_MESSAGE_SEVERITY_WARNING)
            std::fprintf(stderr, "[Runtime] Direct3D 12 debug layer: %.*s\n",
                         static_cast<int>(message->DescriptionByteLength), message->pDescription);
    }
    queue->ClearStoredMessages();
    std::fflush(stderr);
}
} // namespace impl

void flush_pipeline_library() {
    const std::lock_guard lock(impl::pso_lib_mutex);
    impl::flush_pso_lib_locked(true);
}
void reload_pipeline_library_for_test() {
    const std::lock_guard lock(impl::pso_lib_mutex);
    impl::close_pso_lib_locked();
}
std::uint64_t pipeline_library_hits() { return impl::driver_blobs.lib_hits.load(); }
} // namespace xv::runtime::modules::d3d12x
