#include "LibraryAccess.h"
#include "core/runtime/platform/UnicodeIO.h"
#include <algorithm>
#include <chrono>
#include <thread>
#include <cerrno>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace mosaicraft
{

namespace
{
const char *fileErrorCode(const std::error_code &error, const char *fallback)
{
    switch (error.value())
    {
#ifdef _WIN32
    case ERROR_ACCESS_DENIED:
        return "library_lock_access_denied";
    case ERROR_SHARING_VIOLATION:
        return "library_lock_sharing_violation";
    case ERROR_WRITE_PROTECT:
        return "library_lock_read_only";
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
    case ERROR_DISK_QUOTA_EXCEEDED:
        return "library_lock_disk_full";
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_DRIVE:
    case ERROR_INVALID_NAME:
    case ERROR_BAD_NETPATH:
    case ERROR_BAD_NET_NAME:
    case ERROR_DIRECTORY:
    case ERROR_FILENAME_EXCED_RANGE:
        return "library_lock_path_invalid";
#else
    case EACCES:
    case EPERM:
        return "library_lock_access_denied";
    case EROFS:
        return "library_lock_read_only";
    case ENOSPC:
    case EDQUOT:
        return "library_lock_disk_full";
    case ENOENT:
    case ENOTDIR:
    case ENAMETOOLONG:
    case ELOOP:
        return "library_lock_path_invalid";
#endif
    default:
        return fallback;
    }
}
}

std::filesystem::path libraryIngestJournalPath(const std::string &dbPath)
{
    return u8path(dbPath + ".ingest.json");
}

std::filesystem::path libraryJournalPath(const std::string& dbPath)
{
    return u8path(pathToUtf8(std::filesystem::weakly_canonical(u8path(dbPath))) + ".color-order.json");
}

std::filesystem::file_status libraryJournalStatus(const std::filesystem::path &path)
{
    // 即使链接目标已丢失，日志路径仍被占用；只有确认不存在才能继续。
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if ((error && error != std::errc::no_such_file_or_directory) ||
        !std::filesystem::status_known(status))
    {
        throw std::filesystem::filesystem_error("cannot inspect library recovery journal", path, error);
    }
    return status;
}

LibraryAccess::LibraryAccess(const std::string& dbPath, bool exclusive, int waitMilliseconds)
{
    std::error_code error;
    const auto path = std::filesystem::weakly_canonical(u8path(dbPath), error);
    if (error)
    {
        setError("library_lock_path_resolve_failed", "cannot resolve path for the library operation lock", u8path(dbPath), error);
        return;
    }
    const auto lockPath = u8path(pathToUtf8(path) + ".library.lock");
#ifdef _WIN32
    const auto handle = CreateFileW(lockPath.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_HIDDEN, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
    {
        // 锁文件路径的后续检查可能覆盖线程的 Win32 错误码。
        const auto nativeError = GetLastError();
        error = std::error_code(static_cast<int>(nativeError), std::system_category());
    }
    OVERLAPPED overlapped{};
    const DWORD flags = LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0);
#else
    const auto fd = open(lockPath.c_str(), O_CREAT | O_RDWR, 0600);
    if (fd < 0)
    {
        error = std::error_code(errno, std::generic_category());
    }
#endif
    if (error)
    {
        // Windows also reports access denied when the lock path already names a directory.
        std::error_code ignored;
        const auto code = std::filesystem::is_directory(lockPath, ignored) ? "library_lock_path_conflict"
            : fileErrorCode(error, "library_lock_open_failed");
        setError(code, "cannot open or create the library operation lock", lockPath, error);
        return;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMilliseconds);
    while (true)
    {
#ifdef _WIN32
        if (LockFileEx(handle, flags, 0, 1, 0, &overlapped))
        {
            m_handle = handle;
            return;
        }
        const auto nativeError = GetLastError();
        error = std::error_code(static_cast<int>(nativeError), std::system_category());
        const bool busy = nativeError == ERROR_LOCK_VIOLATION;
#else
        if (flock(fd, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) == 0)
        {
            m_fd = fd;
            return;
        }
        const auto nativeError = errno;
        error = std::error_code(nativeError, std::generic_category());
        const bool busy = nativeError == EWOULDBLOCK || nativeError == EAGAIN;
#endif
        if (!busy || std::chrono::steady_clock::now() >= deadline)
        {
#ifdef _WIN32
            CloseHandle(handle);
#else
            close(fd);
#endif
            if (busy)
            {
                // 候选查询只尝试一次，数据库操作则报告实际配置的等待上限。
                const auto operation = waitMilliseconds > 0
                    ? "timed out waiting " + std::to_string(waitMilliseconds) + " ms for the library operation lock"
                    : "library operation lock is held by another operation";
                setError("library_lock_busy", operation, lockPath, error);
            }
            else
            {
                setError(fileErrorCode(error, "library_lock_failed"), "cannot acquire the library operation lock", lockPath, error);
            }
            return;
        }
        std::this_thread::sleep_until(std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(25)));
    }
}

std::string libraryFileError(const std::string &operation, std::filesystem::path path, const std::error_code &error)
{
#ifdef _WIN32
    constexpr auto errorType = "Win32";
#else
    constexpr auto errorType = "errno";
#endif
    return operation + ": " + pathToUtf8(path.make_preferred()) + " (" + errorType + " error " +
           std::to_string(error.value()) + ")";
}

void LibraryAccess::setError(const char *code, const std::string &operation, const std::filesystem::path &path,
                             const std::error_code &error)
{
    m_errorCode = code;
    m_error = libraryFileError(operation, path, error);
}

LibraryAccess::~LibraryAccess()
{
#ifdef _WIN32
    if (m_handle)
    {
        CloseHandle(m_handle);
    }
#else
    if (m_fd >= 0)
    {
        close(m_fd);
    }
#endif
}

} // namespace mosaicraft
