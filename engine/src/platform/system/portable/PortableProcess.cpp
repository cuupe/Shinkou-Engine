// Process environment access and the portable process entry point.

#include "PortableBackend.h"

#include "PortableCommon.h"

#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#if defined(SHINKOU_PLATFORM_WINDOWS)
#include "../windows/WindowsBackend.h"
#include <windows.h>
#elif defined(SHINKOU_PLATFORM_HAS_POSIX_BACKEND)
#include "../posix/PosixBackend.h"
#endif

#if defined(__APPLE__)
#include <crt_externs.h>
#elif !defined(SHINKOU_PLATFORM_WINDOWS)
extern char **environ;
#endif

namespace shinkou::platform::detail {
namespace {

bool valid_environment_name(const std::string &name) noexcept {
    return !name.empty() && name.find('=') == std::string::npos &&
           name.find('\0') == std::string::npos;
}

} // namespace

Result<std::unique_ptr<IProcess>> make_portable_process(const ProcessOptions &options) {
    if (options.capture_stdout || options.capture_stderr || options.redirect_stdin)
        return make_error(ErrorCode::NotSupported, 0,
                          "the portable backend does not support process redirection");
#if defined(SHINKOU_PLATFORM_WINDOWS)
    return make_windows_process(options);
#elif defined(SHINKOU_PLATFORM_HAS_POSIX_BACKEND)
    return make_posix_process(options);
#else
    return make_error(ErrorCode::NotSupported, 0, "direct process spawn is unavailable");
#endif
}

// ---------------------------------------------------------------------------
// Environment
// ---------------------------------------------------------------------------
std::string PortableSystem::environment_variable(const std::string &name) const {
    if (!valid_environment_name(name))
        return {};
#if defined(SHINKOU_PLATFORM_WINDOWS)
    const std::wstring wide_name = wide_from_utf8(name);
    if (wide_name.empty())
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
#else
    const char *value = std::getenv(name.c_str());
    return value != nullptr ? std::string{value} : std::string{};
#endif
}

Status PortableSystem::set_environment_variable(const std::string &name, const std::string &value) {
    if (!valid_environment_name(name))
        return make_error(ErrorCode::InvalidArgument, 0, "environment name is invalid");
    if (value.find('\0') != std::string::npos)
        return make_error(ErrorCode::InvalidArgument, 0, "environment value contains NUL");
#if defined(SHINKOU_PLATFORM_WINDOWS)
    const std::wstring wide_name = wide_from_utf8(name);
    const std::wstring wide_value = wide_from_utf8(value);
    if (wide_name.empty() || (!value.empty() && wide_value.empty()))
        return make_error(ErrorCode::InvalidArgument, 0, "environment entry is not valid UTF-8");
    if (!SetEnvironmentVariableW(wide_name.c_str(), wide_value.c_str()))
        return win32_error(ErrorCode::SystemFailure, "SetEnvironmentVariableW");
    return Status{};
#else
    if (setenv(name.c_str(), value.c_str(), 1) != 0)
        return portable_last_error(ErrorCode::SystemFailure, "setenv");
    return Status{};
#endif
}

Status PortableSystem::unset_environment_variable(const std::string &name) {
    if (!valid_environment_name(name))
        return make_error(ErrorCode::InvalidArgument, 0, "environment name is invalid");
#if defined(SHINKOU_PLATFORM_WINDOWS)
    const std::wstring wide_name = wide_from_utf8(name);
    if (wide_name.empty())
        return make_error(ErrorCode::InvalidArgument, 0, "environment name is not valid UTF-8");
    if (!SetEnvironmentVariableW(wide_name.c_str(), nullptr) &&
        GetLastError() != ERROR_ENVVAR_NOT_FOUND)
        return win32_error(ErrorCode::SystemFailure, "SetEnvironmentVariableW(unset)");
    return Status{};
#else
    if (unsetenv(name.c_str()) != 0)
        return portable_last_error(ErrorCode::SystemFailure, "unsetenv");
    return Status{};
#endif
}

std::vector<EnvEntry> PortableSystem::environment() const {
    std::vector<EnvEntry> entries;
#if defined(SHINKOU_PLATFORM_WINDOWS)
    const std::unique_ptr<wchar_t, decltype(&FreeEnvironmentStringsW)> block(
        GetEnvironmentStringsW(), &FreeEnvironmentStringsW);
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
#else
#if defined(__APPLE__)
    char **cursor = *_NSGetEnviron();
#else
    char **cursor = ::environ;
#endif
    for (; cursor != nullptr && *cursor != nullptr; ++cursor) {
        const std::string entry{*cursor};
        const std::size_t separator = entry.find('=');
        if (separator == std::string::npos || separator == 0)
            continue;
        EnvEntry value;
        value.name = entry.substr(0, separator);
        value.value = entry.substr(separator + 1);
        entries.push_back(std::move(value));
    }
#endif
    return entries;
}

} // namespace shinkou::platform::detail
