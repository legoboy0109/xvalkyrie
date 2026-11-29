#include "core/settings.hpp"
#include "host/files.hpp"
#include "host/memory.hpp"
#include "host/module.hpp"
#include "host/threading.hpp"
#include "host/usage.hpp"
#include <algorithm>
#include <bit>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <limits>
#include <mutex>
#include <pthread.h>
#include <pwd.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

namespace xv::host {
namespace {
constexpr std::uint32_t signal_exit_flag = 0x80000000u;

[[noreturn]] void fail(const char *operation, int error = errno) {
    throw std::system_error(error, std::system_category(), operation);
}

std::filesystem::path home_directory() {
    if (const char *const home = std::getenv("HOME"); home && *home)
        return utf8_path(home);
    if (const auto *const pw = getpwuid(getuid()); pw && pw->pw_dir && *pw->pw_dir)
        return utf8_path(pw->pw_dir);
    return std::filesystem::current_path();
}

std::string shell_escape(std::string_view arg) {
    if (arg.find_first_of(" \t\n\"'\\$`!*?[](){};&|<>") == std::string_view::npos && !arg.empty())
        return std::string(arg);
    std::string out = "\"";
    for (const char c : arg) {
        if (c == '"' || c == '\\' || c == '$' || c == '`')
            out += '\\';
        out += c;
    }
    out += '"';
    return out;
}

bool spawn_detached(const char *program, const std::vector<std::string> &args) {
    const pid_t pid = fork();
    if (pid < 0)
        return false;
    if (pid == 0) {
        setsid();
        const int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO)
                close(devnull);
        }
        std::vector<char *> argv;
        argv.push_back(const_cast<char *>(program));
        for (const auto &arg : args)
            argv.push_back(const_cast<char *>(arg.c_str()));
        argv.push_back(nullptr);
        execvp(program, argv.data());
        _exit(127);
    }
    return true;
}

void check_path(const std::filesystem::path &path) {
    if (path.empty() || path.native().find('\0') != std::filesystem::path::string_type::npos)
        throw std::invalid_argument("Expected nonempty path without embedded NUL");
}

std::size_t checked_size(std::uintmax_t bytes, std::size_t limit) {
    if (bytes > limit)
        throw std::length_error("File exceeds configured byte limit");
    return static_cast<std::size_t>(bytes);
}

class Fd {
  public:
    explicit Fd(int fd, const char *operation) : value(fd) {
        if (fd < 0)
            fail(operation);
    }
    ~Fd() {
        if (value >= 0)
            close(value);
    }
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
    int value;
};

Fd open_input(const std::filesystem::path &path) {
    check_path(path);
    return Fd(open(path.c_str(), O_RDONLY | O_CLOEXEC), "open");
}

std::size_t input_size(const Fd &file, std::size_t limit) {
    struct stat st {};
    if (fstat(file.value, &st) != 0)
        fail("fstat");
    if (!S_ISREG(st.st_mode))
        throw std::invalid_argument("Expected a regular host file");
    if (st.st_size < 0)
        throw std::runtime_error("Invalid host file size");
    return checked_size(static_cast<std::uintmax_t>(st.st_size), limit);
}

std::vector<std::uint8_t> read_leading(const Fd &file, std::size_t count) {
    std::vector<std::uint8_t> bytes(count);
    std::size_t pos = 0;
    while (pos < bytes.size()) {
        const auto chunk = std::min<std::size_t>(bytes.size() - pos, 1 << 20);
        const ssize_t got = read(file.value, bytes.data() + pos, chunk);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            fail("read");
        }
        if (got == 0)
            throw std::runtime_error("Host file truncated during read");
        pos += static_cast<std::size_t>(got);
    }
    return bytes;
}
} // namespace

std::string_view os_name() {
#ifdef __linux__
    return "Linux";
#elif defined(__APPLE__)
    return "macOS";
#else
    return "POSIX";
#endif
}

std::string_view boot_executable_name() { return "xvboot"; }
std::string_view launcher_executable_name() { return "xvalkyrie"; }

ProcessUsage process_usage() {
    static std::mutex mutex;
    static std::uint64_t proc_ticks_before = 0, total_ticks_before = 0;
    ProcessUsage usage;
#ifdef __linux__
    {
        std::ifstream stat_file("/proc/self/stat");
        std::string content;
        std::getline(stat_file, content);
        const auto rparen = content.rfind(')');
        if (rparen != std::string::npos && rparen + 2 < content.size()) {
            std::istringstream fields(content.substr(rparen + 2));
            std::string dummy;
            std::uint64_t utime = 0, stime = 0;
            for (int i = 0; i < 11; ++i)
                fields >> dummy;
            fields >> utime >> stime;

            std::ifstream sys_stat("/proc/stat");
            std::string cpu_label;
            std::uint64_t total = 0, part = 0;
            if (sys_stat >> cpu_label && cpu_label == "cpu") {
                std::string rest;
                std::getline(sys_stat, rest);
                std::istringstream nums(rest);
                while (nums >> part)
                    total += part;
            }
            const std::lock_guard lock(mutex);
            const auto busy = utime + stime;
            if (total_ticks_before && total > total_ticks_before && busy >= proc_ticks_before) {
                usage.processor =
                    std::min(1.0, static_cast<double>(busy - proc_ticks_before) /
                                      static_cast<double>(total - total_ticks_before));
            }
            proc_ticks_before = busy;
            total_ticks_before = total;
        }
    }
    {
        std::ifstream statm("/proc/self/statm");
        std::uint64_t size_pages = 0, resident_pages = 0;
        if (statm >> size_pages >> resident_pages)
            usage.memory = resident_pages * page_size();
    }
    {
        std::ifstream meminfo("/proc/meminfo");
        std::string key, unit;
        std::uint64_t kb = 0;
        while (meminfo >> key >> kb) {
            std::getline(meminfo, unit);
            if (key == "MemTotal:") {
                usage.installed = kb * 1024;
                break;
            }
        }
    }
#endif
    return usage;
}

std::filesystem::path executable_directory() {
#ifdef __linux__
    std::vector<char> buffer(4096, '\0');
    const ssize_t len = readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
    if (len > 0) {
        buffer[static_cast<std::size_t>(len)] = '\0';
        return std::filesystem::path(buffer.data()).parent_path();
    }
#endif
    return std::filesystem::current_path();
}

std::filesystem::path user_config_directory() {
    if (const char *const xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg)
        return utf8_path(xdg) / "xvalkyrie";
    return home_directory() / ".config" / "xvalkyrie";
}

std::filesystem::path user_cache_directory() {
    if (const char *const xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg)
        return utf8_path(xdg) / "xvalkyrie";
    return home_directory() / ".cache" / "xvalkyrie";
}

std::string current_user_name() {
    const char *user = std::getenv("USER");
    if (!user || !*user)
        user = std::getenv("LOGNAME");
    std::string raw = user ? user : "";
    if (raw.empty()) {
        if (const auto *const pw = getpwuid(getuid()); pw && pw->pw_name)
            raw = pw->pw_name;
    }
    std::string name;
    for (const unsigned char c : raw) {
        if (name.size() >= 32)
            break;
        if (c < 0x80 && (std::isalnum(c) || c == ' ' || c == '-' || c == '_'))
            name += static_cast<char>(c);
    }
    return trim(name);
}

std::string system_locale_name() {
    const char *raw = std::getenv("LC_ALL");
    if (!raw || !*raw)
        raw = std::getenv("LC_MESSAGES");
    if (!raw || !*raw)
        raw = std::getenv("LANG");
    if (!raw || !*raw)
        return "en-US";
    std::string tag(raw);
    if (const auto dot = tag.find('.'); dot != std::string::npos)
        tag.resize(dot);
    if (const auto at = tag.find('@'); at != std::string::npos)
        tag.resize(at);
    std::replace(tag.begin(), tag.end(), '_', '-');
    if (tag == "C" || tag == "POSIX")
        return "en-US";
    return tag;
}

bool set_environment_variable(const std::string &name, const std::string &value) {
    return setenv(name.c_str(), value.c_str(), 1) == 0;
}

std::uint32_t run_beside(std::string_view name, const std::vector<std::string> &arguments,
                         std::atomic<void *> &process,
                         const std::function<void(std::string_view)> &output) {
    const auto program = executable_directory() / utf8_path(name);
    int pipe_fds[2] = {-1, -1};
    if (output && pipe(pipe_fds) != 0)
        fail("Cannot create pipe for child process output");

    const pid_t pid = fork();
    if (pid < 0) {
        const int err = errno;
        if (output) {
            close(pipe_fds[0]);
            close(pipe_fds[1]);
        }
        fail("fork", err);
    }
    if (pid == 0) {
#ifdef __linux__
        prctl(PR_SET_PDEATHSIG, SIGTERM);
#endif
        if (output) {
            close(pipe_fds[0]);
            dup2(pipe_fds[1], STDOUT_FILENO);
            dup2(pipe_fds[1], STDERR_FILENO);
            if (pipe_fds[1] > STDERR_FILENO)
                close(pipe_fds[1]);
        }
        const auto prog_str = program.string();
        std::vector<char *> argv;
        argv.reserve(arguments.size() + 2);
        argv.push_back(const_cast<char *>(prog_str.c_str()));
        for (const auto &arg : arguments)
            argv.push_back(const_cast<char *>(arg.c_str()));
        argv.push_back(nullptr);
        execv(prog_str.c_str(), argv.data());
        _exit(127);
    }

    process = reinterpret_cast<void *>(static_cast<std::intptr_t>(pid));
    if (output) {
        close(pipe_fds[1]);
        char buffer[8192];
        for (;;) {
            const ssize_t got = read(pipe_fds[0], buffer, sizeof buffer);
            if (got > 0)
                output({buffer, static_cast<std::size_t>(got)});
            else if (got == 0 || errno != EINTR)
                break;
        }
        close(pipe_fds[0]);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR)
            break;
    }
    process = nullptr;
    if (WIFEXITED(status))
        return static_cast<std::uint32_t>(WEXITSTATUS(status));
    if (WIFSIGNALED(status))
        return signal_exit_flag | static_cast<std::uint32_t>(WTERMSIG(status));
    return 1;
}

void end_process(void *process) {
    const auto pid = static_cast<pid_t>(reinterpret_cast<std::intptr_t>(process));
    if (pid > 0)
        kill(pid, SIGTERM);
}

void end_now(std::uint32_t code) { _exit(static_cast<int>(code & 0xffu)); }

std::string status_text(std::uint32_t code) {
    if ((code & signal_exit_flag) == 0)
        return {};
    switch (static_cast<int>(code & ~signal_exit_flag)) {
    case SIGSEGV:
        return "Segmentation fault (SIGSEGV)";
    case SIGABRT:
        return "Aborted (SIGABRT)";
    case SIGILL:
        return "Illegal instruction (SIGILL)";
    case SIGFPE:
        return "Floating-point exception (SIGFPE)";
    case SIGBUS:
        return "Bus error (SIGBUS)";
    case SIGTRAP:
        return "Trace/breakpoint trap (SIGTRAP)";
    case SIGTERM:
        return "Terminated (SIGTERM)";
    case SIGKILL:
        return "Killed (SIGKILL)";
    case SIGINT:
        return "Interrupted (SIGINT)";
    default:
        return "Terminated by signal " + std::to_string(code & ~signal_exit_flag);
    }
}

bool show_in_file_manager(const std::filesystem::path &path) {
    std::error_code error;
    const auto folder = std::filesystem::is_directory(path, error) ? path : path.parent_path();
    if (folder.empty())
        return false;
    return spawn_detached("xdg-open", {folder.string()});
}

std::filesystem::path create_desktop_shortcut(std::string_view name, std::string_view program,
                                              const std::vector<std::string> &arguments) {
    std::string clean(name);
    for (char &c : clean)
        if (static_cast<unsigned char>(c) < 32 ||
            std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos)
            c = '_';
    if (clean.empty())
        return {};
    const auto desktop = home_directory() / "Desktop";
    std::error_code error;
    if (!std::filesystem::is_directory(desktop, error))
        return {};
    const auto target = executable_directory() / utf8_path(program);
    std::string exec_line = shell_escape(path_utf8(target));
    for (const auto &arg : arguments)
        exec_line += " " + shell_escape(arg);

    std::string content = "[Desktop Entry]\n"
                          "Type=Application\n"
                          "Name=" +
                          std::string(name) +
                          "\n"
                          "Exec=" +
                          exec_line +
                          "\n"
                          "Path=" +
                          path_utf8(target.parent_path()) +
                          "\n"
                          "Terminal=false\n"
                          "Categories=Game;Emulator;\n";

    const auto shortcut = desktop / (clean + ".desktop");
    try {
        atomic_write_file(shortcut, content);
        chmod(shortcut.c_str(), 0755);
        return shortcut;
    } catch (const std::exception &) {
        return {};
    }
}

bool open_with_host(const std::filesystem::path &path) {
    return spawn_detached("xdg-open", {path.string()});
}

std::size_t page_size() {
    const long size = sysconf(_SC_PAGESIZE);
    return size > 0 ? static_cast<std::size_t>(size) : 4096u;
}

Reservation::Reservation(std::size_t bytes) : page_(page_size()) {
    if (!bytes || bytes > std::numeric_limits<std::size_t>::max() - (page_ - 1))
        throw std::invalid_argument("Invalid host reservation size");
    size_ = ((bytes + page_ - 1) / page_) * page_;
    void *mapped = mmap(nullptr, size_, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapped == MAP_FAILED)
        fail("mmap reserve");
    address_ = static_cast<std::byte *>(mapped);
}

Reservation::~Reservation() {
    if (address_)
        munmap(address_, size_);
}

void Reservation::commit() {
    if (committed_)
        throw std::logic_error("Reservation is already committed");
    if (mprotect(address_, size_, PROT_READ | PROT_WRITE) != 0)
        fail("mprotect commit");
    committed_ = true;
}

void Reservation::protect(std::size_t offset, std::size_t length, Access access) {
    if (!committed_)
        throw std::logic_error("Reservation is not committed");
    if (!length || offset % page_ || length % page_ || offset > size_ || length > size_ - offset)
        throw std::invalid_argument("Protection requires whole pages inside the reservation");
    int prot = PROT_NONE;
    switch (access) {
    case Access::none:
        prot = PROT_NONE;
        break;
    case Access::read:
        prot = PROT_READ;
        break;
    case Access::read_write:
        prot = PROT_READ | PROT_WRITE;
        break;
    case Access::read_execute:
        prot = PROT_READ | PROT_EXEC;
        break;
    default:
        throw std::invalid_argument("Unknown host page access");
    }
    if (mprotect(address_ + offset, length, prot) != 0)
        fail("mprotect");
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
        void *mapped = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, file.value, 0);
        if (mapped == MAP_FAILED)
            fail("mmap file");
        bytes_ = {static_cast<const std::uint8_t *>(mapped), size};
    }
}

FileMapping::~FileMapping() {
    if (!bytes_.empty())
        munmap(const_cast<std::uint8_t *>(bytes_.data()), bytes_.size());
}

ThreadSlot::ThreadSlot() {
    pthread_key_t k{};
    if (const int err = pthread_key_create(&k, nullptr); err != 0)
        fail("pthread_key_create", err);
    key_ = static_cast<std::uintptr_t>(k);
}

ThreadSlot::~ThreadSlot() { pthread_key_delete(static_cast<pthread_key_t>(key_)); }

void ThreadSlot::set(void *value) {
    if (const int err = pthread_setspecific(static_cast<pthread_key_t>(key_), value); err != 0)
        fail("pthread_setspecific", err);
}

void *ThreadSlot::get() const { return pthread_getspecific(static_cast<pthread_key_t>(key_)); }

TimerResolution::TimerResolution(std::uint32_t) {}
TimerResolution::~TimerResolution() = default;

NativeModule::NativeModule(const std::filesystem::path &path) {
    check_path(path);
    if (!path.is_absolute())
        throw std::invalid_argument("Trusted host module path must be absolute");
    handle_ = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle_)
        throw std::runtime_error(std::string("dlopen failed: ") + (dlerror() ? dlerror() : ""));
}

NativeModule::~NativeModule() {
    if (handle_)
        dlclose(handle_);
}

NativeModule::Function NativeModule::function(const char *name) const {
    if (!name || !*name)
        throw std::invalid_argument("Expected a host function name");
    dlerror();
    void *address = dlsym(handle_, name);
    if (!address) {
        const char *err = dlerror();
        throw std::runtime_error(std::string("dlsym failed: ") + (err ? err : name));
    }
    return std::bit_cast<Function>(address);
}
} // namespace xv::host
