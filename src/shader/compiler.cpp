#include "shader/compiler.hpp"
#include "core/settings.hpp"
#include "host/files.hpp"
#include "shader/console_shader.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#if defined(__x86_64__) || defined(_M_X64)
#include <xmmintrin.h>
#endif
#ifdef _WIN32
#include <windows.h>

#include <objbase.h>

#include <dxcapi.h>
#include <wrl/client.h>
#else
#include <dlfcn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace xv::shader {
namespace {
std::mutex override_mutex;
CompilerOverride custom_compiler;

struct FpStateGuard {
#if defined(__x86_64__) || defined(_M_X64)
    unsigned int saved = _mm_getcsr();
    FpStateGuard() { _mm_setcsr(0x1f80); }
    ~FpStateGuard() { _mm_setcsr(saved); }
#else
    FpStateGuard() = default;
#endif
};

const wchar_t *dxc_profile(ShaderStage stage, bool heaps, bool spirv) {
    if (heaps || spirv) {
        switch (stage) {
        case ShaderStage::vertex:
            return L"vs_6_6";
        case ShaderStage::pixel:
            return L"ps_6_6";
        case ShaderStage::compute:
            return L"cs_6_6";
        case ShaderStage::mesh:
            return L"ms_6_6";
        default:
            return L"gs_6_6";
        }
    }
    switch (stage) {
    case ShaderStage::vertex:
        return L"vs_6_0";
    case ShaderStage::pixel:
        return L"ps_6_0";
    case ShaderStage::compute:
        return L"cs_6_0";
    case ShaderStage::mesh:
        return L"ms_6_5";
    default:
        return L"gs_6_0";
    }
}

const char *dxc_profile_narrow(ShaderStage stage, bool heaps, bool spirv) {
    if (heaps || spirv) {
        switch (stage) {
        case ShaderStage::vertex:
            return "vs_6_6";
        case ShaderStage::pixel:
            return "ps_6_6";
        case ShaderStage::compute:
            return "cs_6_6";
        case ShaderStage::mesh:
            return "ms_6_6";
        default:
            return "gs_6_6";
        }
    }
    switch (stage) {
    case ShaderStage::vertex:
        return "vs_6_0";
    case ShaderStage::pixel:
        return "ps_6_0";
    case ShaderStage::compute:
        return "cs_6_0";
    case ShaderStage::mesh:
        return "ms_6_5";
    default:
        return "gs_6_0";
    }
}

bool stage_outputs_position(ShaderStage stage) {
    return stage == ShaderStage::vertex || stage == ShaderStage::mesh ||
           stage == ShaderStage::geometry_points || stage == ShaderStage::geometry_lines ||
           stage == ShaderStage::geometry_triangles;
}

#ifdef _WIN32
using FxcCompile = HRESULT(WINAPI *)(const void *, SIZE_T, const char *, const void *, void *,
                                     const char *, const char *, UINT, UINT, IUnknown **,
                                     IUnknown **);
struct FxcBlob : IUnknown {
    virtual void *STDMETHODCALLTYPE GetBufferPointer() = 0;
    virtual SIZE_T STDMETHODCALLTYPE GetBufferSize() = 0;
};

DxcCreateInstanceProc sdk_dxc_compiler() {
    static const auto create = []() -> DxcCreateInstanceProc {
        if (const char *const custom = std::getenv("XV_DXC_LIBRARY"); custom && *custom) {
            const auto path = utf8_path(custom);
            const auto dir = path.parent_path();
            if (!dir.empty())
                LoadLibraryExW((dir / "dxil.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (const auto lib =
                    LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH))
                if (const auto fn = reinterpret_cast<DxcCreateInstanceProc>(
                        GetProcAddress(lib, "DxcCreateInstance")))
                    return fn;
        }
        std::vector<std::filesystem::path> folders{host::executable_directory()};
        wchar_t programs[MAX_PATH];
        if (GetEnvironmentVariableW(L"ProgramFiles(x86)", programs, MAX_PATH)) {
            std::error_code error;
            std::vector<std::filesystem::path> kits;
            for (const auto &entry : std::filesystem::directory_iterator(
                     std::filesystem::path(programs) / "Windows Kits" / "10" / "bin", error))
                kits.push_back(entry.path() / "x64");
            std::sort(kits.rbegin(), kits.rend());
            folders.insert(folders.end(), kits.begin(), kits.end());
        }
        for (const auto &folder : folders) {
            std::error_code error;
            if (!std::filesystem::exists(folder / "dxcompiler.dll", error))
                continue;
            // Signing DXIL requires dxil.dll; SPIR-V codegen works even without dxil.dll.
            LoadLibraryExW((folder / "dxil.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            const auto library = LoadLibraryExW((folder / "dxcompiler.dll").c_str(), nullptr,
                                                LOAD_WITH_ALTERED_SEARCH_PATH);
            if (!library)
                continue;
            if (const auto found = reinterpret_cast<DxcCreateInstanceProc>(
                    GetProcAddress(library, "DxcCreateInstance")))
                return found;
        }
        return nullptr;
    }();
    return create;
}

DxcCreateInstanceProc system_dxc_compiler() {
    static const auto create = []() -> DxcCreateInstanceProc {
        auto library =
            LoadLibraryExW((host::executable_directory() / "dxcompiler.dll").c_str(), nullptr,
                           LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!library)
            library = LoadLibraryExW(L"dxcompiler.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return library ? reinterpret_cast<DxcCreateInstanceProc>(
                             GetProcAddress(library, "DxcCreateInstance"))
                       : nullptr;
    }();
    return create;
}

FxcCompile fxc_compiler() {
    static const auto fn = []() -> FxcCompile {
        const auto lib =
            LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return lib ? reinterpret_cast<FxcCompile>(GetProcAddress(lib, "D3DCompile")) : nullptr;
    }();
    return fn;
}

CompileResult compile_with_dxc(const CompileRequest &request, bool allow_system_fallback) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IDxcCompiler3> compiler;
    auto *const primary = sdk_dxc_compiler();
    auto *const secondary = allow_system_fallback ? system_dxc_compiler() : nullptr;
    if ((!primary || FAILED(primary(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)))) &&
        (!secondary || FAILED(secondary(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)))))
        return {{}, "dxcompiler.dll is not available"};

    const bool spirv = request.format == BytecodeFormat::spirv;
    const bool heaps = request.source.find("DescriptorHeap[") != std::string_view::npos;
    const bool needs_sm66 =
        heaps || request.source.find("RayQuery") != std::string_view::npos ||
        request.source.find("RaytracingAccelerationStructure") != std::string_view::npos;
    const std::wstring entry_wide(request.entry_point,
                                  request.entry_point + std::strlen(request.entry_point));
    std::vector<const wchar_t *> args = {
        L"-E",
        entry_wide.c_str(),
        L"-T",
        dxc_profile(request.stage, needs_sm66, spirv),
        L"-HV",
        L"2018",
        request.source.size() > (request.format == BytecodeFormat::dxil ? 100'000u : 200'000u)
            ? L"-Od"
            : L"-O3"};
    std::wstring res_bind, res_set, samp_bind, samp_set;
    if (spirv) {
        args.push_back(L"-spirv");
        args.push_back(L"-fspv-target-env=vulkan1.3");
        args.push_back(L"-fvk-use-dx-layout");
        if (stage_outputs_position(request.stage))
            args.push_back(L"-fvk-use-dx-position-w");
        if (heaps) {
            res_bind = std::to_wstring(request.vk_resource_heap_binding);
            res_set = std::to_wstring(request.vk_resource_heap_set);
            samp_bind = std::to_wstring(request.vk_sampler_heap_binding);
            samp_set = std::to_wstring(request.vk_sampler_heap_set);
            args.push_back(L"-fvk-bind-resource-heap");
            args.push_back(res_bind.c_str());
            args.push_back(res_set.c_str());
            args.push_back(L"-fvk-bind-sampler-heap");
            args.push_back(samp_bind.c_str());
            args.push_back(samp_set.c_str());
        }
    }

    const FpStateGuard fp_guard;
    const DxcBuffer input{request.source.data(), request.source.size(), DXC_CP_UTF8};
    ComPtr<IDxcResult> result;
    if (FAILED(compiler->Compile(&input, args.data(), static_cast<UINT32>(args.size()), nullptr,
                                 IID_PPV_ARGS(&result))) ||
        !result)
        return {{}, "IDxcCompiler3::Compile failed"};

    HRESULT status = E_FAIL;
    ComPtr<IDxcBlob> code;
    if (SUCCEEDED(result->GetStatus(&status)) && SUCCEEDED(status) &&
        SUCCEEDED(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&code), nullptr)) && code &&
        code->GetBufferSize() > 0) {
        const auto *const data = static_cast<const std::uint8_t *>(code->GetBufferPointer());
        return {{data, data + code->GetBufferSize()}, {}};
    }

    std::string error = "no message";
    ComPtr<IDxcBlobUtf8> errors;
    if (SUCCEEDED(result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr)) && errors &&
        errors->GetStringLength() > 0)
        error.assign(errors->GetStringPointer(), errors->GetStringLength());
    if (request.log_errors) {
        if (static std::atomic<int> shown{0}; shown++ < 4)
            std::fprintf(stderr, "[Runtime] DXC (%.*s) turned a console shader down: %s\n",
                         static_cast<int>(bytecode_format_id(request.format).size()),
                         bytecode_format_id(request.format).data(), error.c_str());
    }
    return {{}, std::move(error)};
}

CompileResult compile_with_fxc(const CompileRequest &request) {
    const auto fn = fxc_compiler();
    if (!fn)
        return {{}, "d3dcompiler_47.dll is not available"};
    const char *const target = request.sm50_strict
                                   ? (request.stage == ShaderStage::vertex    ? "vs_5_0"
                                      : request.stage == ShaderStage::pixel   ? "ps_5_0"
                                      : request.stage == ShaderStage::compute ? "cs_5_0"
                                                                              : "gs_5_0")
                                   : (request.stage == ShaderStage::vertex    ? "vs_5_1"
                                      : request.stage == ShaderStage::pixel   ? "ps_5_1"
                                      : request.stage == ShaderStage::compute ? "cs_5_1"
                                                                              : "gs_5_1");
    const UINT flags = request.sm50_strict ? 0u : (1u << 20);
    IUnknown *code = nullptr, *errors = nullptr;
    const FpStateGuard fp_guard;
    const auto hr = fn(request.source.data(), request.source.size(), request.source_name, nullptr,
                       nullptr, request.entry_point, target, flags, 0, &code, &errors);
    CompileResult out;
    if (SUCCEEDED(hr) && code) {
        auto *const blob = static_cast<FxcBlob *>(code);
        const auto *const data = static_cast<const std::uint8_t *>(blob->GetBufferPointer());
        out.bytecode.assign(data, data + blob->GetBufferSize());
    } else {
        out.error =
            errors ? static_cast<const char *>(static_cast<FxcBlob *>(errors)->GetBufferPointer())
                   : "no message";
        if (request.log_errors) {
            if (static std::atomic<int> shown{0}; shown++ < 4)
                std::fprintf(
                    stderr, "[Runtime] a host shader for a console one did not compile: %s\n%.*s\n",
                    out.error.c_str(), static_cast<int>(request.source.size()),
                    request.source.data());
        }
    }
    if (code)
        code->Release();
    if (errors)
        errors->Release();
    return out;
}
#else
// Minimal DirectXShaderCompiler C++ COM ABI for libdxcompiler.so on Linux/POSIX.
struct Guid {
    std::uint32_t data1;
    std::uint16_t data2, data3;
    std::uint8_t data4[8];
};
constexpr Guid clsid_dxc_compiler{
    0x73e22d93, 0xe6ce, 0x47f3, {0xb5, 0xbf, 0xf0, 0x66, 0x4f, 0x39, 0xc1, 0xb0}};
constexpr Guid iid_dxc_compiler3{
    0x228b4687, 0x5a6a, 0x4730, {0x90, 0x0c, 0x97, 0x02, 0xb2, 0x20, 0x3f, 0x54}};
constexpr Guid iid_dxc_result{
    0x58346cda, 0xdde7, 0x4497, {0x94, 0x61, 0x6f, 0x87, 0xaf, 0x5e, 0x06, 0x59}};
constexpr Guid iid_dxc_blob{
    0x8ba5fb08, 0x5195, 0x40e2, {0xac, 0x58, 0x0d, 0x98, 0x9c, 0x3a, 0x01, 0x02}};
constexpr Guid iid_dxc_blob_utf8{
    0x3da636c9, 0xba71, 0x4024, {0xa3, 0x01, 0x30, 0xcb, 0xf1, 0x25, 0x30, 0x5b}};

struct PosixUnknown {
    virtual std::int32_t QueryInterface(const Guid &iid, void **object) = 0;
    virtual std::uint32_t AddRef() = 0;
    virtual std::uint32_t Release() = 0;
};
struct PosixDxcBlob : PosixUnknown {
    virtual void *GetBufferPointer() = 0;
    virtual std::size_t GetBufferSize() = 0;
};
struct PosixDxcBlobEncoding : PosixDxcBlob {
    virtual std::int32_t GetEncoding(bool *known, std::uint32_t *code_page) = 0;
};
struct PosixDxcBlobUtf8 : PosixDxcBlobEncoding {
    virtual const char *GetStringPointer() = 0;
    virtual std::size_t GetStringLength() = 0;
};
enum class PosixDxcOutKind : int { none = 0, object = 1, errors = 2 };
struct PosixDxcResult : PosixUnknown {
    virtual std::int32_t GetStatus(std::int32_t *status) = 0;
    virtual std::int32_t GetResult(PosixDxcBlob **result) = 0;
    virtual std::int32_t GetErrorBuffer(PosixDxcBlobEncoding **errors) = 0;
    virtual bool HasOutput(PosixDxcOutKind kind) = 0;
    virtual std::int32_t GetOutput(PosixDxcOutKind kind, const Guid &iid, void **object,
                                   void **output_name) = 0;
};
struct PosixDxcBuffer {
    const void *ptr;
    std::size_t size;
    std::uint32_t encoding;
};
struct PosixDxcCompiler3 : PosixUnknown {
    virtual std::int32_t Compile(const PosixDxcBuffer *source, const wchar_t **arguments,
                                 std::uint32_t arg_count, void *include_handler, const Guid &riid,
                                 void **result) = 0;
};
using PosixDxcCreateProc = std::int32_t (*)(const Guid &, const Guid &, void **);

PosixDxcCreateProc posix_dxc_library() {
    static const auto create = []() -> PosixDxcCreateProc {
        std::vector<std::string> candidates;
        if (const char *const env = std::getenv("XV_DXC_LIBRARY"); env && *env)
            candidates.emplace_back(env);
        candidates.push_back(path_utf8(host::executable_directory() / "libdxcompiler.so"));
        candidates.emplace_back("libdxcompiler.so");
        candidates.emplace_back("libdxcompiler.so.3.7");
        for (const auto &candidate : candidates) {
            void *handle = dlopen(candidate.c_str(), RTLD_NOW | RTLD_LOCAL);
            if (!handle)
                continue;
            if (auto *fn = reinterpret_cast<PosixDxcCreateProc>(dlsym(handle, "DxcCreateInstance")))
                return fn;
            dlclose(handle);
        }
        return nullptr;
    }();
    return create;
}

std::string find_dxc_cli() {
    static const std::string cached = []() -> std::string {
        if (const char *const env = std::getenv("XV_DXC_PATH"); env && *env)
            return env;
        const auto beside = host::executable_directory() / "dxc";
        std::error_code ec;
        if (std::filesystem::is_regular_file(beside, ec) && access(beside.c_str(), X_OK) == 0)
            return beside.string();
        if (const char *const path_env = std::getenv("PATH")) {
            std::string rest(path_env);
            for (std::size_t at = 0; at <= rest.size();) {
                const auto colon = std::min(rest.find(':', at), rest.size());
                const auto dir = std::filesystem::path(rest.substr(at, colon - at)) / "dxc";
                if (std::filesystem::is_regular_file(dir, ec) && access(dir.c_str(), X_OK) == 0)
                    return dir.string();
                at = colon + 1;
            }
        }
        return {};
    }();
    return cached;
}

CompileResult compile_with_posix_dxc_lib(PosixDxcCreateProc create, const CompileRequest &request) {
    PosixDxcCompiler3 *compiler = nullptr;
    if (create(clsid_dxc_compiler, iid_dxc_compiler3, reinterpret_cast<void **>(&compiler)) < 0 ||
        !compiler)
        return {{}, "DxcCreateInstance failed"};

    const bool spirv = request.format == BytecodeFormat::spirv;
    const bool heaps = request.source.find("DescriptorHeap[") != std::string_view::npos;
    const std::wstring entry_wide(request.entry_point,
                                  request.entry_point + std::strlen(request.entry_point));
    std::vector<const wchar_t *> args = {L"-E",
                                         entry_wide.c_str(),
                                         L"-T",
                                         dxc_profile(request.stage, heaps, spirv),
                                         L"-HV",
                                         L"2018",
                                         request.source.size() > 150'000u ? L"-Od" : L"-O3"};
    std::wstring res_bind, res_set, samp_bind, samp_set;
    if (spirv) {
        args.push_back(L"-spirv");
        args.push_back(L"-fspv-target-env=vulkan1.3");
        args.push_back(L"-fvk-use-dx-layout");
        if (stage_outputs_position(request.stage))
            args.push_back(L"-fvk-use-dx-position-w");
        if (heaps) {
            res_bind = std::to_wstring(request.vk_resource_heap_binding);
            res_set = std::to_wstring(request.vk_resource_heap_set);
            samp_bind = std::to_wstring(request.vk_sampler_heap_binding);
            samp_set = std::to_wstring(request.vk_sampler_heap_set);
            args.push_back(L"-fvk-bind-resource-heap");
            args.push_back(res_bind.c_str());
            args.push_back(res_set.c_str());
            args.push_back(L"-fvk-bind-sampler-heap");
            args.push_back(samp_bind.c_str());
            args.push_back(samp_set.c_str());
        }
    }

    const FpStateGuard fp_guard;
    const PosixDxcBuffer input{request.source.data(), request.source.size(), 65001u};
    PosixDxcResult *result = nullptr;
    const auto hr = compiler->Compile(&input, args.data(), static_cast<std::uint32_t>(args.size()),
                                      nullptr, iid_dxc_result, reinterpret_cast<void **>(&result));
    if (hr < 0 || !result) {
        compiler->Release();
        return {{}, "IDxcCompiler3::Compile failed"};
    }

    std::int32_t status = -1;
    PosixDxcBlob *code = nullptr;
    CompileResult out;
    if (result->GetStatus(&status) >= 0 && status >= 0 &&
        result->GetOutput(PosixDxcOutKind::object, iid_dxc_blob, reinterpret_cast<void **>(&code),
                          nullptr) >= 0 &&
        code && code->GetBufferSize() > 0) {
        const auto *const data = static_cast<const std::uint8_t *>(code->GetBufferPointer());
        out.bytecode.assign(data, data + code->GetBufferSize());
        code->Release();
    } else {
        out.error = "no message";
        PosixDxcBlobUtf8 *errors = nullptr;
        if (result->GetOutput(PosixDxcOutKind::errors, iid_dxc_blob_utf8,
                              reinterpret_cast<void **>(&errors), nullptr) >= 0 &&
            errors) {
            if (errors->GetStringLength() > 0)
                out.error.assign(errors->GetStringPointer(), errors->GetStringLength());
            errors->Release();
        }
    }
    result->Release();
    compiler->Release();
    return out;
}

CompileResult compile_with_posix_dxc_cli(const std::string &dxc_bin,
                                         const CompileRequest &request) {
    static std::atomic<std::uint64_t> seq{0};
    const auto id = std::to_string(getpid()) + "_" + std::to_string(++seq);
    const auto tmp_dir = std::filesystem::temp_directory_path();
    const auto in_file = tmp_dir / ("xv_shader_" + id + ".hlsl");
    const auto out_file = tmp_dir / ("xv_shader_" + id + ".bin");
    {
        std::ofstream out(in_file, std::ios::binary | std::ios::trunc);
        out.write(request.source.data(), static_cast<std::streamsize>(request.source.size()));
        if (!out)
            return {{}, "cannot write temporary HLSL file"};
    }

    const bool spirv = request.format == BytecodeFormat::spirv;
    const bool heaps = request.source.find("DescriptorHeap[") != std::string_view::npos;
    std::vector<std::string> argv_str = {dxc_bin,
                                         "-E",
                                         request.entry_point,
                                         "-T",
                                         dxc_profile_narrow(request.stage, heaps, spirv),
                                         "-HV",
                                         "2018",
                                         request.source.size() > 150'000u ? "-Od" : "-O3",
                                         "-Fo",
                                         out_file.string(),
                                         in_file.string()};
    if (spirv) {
        argv_str.push_back("-spirv");
        argv_str.push_back("-fspv-target-env=vulkan1.3");
        argv_str.push_back("-fvk-use-dx-layout");
        if (stage_outputs_position(request.stage))
            argv_str.push_back("-fvk-use-dx-position-w");
        if (heaps) {
            argv_str.push_back("-fvk-bind-resource-heap");
            argv_str.push_back(std::to_string(request.vk_resource_heap_binding));
            argv_str.push_back(std::to_string(request.vk_resource_heap_set));
            argv_str.push_back("-fvk-bind-sampler-heap");
            argv_str.push_back(std::to_string(request.vk_sampler_heap_binding));
            argv_str.push_back(std::to_string(request.vk_sampler_heap_set));
        }
    }

    int err_pipe[2] = {-1, -1};
    if (pipe(err_pipe) != 0) {
        std::error_code ec;
        std::filesystem::remove(in_file, ec);
        return {{}, "cannot open pipe for dxc"};
    }
    const pid_t pid = fork();
    if (pid == 0) {
        close(err_pipe[0]);
        dup2(err_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        close(err_pipe[1]);
        std::vector<char *> argv;
        for (auto &s : argv_str)
            argv.push_back(s.data());
        argv.push_back(nullptr);
        execv(dxc_bin.c_str(), argv.data());
        _exit(127);
    }
    close(err_pipe[1]);
    std::string err_output;
    char buf[4096];
    for (;;) {
        const ssize_t n = read(err_pipe[0], buf, sizeof buf);
        if (n > 0)
            err_output.append(buf, static_cast<std::size_t>(n));
        else
            break;
    }
    close(err_pipe[0]);
    int status = 0;
    waitpid(pid, &status, 0);

    CompileResult out;
    std::error_code ec;
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
        std::filesystem::is_regular_file(out_file, ec)) {
        std::ifstream bin(out_file, std::ios::binary | std::ios::ate);
        const auto sz = bin ? static_cast<std::streamoff>(bin.tellg()) : 0;
        if (sz > 0) {
            out.bytecode.resize(static_cast<std::size_t>(sz));
            bin.seekg(0);
            bin.read(reinterpret_cast<char *>(out.bytecode.data()), sz);
        }
    }
    if (out.bytecode.empty())
        out.error = err_output.empty() ? "dxc compilation failed" : trim(err_output);
    std::filesystem::remove(in_file, ec);
    std::filesystem::remove(out_file, ec);
    return out;
}
#endif
} // namespace

void set_compiler_override(CompilerOverride override_fn) {
    const std::lock_guard lock(override_mutex);
    custom_compiler = std::move(override_fn);
}

bool has_compiler(BytecodeFormat format) {
    {
        const std::lock_guard lock(override_mutex);
        if (custom_compiler)
            return true;
    }
#ifdef _WIN32
    if (format == BytecodeFormat::spirv)
        return sdk_dxc_compiler() != nullptr || system_dxc_compiler() != nullptr;
    if (format == BytecodeFormat::dxil)
        return sdk_dxc_compiler() != nullptr || system_dxc_compiler() != nullptr;
    return fxc_compiler() != nullptr || sdk_dxc_compiler() != nullptr;
#else
    if (format == BytecodeFormat::dxbc && std::getenv("XV_SHADER_FXC"))
        return false;
    return posix_dxc_library() != nullptr || !find_dxc_cli().empty();
#endif
}

CompileResult compile_hlsl(const CompileRequest &request) {
    if (request.source.empty())
        return {{}, "empty shader source"};
    {
        CompilerOverride hook;
        {
            const std::lock_guard lock(override_mutex);
            hook = custom_compiler;
        }
        if (hook)
            return hook(request);
    }

#ifdef _WIN32
    if (request.format == BytecodeFormat::spirv)
        return compile_with_dxc(request, true);
    if (request.format == BytecodeFormat::dxil)
        return compile_with_dxc(request, true);

    if (request.sm50_strict)
        return compile_with_fxc(request);

    const bool use_dxc = request.allow_dxc_for_dxbc && !std::getenv("XV_SHADER_FXC");
    if (use_dxc && sdk_dxc_compiler()) {
        CompileRequest dxc_req = request;
        dxc_req.log_errors = false;
        auto res = compile_with_dxc(dxc_req, false);
        if (res)
            return res;
        if (!request.allow_fxc_fallback)
            return res;
        if (static std::atomic<int> shown{0}; request.log_errors && shown++ < 4)
            std::fprintf(stderr,
                         "[Runtime] the newer compiler turned a host shader down, and the older "
                         "one is asked: %s\n",
                         res.error.c_str());
    }
    if (request.allow_fxc_fallback)
        return compile_with_fxc(request);
    return {{}, "no compiler matched request"};
#else
    if (request.sm50_strict)
        return {{}, "Shader Model 5.0 DXBC requires FXC"};
    if (auto *const create = posix_dxc_library())
        return compile_with_posix_dxc_lib(create, request);
    if (const auto cli = find_dxc_cli(); !cli.empty())
        return compile_with_posix_dxc_cli(cli, request);
    return {{}, "no host HLSL bytecode compiler available (install libdxcompiler.so or dxc)"};
#endif
}

std::vector<std::uint8_t>
compile_hlsl_timed(const CompileRequest &request,
                   const std::function<void(std::span<const std::uint8_t>)> &on_late_finish) {
    static const int seconds = [] {
        const auto *const text = std::getenv("XV_SHADER_SECONDS");
        return text ? std::max(std::atoi(text), 1) : 20;
    }();
    struct Job {
        std::mutex mutex;
        std::condition_variable finished;
        bool done = false, abandoned = false;
        std::vector<std::uint8_t> bytes;
    };
    const auto job = std::make_shared<Job>();
    const std::string owned_source(request.source);
    const std::string owned_entry(request.entry_point ? request.entry_point : "main");
    const std::string owned_name(request.source_name ? request.source_name : "console shader");
    CompileRequest async_req = request;

    const int wait_seconds = owned_source.size() > 500'000 ? std::max(seconds, 120) : seconds;
    auto run_job = [job, async_req, owned_source, owned_entry, owned_name,
                    on_late_finish]() mutable {
        async_req.source = owned_source;
        async_req.entry_point = owned_entry.c_str();
        async_req.source_name = owned_name.c_str();
        auto res = compile_hlsl(async_req);
        const std::lock_guard lock(job->mutex);
        if (job->abandoned && !res.bytecode.empty() && on_late_finish)
            on_late_finish(res.bytecode);
        job->bytes = std::move(res.bytecode);
        job->done = true;
        job->finished.notify_all();
    };
#ifdef _WIN32
    auto *const heap_fn = new decltype(run_job)(std::move(run_job));
    if (HANDLE h = CreateThread(
            nullptr, 16ull << 20,
            +[](LPVOID param) -> DWORD {
                std::unique_ptr<decltype(run_job)> fn(static_cast<decltype(run_job) *>(param));
                (*fn)();
                return 0;
            },
            heap_fn, 0, nullptr)) {
        CloseHandle(h);
    } else {
        std::unique_ptr<decltype(run_job)> fn(heap_fn);
        std::thread(std::move(*fn)).detach();
    }
#else
    std::thread(std::move(run_job)).detach();
#endif

    std::unique_lock lock(job->mutex);
    if (job->finished.wait_for(lock, std::chrono::seconds(wait_seconds), [&] { return job->done; }))
        return std::move(job->bytes);
    job->abandoned = true;
    static std::atomic<int> shown{0};
    if (shown++ < 4)
        std::fprintf(stderr,
                     "[Runtime] the host's compiler has had %d s for a console shader of %zu "
                     "characters: it draws nothing in this run%s\n",
                     wait_seconds, owned_source.size(),
                     on_late_finish ? ", and is kept for the next" : "");
    return {};
}
} // namespace xv::shader
