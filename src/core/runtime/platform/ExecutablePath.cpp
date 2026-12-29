#include "ExecutablePath.h"

#include <cstdlib>
#include <stdexcept>
#include <string>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace mosaicraft
{
namespace
{
std::filesystem::path environmentPath(const std::string &name)
{
#ifdef _WIN32
    const std::wstring key(name.begin(), name.end());
    const auto size = GetEnvironmentVariableW(key.c_str(), nullptr, 0);
    if (size)
    {
        std::wstring value(size, L'\0');
        const auto length = GetEnvironmentVariableW(key.c_str(), value.data(), size);
        if (length && length < size)
        {
            value.resize(length);
            return value;
        }
    }
    return std::filesystem::path();
#else
    const auto value = std::getenv(name.c_str());
    return value ? value : "";
#endif
}
}

std::filesystem::path localDataDirectory()
{
    namespace fs = std::filesystem;
    const auto custom = environmentPath("MOSAICRAFT_DATA_DIR");
    if (!custom.empty())
    {
        return custom.is_absolute() ? custom : fs::path();
    }
#ifdef _WIN32
    const auto bin = executableDirectory();
    if (fs::is_regular_file(bin / "mosaicraft-portable.flag"))
    {
        return bin;
    }
    const auto local = environmentPath("LOCALAPPDATA");
    return local.is_absolute() ? local / "Mosaicraft" : fs::path();
#else
    const auto home = environmentPath("HOME");
#ifdef __APPLE__
    return home.is_absolute() ? home / "Library/Application Support/Mosaicraft" : fs::path();
#else
    const auto state = environmentPath("XDG_STATE_HOME");
    if (state.is_absolute())
    {
        return state / "mosaicraft";
    }
    return home.is_absolute() ? home / ".local/state/mosaicraft" : fs::path();
#endif
#endif
}

std::filesystem::path executableDirectory()
{
#ifdef _WIN32
    std::vector<wchar_t> buffer(512);
    for (;;)
    {
        const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0)
        {
            throw std::runtime_error("Cannot locate the running executable");
        }
        if (length < buffer.size())
        {
            return std::filesystem::path(std::wstring(buffer.data(), length)).parent_path();
        }
        buffer.resize(buffer.size() * 2);
    }
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::vector<char> buffer(size);
    if (_NSGetExecutablePath(buffer.data(), &size) != 0)
    {
        throw std::runtime_error("Cannot locate the running executable");
    }
    // dyld may return a symlink or a path containing '..'.
    return std::filesystem::canonical(buffer.data()).parent_path();
#else
    return std::filesystem::canonical("/proc/self/exe").parent_path();
#endif
}
}
