#include "host/session_log.hpp"
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>

namespace xv::host {
namespace {
std::atomic<bool> active{false};

int create_unique_log(const std::filesystem::path &directory, std::filesystem::path &out_path) {
    std::filesystem::create_directories(directory);
    const auto now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    char name[32];
    std::strftime(name, sizeof name, "%Y-%m-%d_%H-%M-%S", &local);
    for (int count = 1; count <= 100; ++count) {
        const auto candidate =
            directory / (name + (count > 1 ? "_" + std::to_string(count) : std::string()) + ".log");
        const int fd = open(candidate.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd >= 0) {
            out_path = candidate;
            return fd;
        }
        if (errno != EEXIST)
            break;
    }
    throw std::runtime_error("Cannot create the session log");
}

void write_all(int fd, const char *data, std::size_t len) {
    std::size_t pos = 0;
    while (pos < len) {
        const ssize_t n = write(fd, data + pos, len - pos);
        if (n > 0)
            pos += static_cast<std::size_t>(n);
        else if (n < 0 && errno == EINTR)
            continue;
        else
            break;
    }
}

void copy_stream(int read_fd, int log_fd, int original_fd) {
    char buffer[8192];
    for (;;) {
        const ssize_t got = read(read_fd, buffer, sizeof buffer);
        if (got > 0) {
            write_all(log_fd, buffer, static_cast<std::size_t>(got));
            if (original_fd >= 0)
                write_all(original_fd, buffer, static_cast<std::size_t>(got));
        } else if (got == 0 || errno != EINTR) {
            break;
        }
    }
    close(read_fd);
    if (original_fd >= 0)
        close(original_fd);
}
} // namespace

void use_parent_console() {}

std::filesystem::path start_session_log(const std::filesystem::path &directory) {
    if (active.exchange(true))
        throw std::logic_error("The session log is already running");
    std::filesystem::path path;
    const int log_fd = create_unique_log(directory, path);
    std::fflush(nullptr);

    int out_pipe[2] = {-1, -1}, err_pipe[2] = {-1, -1};
    if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
        close(log_fd);
        if (out_pipe[0] >= 0) {
            close(out_pipe[0]);
            close(out_pipe[1]);
        }
        active = false;
        throw std::runtime_error("Cannot create the session log pipes");
    }

    const int orig_out = dup(STDOUT_FILENO);
    const int orig_err = dup(STDERR_FILENO);

    const pid_t pid = fork();
    if (pid < 0) {
        for (int fd :
             {log_fd, out_pipe[0], out_pipe[1], err_pipe[0], err_pipe[1], orig_out, orig_err})
            if (fd >= 0)
                close(fd);
        active = false;
        throw std::runtime_error("Cannot fork session log helper");
    }
    if (pid == 0) {
        close(out_pipe[1]);
        close(err_pipe[1]);
        std::thread err_thread(copy_stream, err_pipe[0], log_fd, orig_err);
        copy_stream(out_pipe[0], log_fd, orig_out);
        err_thread.join();
        close(log_fd);
        _exit(0);
    }

    close(log_fd);
    close(out_pipe[0]);
    close(err_pipe[0]);
    if (orig_out >= 0)
        close(orig_out);
    if (orig_err >= 0)
        close(orig_err);

    dup2(out_pipe[1], STDOUT_FILENO);
    dup2(err_pipe[1], STDERR_FILENO);
    close(out_pipe[1]);
    close(err_pipe[1]);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    return path;
}

int session_log_helper(const std::vector<std::string> &) { return 0; }
} // namespace xv::host
