#include "core/settings.hpp"
#include "host/files.hpp"
#include "host/memory.hpp"
#include "host/module.hpp"
#include "host/threading.hpp"
#include "host/usage.hpp"
#include <algorithm>
#include <bit>
#include <cctype>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <windows.h>
// after windows.h, which it needs
#include <dxgi1_4.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <timeapi.h>

namespace xv::host {
namespace {
[[noreturn]] void fail(const char *operation, DWORD error = GetLastError()) {
    throw std::system_error(static_cast<int>(error), std::system_category(), operation);
}

std::wstring wide_utf8(std::string_view text) {
    if (text.empty())
        return {};
    const int count =
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (count <= 0)
        return {};
    std::wstring out(static_cast<std::size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), count);
    return out;
}

std::wstring quote_arg(const std::wstring &argument) {
    const auto last = argument.find_last_not_of(L'\\');
    const auto trailing = argument.size() - (last == std::wstring::npos ? 0 : last + 1);
    return L"\"" + argument + std::wstring(trailing, L'\\') + L"\"";
}

double gpu_share() {
    static PDH_HQUERY query = nullptr;
    static PDH_HCOUNTER counter = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        const auto path = L"\\GPU Engine(pid_" + std::to_wstring(GetCurrentProcessId()) +
                          L"_*)\\Utilization Percentage";
        if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS)
            query = nullptr;
        else if (PdhAddEnglishCounterW(query, path.c_str(), 0, &counter) != ERROR_SUCCESS)
            counter = nullptr;
    }
    if (!query || !counter || PdhCollectQueryData(query) != ERROR_SUCCESS)
        return 0;
    DWORD bytes = 0, count = 0;
    if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &bytes, &count,
                                     nullptr) != static_cast<PDH_STATUS>(PDH_MORE_DATA))
        return 0;
    std::vector<std::uint8_t> buffer(bytes);
    auto *const items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W *>(buffer.data());
    if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &bytes, &count,
                                     items) != ERROR_SUCCESS)
        return 0;
    std::vector<std::pair<std::wstring, double>> kinds;
    for (DWORD i = 0; i < count; ++i) {
        const std::wstring name = items[i].szName ? items[i].szName : L"";
        const auto at = name.find(L"engtype_");
        const auto kind = at == std::wstring::npos ? name : name.substr(at);
        const auto found = std::find_if(kinds.begin(), kinds.end(),
                                        [&](const auto &known) { return known.first == kind; });
        if (found == kinds.end())
            kinds.emplace_back(kind, items[i].FmtValue.doubleValue);
        else
            found->second += items[i].FmtValue.doubleValue;
    }
    double busiest = 0;
    for (const auto &[kind, percent] : kinds)
        busiest = std::max(busiest, percent);
    return std::min(busiest, 100.0) / 100;
}

void video_memory(std::uint64_t &used, std::uint64_t &installed) {
    static IDXGIAdapter3 *adapter = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        IDXGIFactory4 *factory = nullptr;
        IDXGIAdapter1 *first = nullptr;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            if (SUCCEEDED(factory->EnumAdapters1(0, &first))) {
                first->QueryInterface(IID_PPV_ARGS(&adapter));
                first->Release();
            }
            factory->Release();
        }
    }
    DXGI_ADAPTER_DESC1 desc{};
    DXGI_QUERY_VIDEO_MEMORY_INFO local{};
    if (!adapter || FAILED(adapter->GetDesc1(&desc)) ||
        FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)))
        return;
    used = local.CurrentUsage;
    installed = desc.DedicatedVideoMemory;
}
} // namespace

std::string_view os_name() { return "Windows"; }
std::string_view boot_executable_name() { return "xvboot.exe"; }
std::string_view launcher_executable_name() { return "xvalkyrie.exe"; }

ProcessUsage process_usage() {
    static std::mutex mutex;
    static std::uint64_t busy_before = 0, wall_before = 0;
    const auto ticks = [](const FILETIME &time) {
        return std::uint64_t{time.dwHighDateTime} << 32 | time.dwLowDateTime;
    };
    ProcessUsage usage;
    FILETIME created, ended, kernel, user, now;
    GetSystemTimeAsFileTime(&now);
    if (GetProcessTimes(GetCurrentProcess(), &created, &ended, &kernel, &user)) {
        const std::lock_guard lock(mutex);
        const auto busy = ticks(kernel) + ticks(user), wall = ticks(now);
        SYSTEM_INFO system{};
        GetSystemInfo(&system);
        if (wall_before && wall > wall_before)
            usage.processor = std::min(1.0, static_cast<double>(busy - busy_before) /
                                                (static_cast<double>(wall - wall_before) *
                                                 std::max<DWORD>(system.dwNumberOfProcessors, 1)));
        busy_before = busy;
        wall_before = wall;
    }
    PROCESS_MEMORY_COUNTERS counters{sizeof counters};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof counters))
        usage.memory = counters.WorkingSetSize;
    MEMORYSTATUSEX status{sizeof status};
    if (GlobalMemoryStatusEx(&status))
        usage.installed = status.ullTotalPhys;
    const std::lock_guard lock(mutex);
    usage.graphics = gpu_share();
    video_memory(usage.video_memory, usage.video_installed);
    return usage;
}

std::filesystem::path executable_directory() {
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return std::filesystem::path(path).parent_path();
}

std::filesystem::path user_config_directory() {
    const auto *const base = _wgetenv(L"APPDATA");
    const auto *const home = _wgetenv(L"USERPROFILE");
    const auto folder = base && *base   ? std::filesystem::path(base)
                        : home && *home ? std::filesystem::path(home)
                                        : std::filesystem::current_path();
    return folder / "xvalkyrie";
}

std::filesystem::path user_cache_directory() { return user_config_directory() / "cache"; }

std::string current_user_name() {
    wchar_t user[257] = L"";
    DWORD size = 257;
    GetUserNameW(user, &size);
    std::string name;
    for (const wchar_t *c = user; *c && name.size() < 32; ++c)
        if (*c < 0x80 && (std::isalnum(*c) || *c == ' ' || *c == '-' || *c == '_'))
            name += static_cast<char>(*c);
    return trim(name);
}

std::string system_locale_name() {
    wchar_t wide[LOCALE_NAME_MAX_LENGTH] = L"";
    GetUserDefaultLocaleName(wide, LOCALE_NAME_MAX_LENGTH);
    std::string name;
    for (const wchar_t *c = wide; *c; ++c)
        name += static_cast<char>(*c);
    return name;
}

bool set_environment_variable(const std::string &name, const std::string &value) {
    return _putenv_s(name.c_str(), value.c_str()) == 0;
}

std::uint32_t run_beside(std::string_view name, const std::vector<std::string> &arguments,
                         std::atomic<void *> &process,
                         const std::function<void(std::string_view)> &output) {
    const auto path = (executable_directory() / utf8_path(name)).wstring();
    auto command = L"\"" + path + L"\"";
    for (const auto &argument : arguments)
        command += L" " + quote_arg(wide_utf8(argument));

    static const HANDLE job = [] {
        const auto handle = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (handle)
            SetInformationJobObject(handle, JobObjectExtendedLimitInformation, &limits,
                                    sizeof limits);
        return handle;
    }();
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof startup;
    PROCESS_INFORMATION child{};
    DWORD flags = CREATE_SUSPENDED | (GetConsoleWindow() ? 0 : CREATE_NO_WINDOW);
    HANDLE read = nullptr, write = nullptr;
    std::vector<std::byte> attributes;
    if (output) {
        SECURITY_ATTRIBUTES inherited{sizeof inherited, nullptr, TRUE};
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        attributes.resize(size);
        startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
        if (!CreatePipe(&read, &write, &inherited, 1 << 16) ||
            !SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0) ||
            !InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size) ||
            !UpdateProcThreadAttribute(startup.lpAttributeList, 0,
                                       PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &write, sizeof write,
                                       nullptr, nullptr))
            fail("Cannot make the pipe for the output of a process");
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdOutput = startup.StartupInfo.hStdError = write;
        flags |= EXTENDED_STARTUPINFO_PRESENT;
    }
    const bool started =
        CreateProcessW(path.c_str(), command.data(), nullptr, nullptr, output ? TRUE : FALSE, flags,
                       nullptr, nullptr, &startup.StartupInfo, &child);
    const auto error = GetLastError();
    if (output) {
        DeleteProcThreadAttributeList(startup.lpAttributeList);
        CloseHandle(write);
    }
    if (!started) {
        if (read)
            CloseHandle(read);
        throw std::system_error(static_cast<int>(error), std::system_category(),
                                "Cannot start " + std::string(name));
    }
    if (job)
        AssignProcessToJobObject(job, child.hProcess);
    ResumeThread(child.hThread);
    CloseHandle(child.hThread);
    process = child.hProcess;
    if (output) {
        char buffer[8192];
        DWORD count = 0;
        while (ReadFile(read, buffer, sizeof buffer, &count, nullptr) && count)
            output({buffer, count});
        CloseHandle(read);
    }
    WaitForSingleObject(child.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(child.hProcess, &code);
    process = nullptr;
    CloseHandle(child.hProcess);
    return code;
}

void end_process(void *process) {
    if (process)
        TerminateProcess(process, 0);
}

void end_now(std::uint32_t code) {
    TerminateProcess(GetCurrentProcess(), code);
    std::abort();
}

std::string status_text(std::uint32_t code) {
    static constexpr std::pair<std::uint32_t, const char *> exceptions[] = {
        {EXCEPTION_ACCESS_VIOLATION, "Access violation"},
        {EXCEPTION_STACK_OVERFLOW, "Stack overflow"},
        {EXCEPTION_ILLEGAL_INSTRUCTION, "Illegal instruction"},
        {EXCEPTION_PRIV_INSTRUCTION, "Privileged instruction"},
        {EXCEPTION_INT_DIVIDE_BY_ZERO, "Integer division by zero"},
        {EXCEPTION_BREAKPOINT, "Breakpoint"},
        {EXCEPTION_IN_PAGE_ERROR, "In-page error"},
        {EXCEPTION_ARRAY_BOUNDS_EXCEEDED, "Array bounds exceeded"},
        {EXCEPTION_DATATYPE_MISALIGNMENT, "Datatype misalignment"},
        {EXCEPTION_NONCONTINUABLE_EXCEPTION, "Noncontinuable exception"},
        {0xC0000409u, "Fail fast (stack buffer overrun or __fastfail)"},
        {0xC0000374u, "Heap corruption"},
        {0xE06D7363u, "Unhandled C++ exception"},
        {0xC000013Au, "Ended from its console (Ctrl+C)"},
    };
    for (const auto &[value, name] : exceptions)
        if (value == code)
            return name;
    wchar_t message[512];
    const auto length = FormatMessageW(
        FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        GetModuleHandleW(L"ntdll.dll"), code, 0, message, 512, nullptr);
    std::wstring text(message, length);
    if (code < 0x80000000u || text.empty() || text.find(L'%') != std::wstring::npos)
        return {};
    if (text.front() == L'{')
        if (const auto end = text.find(L'}'); end != std::wstring::npos)
            text = text.substr(1, end - 1) + L". " + text.substr(end + 1);
    std::wstring line;
    for (const auto c : text)
        if (c != L'\r' && c != L'\n')
            line += c;
        else if (!line.empty() && line.back() != L' ')
            line += L' ';
    while (!line.empty() && line.back() == L' ')
        line.pop_back();
    return path_utf8(std::filesystem::path(line));
}

bool show_in_file_manager(const std::filesystem::path &path) {
    std::error_code error;
    if (std::filesystem::is_directory(path, error))
        return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"explore", path.c_str(), nullptr,
                                                       nullptr, SW_SHOWNORMAL)) > 32;
    const auto select = L"/select,\"" + path.wstring() + L"\"";
    return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", L"explorer.exe",
                                                   select.c_str(), nullptr, SW_SHOWNORMAL)) > 32;
}

std::filesystem::path create_desktop_shortcut(std::string_view name, std::string_view program,
                                              const std::vector<std::string> &arguments) {
    auto file = wide_utf8(name);
    for (auto &c : file)
        if (c < 32 || std::wstring_view(L"<>:\"/\\|?*").find(c) != std::wstring_view::npos)
            c = L'_';
    if (file.empty())
        return {};
    wchar_t *desktop = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktop)))
        return {};
    const auto shortcut = std::filesystem::path(desktop) / (file + L".lnk");
    CoTaskMemFree(desktop);

    std::wstring args_line;
    for (const auto &arg : arguments) {
        if (!args_line.empty())
            args_line += L' ';
        args_line += quote_arg(wide_utf8(arg));
    }
    const auto wide_name = wide_utf8(name);
    const auto target = executable_directory() / utf8_path(program);
    const bool initialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
    IShellLinkW *link = nullptr;
    IPersistFile *saved = nullptr;
    const bool made = SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                                 IID_PPV_ARGS(&link))) &&
                      SUCCEEDED(link->SetPath(target.c_str())) &&
                      SUCCEEDED(link->SetArguments(args_line.c_str())) &&
                      SUCCEEDED(link->SetWorkingDirectory(target.parent_path().c_str())) &&
                      SUCCEEDED(link->SetDescription(wide_name.c_str())) &&
                      SUCCEEDED(link->SetShowCmd(SW_SHOWMINNOACTIVE)) &&
                      SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&saved))) &&
                      SUCCEEDED(saved->Save(shortcut.c_str(), TRUE));
    if (saved)
        saved->Release();
    if (link)
        link->Release();
    if (initialized)
        CoUninitialize();
    return made ? shortcut : std::filesystem::path{};
}

bool open_with_host(const std::filesystem::path &path) {
    return reinterpret_cast<INT_PTR>(
               ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
}

namespace {
void check_path(const std::filesystem::path &path) {
    if (path.empty() || path.native().find('\0') != std::filesystem::path::string_type::npos)
        throw std::invalid_argument("Expected nonempty path without embedded NUL");
}

std::size_t checked_size(std::uintmax_t bytes, std::size_t limit) {
    if (bytes > limit)
        throw std::length_error("File exceeds configured byte limit");
    return static_cast<std::size_t>(bytes);
}

class Handle {
  public:
    explicit Handle(HANDLE h, const char *operation) : value(h) {
        if (!h || h == INVALID_HANDLE_VALUE)
            fail(operation);
    }
    ~Handle() { CloseHandle(value); }
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;
    HANDLE value;
};

Handle open_input(const std::filesystem::path &path) {
    check_path(path);
    return Handle(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr),
                  "CreateFileW");
}

std::size_t input_size(const Handle &file, std::size_t limit) {
    if (GetFileType(file.value) != FILE_TYPE_DISK)
        throw std::invalid_argument("Expected a regular host file");
    LARGE_INTEGER size;
    if (!GetFileSizeEx(file.value, &size))
        fail("GetFileSizeEx");
    if (size.QuadPart < 0)
        throw std::runtime_error("Invalid host file size");
    return checked_size(static_cast<std::uintmax_t>(size.QuadPart), limit);
}

std::vector<std::uint8_t> read_leading(const Handle &file, std::size_t count) {
    std::vector<std::uint8_t> bytes(count);
    std::size_t pos = 0;
    while (pos < bytes.size()) {
        DWORD got;
        const auto chunk = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - pos, 1 << 20));
        if (!ReadFile(file.value, bytes.data() + pos, chunk, &got, nullptr))
            fail("ReadFile");
        if (!got)
            throw std::runtime_error("Host file truncated during read");
        pos += got;
    }
    return bytes;
}
} // namespace

std::size_t page_size() {
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwPageSize;
}

Reservation::Reservation(std::size_t bytes) : page_(page_size()) {
    if (!bytes || bytes > std::numeric_limits<std::size_t>::max() - (page_ - 1))
        throw std::invalid_argument("Invalid host reservation size");
    size_ = ((bytes + page_ - 1) / page_) * page_;
    address_ = static_cast<std::byte *>(VirtualAlloc(nullptr, size_, MEM_RESERVE, PAGE_NOACCESS));
    if (!address_)
        fail("VirtualAlloc reserve");
}

Reservation::~Reservation() { VirtualFree(address_, 0, MEM_RELEASE); }

void Reservation::commit() {
    if (committed_)
        throw std::logic_error("Reservation is already committed");
    if (!VirtualAlloc(address_, size_, MEM_COMMIT, PAGE_READWRITE))
        fail("VirtualAlloc commit");
    committed_ = true;
}

void Reservation::protect(std::size_t offset, std::size_t length, Access access) {
    if (!committed_)
        throw std::logic_error("Reservation is not committed");
    if (!length || offset % page_ || length % page_ || offset > size_ || length > size_ - offset)
        throw std::invalid_argument("Protection requires whole pages inside the reservation");
    DWORD flags, previous;
    switch (access) {
    case Access::none:
        flags = PAGE_NOACCESS;
        break;
    case Access::read:
        flags = PAGE_READONLY;
        break;
    case Access::read_write:
        flags = PAGE_READWRITE;
        break;
    case Access::read_execute:
        flags = PAGE_EXECUTE_READ;
        break;
    default:
        throw std::invalid_argument("Unknown host page access");
    }
    if (!VirtualProtect(address_ + offset, length, flags, &previous))
        fail("VirtualProtect");
}

std::vector<std::uint8_t> read_snapshot(const std::filesystem::path &path, std::size_t limit) {
    const auto file = open_input(path);
    return read_leading(file, input_size(file, limit));
}

Prefix read_prefix(const std::filesystem::path &path, std::size_t count) {
    const auto file = open_input(path);
    const auto size = input_size(file, std::numeric_limits<std::size_t>::max());
    return {read_leading(file, std::min(size, count)), size};
}

FileMapping::FileMapping(const std::filesystem::path &path, std::size_t limit) {
    const auto file = open_input(path);
    const auto size = input_size(file, limit);
    if (size) {
        Handle mapping(CreateFileMappingW(file.value, nullptr, PAGE_READONLY, 0, 0, nullptr),
                       "CreateFileMappingW");
        const auto *address = MapViewOfFile(mapping.value, FILE_MAP_READ, 0, 0, size);
        if (!address)
            fail("MapViewOfFile");
        bytes_ = {static_cast<const std::uint8_t *>(address), size};
    }
}

FileMapping::~FileMapping() {
    if (!bytes_.empty())
        UnmapViewOfFile(bytes_.data());
}

ThreadSlot::ThreadSlot() : key_(TlsAlloc()) {
    if (key_ == TLS_OUT_OF_INDEXES)
        fail("TlsAlloc");
}

ThreadSlot::~ThreadSlot() { TlsFree(static_cast<DWORD>(key_)); }

void ThreadSlot::set(void *value) {
    if (!TlsSetValue(static_cast<DWORD>(key_), value))
        fail("TlsSetValue");
}

void *ThreadSlot::get() const {
    auto value = TlsGetValue(static_cast<DWORD>(key_));
    if (!value) {
        if (DWORD error = GetLastError())
            fail("TlsGetValue", error);
    }
    return value;
}

TimerResolution::TimerResolution(std::uint32_t milliseconds) {
    PROCESS_POWER_THROTTLING_STATE throttling{};
    throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    throttling.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    throttling.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling,
                          sizeof throttling);
    if (timeBeginPeriod(milliseconds) == TIMERR_NOERROR)
        milliseconds_ = milliseconds;
}

TimerResolution::~TimerResolution() {
    if (milliseconds_)
        timeEndPeriod(milliseconds_);
}

NativeModule::NativeModule(const std::filesystem::path &path) {
    check_path(path);
    if (!path.is_absolute())
        throw std::invalid_argument("Trusted host module path must be absolute");
    handle_ = LoadLibraryExW(path.c_str(), nullptr,
                             LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!handle_)
        fail("LoadLibraryExW");
}

NativeModule::~NativeModule() { FreeLibrary(static_cast<HMODULE>(handle_)); }

NativeModule::Function NativeModule::function(const char *name) const {
    if (!name || !*name)
        throw std::invalid_argument("Expected a host function name");
    auto address = GetProcAddress(static_cast<HMODULE>(handle_), name);
    if (!address)
        fail("GetProcAddress");
    return std::bit_cast<Function>(address);
}
} // namespace xv::host
