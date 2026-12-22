// POSIX child processes: fork/exec with pipes, waitpid and signal-based
// termination. Arguments and the environment are copied before fork so the
// child only performs async-signal-safe operations.

#include "PosixConfig.h"

#include "PosixBackend.h"
#include "PosixCommon.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <crt_externs.h>
#else
extern char **environ;
#endif

namespace shinkou::platform::detail {
namespace {

// Build PATH candidates before fork, but try them after chdir. Testing access()
// here would resolve relative PATH entries against the parent's directory.
std::vector<std::string> executable_candidates(const std::string &executable) {
    if (executable.find('/') != std::string::npos)
        return {executable};
    const char *path_environment = std::getenv("PATH");
    const std::string path{path_environment ? path_environment : "/bin:/usr/bin"};
    std::vector<std::string> candidates;
    std::size_t start = 0;
    for (;;) {
        const std::size_t end = path.find(':', start);
        const std::string directory = path.substr(start, end - start);
        candidates.push_back(directory.empty() ? executable : directory + "/" + executable);
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    return candidates;
}

std::vector<std::string> build_environment(const ProcessOptions &options, char **inherited) {
    std::vector<std::string> entries;
    const bool custom = !options.inherit_environment || !options.environment.empty();
    if (!custom)
        return entries;
    if (options.inherit_environment && inherited != nullptr) {
        for (char **cursor = inherited; *cursor != nullptr; ++cursor)
            entries.emplace_back(*cursor);
    }
    for (const EnvEntry &override : options.environment) {
        const std::string prefix = override.name + "=";
        auto match =
            std::find_if(entries.begin(), entries.end(), [&prefix](const std::string &entry) {
                return entry.rfind(prefix, 0) == 0;
            });
        if (match != entries.end())
            *match = prefix + override.value;
        else
            entries.push_back(prefix + override.value);
    }
    return entries;
}

int decode_wait_status(int status) noexcept {
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    if (WIFSIGNALED(status))
        return 128 + WTERMSIG(status);
    return status;
}

// Writing to a closed child pipe must report EPIPE to this caller.
class PipeWriteSignalMask {
    sigset_t blocked_{};
    sigset_t original_{};
    bool active_{false};
    bool was_pending_{false};

  public:
    ~PipeWriteSignalMask() {
        if (active_)
            (void)pthread_sigmask(SIG_SETMASK, &original_, nullptr);
    }

    Status block() {
        sigemptyset(&blocked_);
        sigaddset(&blocked_, SIGPIPE);
        const int error = pthread_sigmask(SIG_BLOCK, &blocked_, &original_);
        if (error)
            return posix_error(error, ErrorCode::SystemFailure, "blocking SIGPIPE");
        active_ = true;
        sigset_t pending{};
        if (sigpending(&pending) != 0)
            return posix_last_error(ErrorCode::SystemFailure, "checking pending signals");
        was_pending_ = sigismember(&pending, SIGPIPE) == 1;
        return {};
    }

    void acknowledge_broken_pipe() {
        sigset_t pending{};
        if (!was_pending_ && sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1) {
            int signal = 0;
            (void)sigwait(&blocked_, &signal);
        }
    }
};

class PosixProcess final : public IProcess {
  public:
    void store(pid_t pid, int stdout_fd, int stderr_fd, int stdin_fd) noexcept {
        pid_ = pid;
        stdout_fd_ = stdout_fd;
        stderr_fd_ = stderr_fd;
        stdin_fd_ = stdin_fd;
    }

    ~PosixProcess() override {
        close_fd(stdout_fd_);
        close_fd(stderr_fd_);
        close_fd(stdin_fd_);
        if (pid_ > 0 && !exited_ && !wait_error_) {
            int status = 0;
            while (waitpid(pid_, &status, WNOHANG) < 0 && errno == EINTR) {
            }
        }
    }

    std::uint64_t id() const noexcept override {
        return static_cast<std::uint64_t>(pid_);
    }

    bool is_running() override {
        return !wait_for(0) && !wait_error_;
    }

    Status wait() override {
        if (wait_for(kInfiniteTimeout))
            return {};
        return posix_error(wait_error_, ErrorCode::ProcessError, "waitpid");
    }

    bool wait_for(Nanoseconds timeout) override {
        if (exited_)
            return true;
        if (wait_error_)
            return false;
        const auto start = std::chrono::steady_clock::now();
        for (;;) {
            int status = 0;
            const pid_t result = waitpid(pid_, &status, timeout < 0 ? 0 : WNOHANG);
            if (result == pid_) {
                update_exit_status(status);
                return true;
            }
            if (result < 0) {
                if (errno == EINTR)
                    continue;
                // Never report a successful exit code if another waiter reaped the child.
                wait_error_ = errno;
                return false;
            }
            if (timeout == 0)
                return false;
            if (timeout > 0) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now() - start)
                                         .count();
                if (elapsed >= timeout)
                    return false;
                std::this_thread::sleep_for(std::chrono::nanoseconds{
                    std::min<Nanoseconds>(timeout - elapsed, kNanosecondsPerMillisecond)});
            }
        }
    }

    std::int32_t exit_code() const noexcept override {
        return exited_ ? exit_code_ : 0;
    }

    Status terminate(std::uint32_t exit_code) override {
        (void)exit_code;
        return send_signal(SIGTERM, "kill(SIGTERM)");
    }

    Status kill() override {
        return send_signal(SIGKILL, "kill(SIGKILL)");
    }

    Result<std::size_t> read_stdout(void *buffer, std::size_t bytes) override {
        return read_stream(stdout_fd_, buffer, bytes, "stdout");
    }

    Result<std::size_t> read_stderr(void *buffer, std::size_t bytes) override {
        return read_stream(stderr_fd_, buffer, bytes, "stderr");
    }

    Status write_stdin(const void *data, std::size_t bytes) override {
        if (stdin_fd_ < 0)
            return make_error(ErrorCode::NotSupported, 0, "stdin was not redirected");
        if (!bytes)
            return {};
        if (!data)
            return make_error(ErrorCode::InvalidArgument, 0, "stdin data is null");
        PipeWriteSignalMask mask;
        if (auto status = mask.block(); !status)
            return status;
        const auto *pointer = static_cast<const std::uint8_t *>(data);
        std::size_t remaining = bytes;
        while (remaining > 0) {
            const ssize_t written = ::write(stdin_fd_, pointer, remaining);
            if (written < 0) {
                const int error = errno;
                if (error == EINTR)
                    continue;
                if (error == EPIPE)
                    mask.acknowledge_broken_pipe();
                return posix_error(error, ErrorCode::IoError, "write(stdin)");
            }
            if (written == 0)
                return make_error(ErrorCode::IoError, 0, "write(stdin) made no progress");
            pointer += static_cast<std::size_t>(written);
            remaining -= static_cast<std::size_t>(written);
        }
        return Status{};
    }

    void close_stdin() override {
        close_fd(stdin_fd_);
    }

    void *native_handle() noexcept override {
        return nullptr;
    }

  private:
    Status send_signal(int signal, const char *context) {
        if (wait_for(0))
            return {};
        if (wait_error_)
            return posix_error(wait_error_, ErrorCode::ProcessError, "waitpid");
        if (::kill(pid_, signal) == 0)
            return {};
        const int error = errno;
        if (error == ESRCH && wait_for(0))
            return {};
        return posix_error(error, ErrorCode::ProcessError, context);
    }

    Result<std::size_t> read_stream(int descriptor, void *buffer, std::size_t bytes,
                                    const char *name) {
        if (descriptor < 0)
            return make_error(ErrorCode::NotSupported, 0,
                              std::string{"stream "} + name + " was not captured");
        if (!bytes)
            return std::size_t{0};
        if (!buffer)
            return make_error(ErrorCode::InvalidArgument, 0, "stream buffer is null");
        for (;;) {
            const ssize_t read_bytes = ::read(descriptor, buffer, bytes);
            if (read_bytes > 0)
                return static_cast<std::size_t>(read_bytes);
            if (read_bytes == 0)
                return static_cast<std::size_t>(0);
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return static_cast<std::size_t>(0);
            return posix_last_error(ErrorCode::IoError, "read(stream)");
        }
    }

    static void close_fd(int &descriptor) noexcept {
        if (descriptor >= 0) {
            (void)::close(descriptor);
            descriptor = -1;
        }
    }

    void update_exit_status(int status) noexcept {
        exit_code_ = static_cast<std::int32_t>(decode_wait_status(status));
        exited_ = true;
    }

    pid_t pid_{0};
    int stdout_fd_{-1};
    int stderr_fd_{-1};
    int stdin_fd_{-1};
    std::int32_t exit_code_{0};
    int wait_error_{0};
    bool exited_{false};
};

struct ChildPipes {
    int stdout_read{-1};
    int stdout_write{-1};
    int stderr_read{-1};
    int stderr_write{-1};
    int stdin_read{-1};
    int stdin_write{-1};
    int startup_read{-1};
    int startup_write{-1};

    ~ChildPipes() {
        for (int descriptor : {stdout_read, stdout_write, stderr_read, stderr_write, stdin_read,
                               stdin_write, startup_read, startup_write}) {
            if (descriptor >= 0)
                (void)::close(descriptor);
        }
    }
};

Status open_process_pipe(int &reader, int &writer, const char *context) {
    int descriptors[2]{};
#if defined(__linux__)
    if (pipe2(descriptors, O_CLOEXEC) != 0)
#else
    if (pipe(descriptors) != 0)
#endif
        return posix_last_error(ErrorCode::ProcessError, context);
    for (int &descriptor : descriptors) {
        // Keep redirection sources above stdin/out/err, even if one of the
        // parent's standard descriptors was closed before spawning.
        if (descriptor <= STDERR_FILENO) {
            const int moved = fcntl(descriptor, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
            if (moved >= 0) {
                (void)::close(descriptor);
                descriptor = moved;
                continue;
            }
        } else if (fcntl(descriptor, F_SETFD, FD_CLOEXEC) == 0) {
            continue;
        }
        const auto error = posix_last_error(ErrorCode::ProcessError, context);
        (void)::close(descriptors[0]);
        (void)::close(descriptors[1]);
        return error;
    }
    reader = descriptors[0];
    writer = descriptors[1];
    return {};
}

void close_child_pipes(ChildPipes &pipes) noexcept {
    auto close_end = [](int &descriptor) {
        if (descriptor >= 0) {
            (void)::close(descriptor);
            descriptor = -1;
        }
    };
    close_end(pipes.stdout_write);
    close_end(pipes.stderr_write);
    close_end(pipes.stdin_read);
    close_end(pipes.startup_write);
}

// The startup writer closes automatically at exec. Only setup errors send a
// value, so a program that actually exits with 127 is still a successful spawn.
[[noreturn]] void fail_startup(int writer, int error) noexcept {
    while (::write(writer, &error, sizeof(error)) < 0 && errno == EINTR) {
    }
    _exit(127);
}

bool make_nonblocking(int descriptor) {
    const int flags = fcntl(descriptor, F_GETFL, 0);
    if (flags < 0)
        return false;
    return fcntl(descriptor, F_SETFL, flags | O_NONBLOCK) == 0;
}

} // namespace

Result<std::unique_ptr<IProcess>> make_posix_process(const ProcessOptions &options) {
    if (options.executable.empty() || options.executable.find('\0') != std::string::npos ||
        options.working_directory.find('\0') != std::string::npos)
        return make_error(ErrorCode::InvalidArgument, 0, "process path is invalid");
    for (const auto &entry : options.environment) {
        if (entry.name.empty() || entry.name.find('=') != std::string::npos ||
            entry.name.find('\0') != std::string::npos || entry.value.find('\0') != std::string::npos)
            return make_error(ErrorCode::InvalidArgument, 0, "invalid process environment entry");
    }

    // Build every string before fork so the child only uses already-touched
    // memory and async-signal-safe calls.
    const auto candidates = executable_candidates(options.executable);
    std::vector<const char *> paths;
    paths.reserve(candidates.size() + 1);
    for (const auto &candidate : candidates)
        paths.push_back(candidate.c_str());
    paths.push_back(nullptr);
    std::vector<std::string> arguments;
    arguments.reserve(options.arguments.size() + 1);
    arguments.push_back(options.executable);
    for (const std::string &argument : options.arguments) {
        if (argument.find('\0') != std::string::npos)
            return make_error(ErrorCode::InvalidArgument, 0, "process argument contains NUL");
        arguments.push_back(argument);
    }

#if defined(__APPLE__)
    char **inherited = *_NSGetEnviron();
#else
    char **inherited = ::environ;
#endif
    std::vector<std::string> environment_storage = build_environment(options, inherited);
    std::vector<char *> environment_pointers;
    environment_pointers.reserve(environment_storage.size() + 1);
    for (std::string &entry : environment_storage)
        environment_pointers.push_back(entry.data());
    environment_pointers.push_back(nullptr);

    std::vector<char *> argument_pointers;
    argument_pointers.reserve(arguments.size() + 1);
    for (std::string &argument : arguments)
        argument_pointers.push_back(argument.data());
    argument_pointers.push_back(nullptr);

    auto process = std::make_unique<PosixProcess>();
    ChildPipes pipes;
    if (options.capture_stdout) {
        if (auto status = open_process_pipe(pipes.stdout_read, pipes.stdout_write, "pipe(stdout)");
            !status)
            return status.error();
    }
    if (options.capture_stderr) {
        if (auto status = open_process_pipe(pipes.stderr_read, pipes.stderr_write, "pipe(stderr)");
            !status)
            return status.error();
    }
    if (options.redirect_stdin) {
        if (auto status = open_process_pipe(pipes.stdin_read, pipes.stdin_write, "pipe(stdin)");
            !status)
            return status.error();
    }
    if ((pipes.stdout_read >= 0 && !make_nonblocking(pipes.stdout_read)) ||
        (pipes.stderr_read >= 0 && !make_nonblocking(pipes.stderr_read)))
        return posix_last_error(ErrorCode::ProcessError, "configuring nonblocking capture");
    if (auto status = open_process_pipe(pipes.startup_read, pipes.startup_write, "pipe(startup)");
        !status)
        return status.error();

    const char *directory = options.working_directory.c_str();
    const char *const *search = paths.data();
    char **argv = argument_pointers.data();
    char **environment = inherited && options.inherit_environment && options.environment.empty()
                             ? inherited
                             : environment_pointers.data();

    const pid_t pid = fork();
    if (pid < 0)
        return posix_last_error(ErrorCode::ProcessError, "fork");

    if (pid == 0) {
        if ((pipes.stdin_read >= 0 && dup2(pipes.stdin_read, STDIN_FILENO) < 0) ||
            (pipes.stdout_write >= 0 && dup2(pipes.stdout_write, STDOUT_FILENO) < 0) ||
            (pipes.stderr_write >= 0 && dup2(pipes.stderr_write, STDERR_FILENO) < 0))
            fail_startup(pipes.startup_write, errno);
        if (*directory && chdir(directory) != 0)
            fail_startup(pipes.startup_write, errno);

        // All original pipe descriptors are FD_CLOEXEC. Only dup2's standard
        // descriptors survive a successful execve.
        int error = ENOENT;
        for (; *search; ++search) {
            execve(*search, argv, environment);
            if (errno == EACCES)
                error = EACCES;
            else if (errno != ENOENT && errno != ENOTDIR)
                fail_startup(pipes.startup_write, errno);
        }
        fail_startup(pipes.startup_write, error);
    }

    close_child_pipes(pipes);
    int startup_error = 0;
    ssize_t received;
    do {
        received = ::read(pipes.startup_read, &startup_error, sizeof(startup_error));
    } while (received < 0 && errno == EINTR);
    if (received != 0) {
        if (received < 0)
            startup_error = errno;
        else if (received != static_cast<ssize_t>(sizeof(startup_error)))
            startup_error = EIO;
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
        }
        return posix_error(startup_error, ErrorCode::ProcessError, "starting child process");
    }

    process->store(pid, std::exchange(pipes.stdout_read, -1), std::exchange(pipes.stderr_read, -1),
                   std::exchange(pipes.stdin_write, -1));
    return std::unique_ptr<IProcess>(std::move(process));
}

Result<std::unique_ptr<IProcess>> PosixSystem::spawn_process(const ProcessOptions &options) {
    return make_posix_process(options);
}

} // namespace shinkou::platform::detail
