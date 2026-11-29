#include "host/session_log.hpp"
#include "core/settings.hpp"
#include <atomic>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <io.h>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <windows.h>

namespace xv::host {
namespace {
std::atomic<bool> active{false};

std::filesystem::path log_path(const std::filesystem::path &directory) {
    std::filesystem::create_directories(directory);
    const auto now = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &now);
    char name[32];
    std::strftime(name, sizeof name, "%Y-%m-%d_%H-%M-%S", &local);
    for (int count = 1;; ++count) {
        const auto path =
            directory / (name + (count > 1 ? "_" + std::to_string(count) : std::string()) + ".log");
        const auto file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                      CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            CloseHandle(file);
            return path;
        }
        if (GetLastError() != ERROR_FILE_EXISTS || count == 100)
            throw std::runtime_error("Cannot create the session log");
    }
}

HANDLE inheritable(HANDLE handle) {
    HANDLE copy = nullptr;
    if (!handle || handle == INVALID_HANDLE_VALUE ||
        !DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &copy, 0, TRUE,
                         DUPLICATE_SAME_ACCESS))
        return nullptr;
    return copy;
}

std::wstring number(HANDLE handle) {
    return std::to_wstring(reinterpret_cast<std::uintptr_t>(handle));
}

void point_at(DWORD which, std::FILE *stream, HANDLE write) {
    const HANDLE before = GetStdHandle(which);
    SetStdHandle(which, write);
    if (_fileno(stream) < 0)
        std::freopen("NUL", "w", stream);
    _dup2(_open_osfhandle(reinterpret_cast<intptr_t>(write), _O_BINARY), _fileno(stream));
    std::setvbuf(stream, nullptr, _IONBF, 0);
    HANDLE stale[8];
    int count = 0;
    for (; count < 8; ++count) {
        if (!DuplicateHandle(GetCurrentProcess(), write, GetCurrentProcess(), &stale[count], 0,
                             FALSE, DUPLICATE_SAME_ACCESS))
            break;
        if (stale[count] == before)
            break;
    }
    for (int index = 0; index < count; ++index)
        CloseHandle(stale[index]);
}

void copy(HANDLE read, HANDLE file, HANDLE original) {
    char buffer[8192];
    DWORD count = 0, written = 0;
    while (ReadFile(read, buffer, sizeof buffer, &count, nullptr) && count) {
        WriteFile(file, buffer, count, &written, nullptr);
        if (original)
            WriteFile(original, buffer, count, &written, nullptr);
    }
}
} // namespace

void use_parent_console() {
    const auto leads_nowhere = [](DWORD which) {
        const auto handle = GetStdHandle(which);
        return !handle || handle == INVALID_HANDLE_VALUE;
    };
    if (!(leads_nowhere(STD_OUTPUT_HANDLE) || leads_nowhere(STD_ERROR_HANDLE)) ||
        !AttachConsole(ATTACH_PARENT_PROCESS))
        return;
    const std::pair<DWORD, std::FILE *> streams[] = {{STD_OUTPUT_HANDLE, stdout},
                                                     {STD_ERROR_HANDLE, stderr}};
    for (const auto &[which, stream] : streams) {
        std::FILE *opened = nullptr;
        if (!leads_nowhere(which) || freopen_s(&opened, "CONOUT$", "w", stream))
            continue;
        std::setvbuf(stream, nullptr, _IONBF, 0);
        SetStdHandle(which, reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stream))));
    }
}

std::filesystem::path start_session_log(const std::filesystem::path &directory) {
    if (active.exchange(true))
        throw std::logic_error("The session log is already running");
    const auto path = log_path(directory);
    std::fflush(nullptr);
    HANDLE read[2] = {}, write[2] = {};
    for (int stream = 0; stream < 2; ++stream) {
        if (!CreatePipe(&read[stream], &write[stream], nullptr, 1 << 20) ||
            !SetHandleInformation(read[stream], HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT))
            throw std::runtime_error("Cannot create the session log pipes");
    }
    const HANDLE originals[2] = {inheritable(GetStdHandle(STD_OUTPUT_HANDLE)),
                                 inheritable(GetStdHandle(STD_ERROR_HANDLE))};
    std::wstring executable(32768, L'\0');
    executable.resize(
        GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size())));
    auto command = L"\"" + executable + L"\" " +
                   std::wstring(std::begin(helper_option), std::end(helper_option) - 1) + L" \"" +
                   path.wstring() + L"\"";
    for (const auto handle : {read[0], read[1], originals[0], originals[1]})
        command += L" " + number(handle);
    STARTUPINFOW startup{sizeof startup};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE, 0, nullptr,
                        nullptr, &startup, &process)) {
        active = false;
        throw std::runtime_error("Cannot start the session log helper");
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    for (const auto handle : {read[0], read[1], originals[0], originals[1]})
        if (handle)
            CloseHandle(handle);
    point_at(STD_OUTPUT_HANDLE, stdout, write[0]);
    point_at(STD_ERROR_HANDLE, stderr, write[1]);
    return path;
}

int session_log_helper(const std::vector<std::string> &arguments) {
    if (arguments.size() != 5)
        return 2;
    const auto handle = [&](std::size_t index) {
        return reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(std::stoull(arguments[index])));
    };
    const auto path = utf8_path(arguments[0]);
    const auto file =
        CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return 1;
    std::thread errors(copy, handle(2), file, handle(4));
    copy(handle(1), file, handle(3));
    errors.join();
    CloseHandle(file);
    return 0;
}
} // namespace xv::host
