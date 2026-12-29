#include "LibraryJournal.h"
#include "core/library/storage/LibraryAccess.h"
#include "core/output/OutputPublication.h"

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <stdexcept>
#include <system_error>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace mosaicraft::library_journal
{
fs::path absolutePath(const std::string& path)
{
    return fs::weakly_canonical(u8path(path));
}

fs::path normalizedIdentity(const fs::path &normalized)
{
#ifdef _WIN32
    auto native = normalized.wstring();
    std::transform(native.begin(), native.end(), native.begin(), std::towlower);
    return fs::path(native);
#else
    return normalized;
#endif
}

fs::path identity(const fs::path &path)
{
    return normalizedIdentity(fs::weakly_canonical(path));
}

FileInformation fileInformation(const fs::path &path, [[maybe_unused]] bool *ntfs)
{
#ifdef _WIN32
    const auto handle =
        CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    BY_HANDLE_FILE_INFORMATION information{};
    const bool ok = handle != INVALID_HANDLE_VALUE && GetFileInformationByHandle(handle, &information);
    if (ok && ntfs)
    {
        wchar_t filesystem[16]{};
        *ntfs = GetVolumeInformationByHandleW(handle, nullptr, 0, nullptr, nullptr, nullptr, filesystem, 16) &&
            std::wstring(filesystem) == L"NTFS";
    }
    if (handle != INVALID_HANDLE_VALUE)
    {
        CloseHandle(handle);
    }
    if (!ok)
    {
        throw std::runtime_error("cannot inspect library path: " + pathToUtf8(path));
    }
    return {information.dwVolumeSerialNumber,
            (static_cast<uint64_t>(information.nFileSizeHigh) << 32) | information.nFileSizeLow,
            (static_cast<uint64_t>(information.nFileIndexHigh) << 32) | information.nFileIndexLow,
            !(information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY),
            information.nNumberOfLinks == 1 && !(information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)};
#else
    struct stat information{};
    if (stat(path.c_str(), &information) != 0)
    {
        throw std::runtime_error("cannot inspect library path: " + pathToUtf8(path));
    }
    return {static_cast<uint64_t>(information.st_dev), static_cast<uint64_t>(information.st_size),
            static_cast<uint64_t>(information.st_ino), S_ISREG(information.st_mode), information.st_nlink == 1};
#endif
}

#ifdef _WIN32
void renameWriteThrough(const fs::path &from, const fs::path &to, DWORD flags)
{
    // Image moves must remain no-replace, unlike a journal update.
    const auto error = retryFileOperation([&](std::error_code &ec)
    {
        if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH | flags))
        {
            ec.clear();
            return;
        }
        const auto code = GetLastError();
        ec.assign(code, std::system_category());
    });
    if (error)
    {
        throw fs::filesystem_error("cannot rename library file", from, to, error);
    }
}
#endif

void moveFile(const fs::path& from, const fs::path& to)
{
    // Windows 与 POSIX 都禁止覆盖；清单之外的文件只能由用户自行处理。
    const bool regular = fs::is_regular_file(from);
    const bool occupied = regular && fs::exists(to);
    if (occupied && fs::equivalent(from, to))
    {
        // POSIX link/unlink 在两步之间中断时，只删除清单内的重复链接。
        fs::remove(from);
        return;
    }
    if (!regular || occupied)
    {
        throw std::runtime_error("color reorder path missing or occupied: " + pathToUtf8(from) +
                                 " -> " + pathToUtf8(to));
    }
#ifdef _WIN32
    renameWriteThrough(from, to);
#else
    // 同卷硬链接再删除旧名字提供不覆盖语义；崩溃时可能留下同一文件的两个链接。
    try
    {
        fs::create_hard_link(from, to);
    }
    catch (const fs::filesystem_error &exception)
    {
        if (exception.code() == std::errc::cross_device_link)
        {
            throw std::runtime_error("color reorder cannot move images across filesystems: " +
                                     pathToUtf8(from) + " -> " + pathToUtf8(to));
        }
        throw;
    }
    fs::remove(from);
#endif
}

void persistJournal(const fs::path &path, const Json &contents)
{
    const auto temporary = u8path(pathToUtf8(path) + ".tmp");
    const auto temporaryStatus = libraryJournalStatus(temporary);
    if (fs::exists(temporaryStatus) && !fs::is_regular_file(temporaryStatus))
    {
        throw std::runtime_error("invalid temporary journal path");
    }
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    output << contents.dump(2);
    output.close();
    if (!output)
    {
        throw std::runtime_error("cannot write library recovery journal");
    }
#ifdef _WIN32
    const auto handle = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    const bool flushed = handle != INVALID_HANDLE_VALUE && FlushFileBuffers(handle);
    if (handle != INVALID_HANDLE_VALUE)
    {
        CloseHandle(handle);
    }
    if (!flushed)
    {
        throw std::runtime_error("cannot persist library recovery journal");
    }
    renameWriteThrough(temporary, path, MOVEFILE_REPLACE_EXISTING);
#else
    const int descriptor = open(temporary.c_str(), O_WRONLY);
    const bool flushed = descriptor >= 0 && fsync(descriptor) == 0;
    if (descriptor >= 0)
    {
        close(descriptor);
    }
    if (!flushed)
    {
        throw std::runtime_error("cannot persist library recovery journal");
    }
    fs::rename(temporary, path);
    const int directory = open(path.parent_path().c_str(), O_RDONLY);
    const bool directoryFlushed = directory >= 0 && fsync(directory) == 0;
    if (directory >= 0)
    {
        close(directory);
    }
    if (!directoryFlushed)
    {
        throw std::runtime_error("cannot persist library recovery journal directory");
    }
#endif
}

void removeJournalEntry(const fs::path &path)
{
    const auto error = retryFileOperation([&](std::error_code &ec)
    {
        fs::remove(path, ec);
    });
    if (error)
    {
        throw fs::filesystem_error("cannot remove library staging entry", path, error);
    }
}
} // namespace mosaicraft::library_journal
