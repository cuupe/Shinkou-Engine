// Windows native child processes and the process environment.

#include "WindowsBackend.h"

#include "WindowsCommon.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace shinkou::platform::detail {
namespace {

// Quotes one argument using the CommandLineToArgvW rules.
void append_quoted_argument(std::wstring &command_line, const std::wstring &argument) {
    if (!command_line.empty())
        command_line.push_back(L' ');

    const bool needs_quotes =
        argument.empty() || argument.find_first_of(L" \t\n\v\"") != std::wstring::npos;
    if (!needs_quotes) {
        command_line += argument;
        return;
    }

    command_line.push_back(L'"');
    for (auto iterator = argument.begin();; ++iterator) {
        std::size_t backslashes = 0;
        while (iterator != argument.end() && *iterator == L'\\') {
            ++iterator;
            ++backslashes;
        }
        if (iterator == argument.end()) {
            command_line.append(backslashes * 2, L'\\');
            break;
        }
        if (*iterator == L'"') {
            command_line.append(backslashes * 2 + 1, L'\\');
            command_line.push_back(L'"');
        } else {
            command_line.append(backslashes, L'\\');
            command_line.push_back(*iterator);
        }
    }
    command_line.push_back(L'"');
}

bool valid_environment_name(const std::wstring &name) noexcept {
    return !name.empty() && name.find(L'=') == std::wstring::npos &&
           name.find(L'\0') == std::wstring::npos;
}

bool valid_text(const std::string &original, const std::wstring &wide) noexcept {
    return (original.empty() || !wide.empty()) && wide.find(L'\0') == std::wstring::npos;
}

using EnvironmentStrings = std::unique_ptr<wchar_t, decltype(&FreeEnvironmentStringsW)>;

Result<std::wstring> build_environment_block(const ProcessOptions &options) {
    if (options.inherit_environment && options.environment.empty())
        return std::wstring{}; // Let CreateProcessW inherit the block directly.

    std::vector<std::pair<std::wstring, std::wstring>> entries;
    if (options.inherit_environment) {
        const EnvironmentStrings block(GetEnvironmentStringsW(), &FreeEnvironmentStringsW);
        if (!block)
            return win32_error(ErrorCode::ProcessError, "GetEnvironmentStringsW");
        for (const wchar_t *cursor = block.get(); *cursor != L'\0';) {
            const std::wstring entry{cursor};
            cursor += entry.size() + 1;
            // Windows also records drive-specific directories as "=C:=C:\path".
            const auto separator = entry.find(L'=', 1);
            if (separator != std::wstring::npos)
                entries.emplace_back(entry.substr(0, separator), entry.substr(separator + 1));
        }
    }
    for (const EnvEntry &override : options.environment) {
        const std::wstring name = wide_from_utf8(override.name);
        const std::wstring value = wide_from_utf8(override.value);
        if (!valid_environment_name(name) || !valid_text(override.value, value))
            return make_error(ErrorCode::InvalidArgument, 0, "invalid process environment entry");
        auto match = std::find_if(entries.begin(), entries.end(), [&](const auto &entry) {
            return CompareStringOrdinal(entry.first.c_str(), -1, name.c_str(), -1, TRUE) ==
                   CSTR_EQUAL;
        });
        if (match != entries.end())
            match->second = value;
        else
            entries.emplace_back(name, value);
    }

    std::sort(entries.begin(), entries.end(), [](const auto &left, const auto &right) {
        return CompareStringOrdinal(left.first.c_str(), -1, right.first.c_str(), -1, TRUE) ==
               CSTR_LESS_THAN;
    });
    std::wstring block;
    for (const auto &entry : entries) {
        block += entry.first;
        block.push_back(L'=');
        block += entry.second;
        block.push_back(L'\0');
    }
    if (entries.empty())
        block.push_back(L'\0');
    block.push_back(L'\0');
    return block;
}

struct CloseProcessHandle {
    void operator()(HANDLE handle) const noexcept {
        CloseHandle(handle);
    }
};

struct ProcessStream {
    std::unique_ptr<void, CloseProcessHandle> parent;
    std::unique_ptr<void, CloseProcessHandle> child;

    Status prepare(DWORD stream, bool redirect) {
        if (!redirect) {
            const HANDLE original = GetStdHandle(stream);
            if (!original || original == INVALID_HANDLE_VALUE)
                return {}; // No console attached.
            HANDLE copy = nullptr;
            if (!DuplicateHandle(GetCurrentProcess(), original, GetCurrentProcess(), &copy, 0,
                                 TRUE, DUPLICATE_SAME_ACCESS))
                return win32_error(ErrorCode::ProcessError, "DuplicateHandle(standard stream)");
            child.reset(copy);
            return {};
        }

        // Start non-inheritable. Only the child's endpoint may cross CreateProcessW.
        HANDLE reader = nullptr, writer = nullptr;
        if (!CreatePipe(&reader, &writer, nullptr, 0))
            return win32_error(ErrorCode::ProcessError, "CreatePipe");
        parent.reset(stream == STD_INPUT_HANDLE ? writer : reader);
        child.reset(stream == STD_INPUT_HANDLE ? reader : writer);
        if (!SetHandleInformation(child.get(), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT))
            return win32_error(ErrorCode::ProcessError, "SetHandleInformation(child pipe)");
        return {};
    }
};

} // namespace

// ---------------------------------------------------------------------------
// Process
// ---------------------------------------------------------------------------
class WindowsProcess final : public IProcess {
  public:
    WindowsProcess() = default;

    ~WindowsProcess() override {
        close_streams();
        if (process_ != nullptr)
            CloseHandle(process_);
    }

    bool valid() const noexcept {
        return process_ != nullptr;
    }

    const SystemError &error() const noexcept {
        return error_;
    }

    HANDLE process_handle() const noexcept {
        return process_;
    }

    void store(HANDLE process, DWORD id) {
        process_ = process;
        id_ = id;
    }

    void store_streams(HANDLE stdout_read, HANDLE stderr_read, HANDLE stdin_write) {
        stdout_read_ = stdout_read;
        stderr_read_ = stderr_read;
        stdin_write_ = stdin_write;
    }

    void store_error(const SystemError &error) {
        error_ = error;
    }

    std::uint64_t id() const noexcept override {
        return id_;
    }

    bool is_running() override {
        if (exited_)
            return false;
        if (process_ == nullptr)
            return false;
        const DWORD result = WaitForSingleObject(process_, 0);
        if (result == WAIT_TIMEOUT)
            return true;
        if (result == WAIT_OBJECT_0)
            update_exit_state();
        return false;
    }

    Status wait() override {
        if (wait_for(kInfiniteTimeout))
            return {};
        return win32_error(ErrorCode::ProcessError, "waiting for child process");
    }

    bool wait_for(Nanoseconds timeout) override {
        if (exited_)
            return true;
        const DWORD result = WaitForSingleObject(process_, win32_timeout(timeout));
        if (result != WAIT_OBJECT_0)
            return false;
        update_exit_state();
        return exited_;
    }

    std::int32_t exit_code() const noexcept override {
        return exited_ ? exit_code_ : 0;
    }

    Status terminate(std::uint32_t exit_code) override {
        if (process_ == nullptr)
            return make_error(ErrorCode::ProcessError, 0, "process was not started");
        if (wait_for(0))
            return Status{};
        if (!TerminateProcess(process_, exit_code)) {
            const DWORD error = GetLastError();
            if (!wait_for(0))
                return win32_error(error, ErrorCode::ProcessError, "TerminateProcess");
        }
        return Status{};
    }

    Status kill() override {
        return terminate(1);
    }

    Result<std::size_t> read_stdout(void *buffer, std::size_t bytes) override {
        return read_pipe(stdout_read_, buffer, bytes, "stdout");
    }

    Result<std::size_t> read_stderr(void *buffer, std::size_t bytes) override {
        return read_pipe(stderr_read_, buffer, bytes, "stderr");
    }

    Status write_stdin(const void *data, std::size_t bytes) override {
        if (stdin_write_ == nullptr)
            return make_error(ErrorCode::NotSupported, 0, "stdin was not redirected");
        if (bytes != 0 && !data)
            return make_error(ErrorCode::InvalidArgument, 0, "stdin data is null");
        const auto *pointer = static_cast<const std::uint8_t *>(data);
        std::size_t remaining = bytes;
        while (remaining > 0) {
            if (remaining > 0xFFFFFFFFu)
                return make_error(ErrorCode::InvalidArgument, 0, "stdin write exceeds 4 GiB");
            DWORD written = 0;
            if (!WriteFile(stdin_write_, pointer, static_cast<DWORD>(remaining), &written, nullptr))
                return win32_error(ErrorCode::IoError, "WriteFile(stdin)");
            if (written == 0)
                return make_error(ErrorCode::IoError, 0, "WriteFile(stdin) made no progress");
            pointer += written;
            remaining -= written;
        }
        return Status{};
    }

    void close_stdin() override {
        if (stdin_write_ != nullptr) {
            CloseHandle(stdin_write_);
            stdin_write_ = nullptr;
        }
    }

    void *native_handle() noexcept override {
        return process_;
    }

  private:
    Result<std::size_t> read_pipe(HANDLE pipe, void *buffer, std::size_t bytes, const char *name) {
        if (pipe == nullptr)
            return make_error(ErrorCode::NotSupported, 0,
                              std::string{"stream "} + name + " was not captured");
        if (bytes == 0)
            return std::size_t{0};
        if (!buffer)
            return make_error(ErrorCode::InvalidArgument, 0, "stream buffer is null");
        DWORD available = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) {
            const DWORD error = GetLastError();
            // Once the child closes its end, the pipe reports a broken pipe;
            // that is end-of-stream for the reader, not an I/O failure.
            if (error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA)
                return static_cast<std::size_t>(0);
            return win32_error(ErrorCode::IoError, "PeekNamedPipe");
        }
        if (available == 0)
            return static_cast<std::size_t>(0);
        const DWORD to_read = static_cast<DWORD>(std::min<std::size_t>(bytes, available));
        if (to_read == 0)
            return static_cast<std::size_t>(0);
        DWORD read = 0;
        if (!ReadFile(pipe, buffer, to_read, &read, nullptr)) {
            const DWORD error = GetLastError();
            if (error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA)
                return static_cast<std::size_t>(0);
            return win32_error(ErrorCode::IoError, "ReadFile(pipe)");
        }
        return static_cast<std::size_t>(read);
    }

    void update_exit_state() noexcept {
        if (exited_ || process_ == nullptr)
            return;
        DWORD code = 0;
        if (GetExitCodeProcess(process_, &code)) {
            exit_code_ = static_cast<std::int32_t>(code);
            exited_ = true;
        }
    }

    void close_streams() noexcept {
        close_stdin();
        if (stdout_read_ != nullptr) {
            CloseHandle(stdout_read_);
            stdout_read_ = nullptr;
        }
        if (stderr_read_ != nullptr) {
            CloseHandle(stderr_read_);
            stderr_read_ = nullptr;
        }
    }

    HANDLE process_{nullptr};
    HANDLE stdout_read_{nullptr};
    HANDLE stderr_read_{nullptr};
    HANDLE stdin_write_{nullptr};
    DWORD id_{0};
    std::int32_t exit_code_{0};
    bool exited_{false};
    SystemError error_;
};

// ---------------------------------------------------------------------------
// Spawn
// ---------------------------------------------------------------------------
Result<std::unique_ptr<IProcess>> make_windows_process(const ProcessOptions &options) {
    if (options.executable.empty())
        return make_error(ErrorCode::InvalidArgument, 0, "process executable is empty");

    const std::wstring wide_executable = wide_from_utf8(options.executable);
    if (wide_executable.empty() || wide_executable.find(L'"') != std::wstring::npos ||
        wide_executable.find(L'\0') != std::wstring::npos)
        return make_error(ErrorCode::InvalidArgument, 0, "process executable is invalid");
    const bool search_path = wide_executable.find_first_of(L"\\/:") == std::wstring::npos;
    std::wstring command_line;
    append_quoted_argument(command_line, wide_executable);
    for (const auto &argument : options.arguments) {
        const auto wide = wide_from_utf8(argument);
        if (!valid_text(argument, wide))
            return make_error(ErrorCode::InvalidArgument, 0, "process argument is invalid");
        append_quoted_argument(command_line, wide);
    }
    const std::wstring working_directory = wide_from_utf8(options.working_directory);
    if (!valid_text(options.working_directory, working_directory))
        return make_error(ErrorCode::InvalidArgument, 0, "process working directory is invalid");

    auto environment = build_environment_block(options);
    if (!environment)
        return environment.error();

    auto process = std::make_unique<WindowsProcess>();
    ProcessStream output, error, input;
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(STARTUPINFOW);
    DWORD creation_flags = options.create_no_window ? CREATE_NO_WINDOW : 0;
    if (!environment->empty())
        creation_flags |= CREATE_UNICODE_ENVIRONMENT;

    // A simultaneous spawn must not keep a sibling's pipe open, delaying EOF.
    const bool redirect = options.capture_stdout || options.capture_stderr || options.redirect_stdin;
    std::vector<std::byte> storage;
    using AttributeList = std::remove_pointer_t<LPPROC_THREAD_ATTRIBUTE_LIST>;
    std::unique_ptr<AttributeList, decltype(&DeleteProcThreadAttributeList)>
        attributes(nullptr, &DeleteProcThreadAttributeList);
    HANDLE inherited[3]{};
    if (redirect) {
        if (auto status = output.prepare(STD_OUTPUT_HANDLE, options.capture_stdout); !status)
            return status.error();
        if (auto status = error.prepare(STD_ERROR_HANDLE, options.capture_stderr); !status)
            return status.error();
        if (auto status = input.prepare(STD_INPUT_HANDLE, options.redirect_stdin); !status)
            return status.error();

        SIZE_T count = 0;
        for (HANDLE handle : {output.child.get(), error.child.get(), input.child.get()}) {
            if (handle)
                inherited[count++] = handle;
        }
        SIZE_T bytes = 0;
        (void)InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        if (!bytes)
            return win32_error(ErrorCode::ProcessError, "sizing process attributes");
        storage.resize(bytes);
        auto *list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(list, 1, 0, &bytes))
            return win32_error(ErrorCode::ProcessError, "InitializeProcThreadAttributeList");
        attributes.reset(list);
        if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                       count * sizeof(HANDLE), nullptr, nullptr))
            return win32_error(ErrorCode::ProcessError, "setting inherited process handles");

        creation_flags |= EXTENDED_STARTUPINFO_PRESENT;
        startup.lpAttributeList = list;
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdOutput = output.child.get();
        startup.StartupInfo.hStdError = error.child.get();
        startup.StartupInfo.hStdInput = input.child.get();
    }

    PROCESS_INFORMATION process_info{};
    if (!CreateProcessW(search_path ? nullptr : wide_executable.c_str(), command_line.data(),
                        nullptr, nullptr, redirect ? TRUE : FALSE, creation_flags,
                        environment->empty() ? nullptr : environment->data(),
                        working_directory.empty() ? nullptr : working_directory.c_str(),
                        &startup.StartupInfo, &process_info))
        return win32_error(ErrorCode::ProcessError, "CreateProcessW");

    CloseHandle(process_info.hThread);
    process->store(process_info.hProcess, process_info.dwProcessId);
    process->store_streams(output.parent.release(), error.parent.release(), input.parent.release());
    return std::unique_ptr<IProcess>(std::move(process));
}

// ---------------------------------------------------------------------------
// WindowsSystem entry points
// ---------------------------------------------------------------------------
Result<std::unique_ptr<IProcess>> WindowsSystem::spawn_process(const ProcessOptions &options) {
    return make_windows_process(options);
}

// ---------------------------------------------------------------------------
// Environment (WindowsSystem entry points)
// ---------------------------------------------------------------------------
std::string WindowsSystem::environment_variable(const std::string &name) const {
    const std::wstring wide_name = wide_from_utf8(name);
    if (!valid_environment_name(wide_name))
        return {};
    const DWORD size = GetEnvironmentVariableW(wide_name.c_str(), nullptr, 0);
    if (size == 0)
        return {};
    std::wstring value(size, L'\0');
    const DWORD written = GetEnvironmentVariableW(wide_name.c_str(), value.data(), size);
    if (written == 0 || written >= size)
        return {};
    value.resize(written);
    return utf8_from_wide(value);
}

Status WindowsSystem::set_environment_variable(const std::string &name, const std::string &value) {
    const std::wstring wide_name = wide_from_utf8(name);
    const std::wstring wide_value = wide_from_utf8(value);
    if (!valid_environment_name(wide_name) || !valid_text(value, wide_value))
        return make_error(ErrorCode::InvalidArgument, 0, "environment entry is invalid");
    if (!SetEnvironmentVariableW(wide_name.c_str(), wide_value.c_str()))
        return win32_error(ErrorCode::SystemFailure, "SetEnvironmentVariableW");
    return Status{};
}

Status WindowsSystem::unset_environment_variable(const std::string &name) {
    const std::wstring wide_name = wide_from_utf8(name);
    if (!valid_environment_name(wide_name))
        return make_error(ErrorCode::InvalidArgument, 0, "environment name is invalid");
    if (!SetEnvironmentVariableW(wide_name.c_str(), nullptr) &&
        GetLastError() != ERROR_ENVVAR_NOT_FOUND)
        return win32_error(ErrorCode::SystemFailure, "SetEnvironmentVariableW(unset)");
    return Status{};
}

std::vector<EnvEntry> WindowsSystem::environment() const {
    std::vector<EnvEntry> entries;
    const EnvironmentStrings block(GetEnvironmentStringsW(), &FreeEnvironmentStringsW);
    if (block == nullptr)
        return entries;
    for (const wchar_t *cursor = block.get(); *cursor != L'\0';) {
        const std::wstring entry{cursor};
        cursor += entry.size() + 1;
        const std::size_t separator = entry.find(L'=');
        if (separator == std::wstring::npos || separator == 0)
            continue;
        EnvEntry value;
        value.name = utf8_from_wide(entry.substr(0, separator));
        value.value = utf8_from_wide(entry.substr(separator + 1));
        entries.push_back(std::move(value));
    }
    return entries;
}

} // namespace shinkou::platform::detail
