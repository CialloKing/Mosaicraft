#pragma once

#include <filesystem>
#include <string>
#include <system_error>

namespace mosaicraft
{

std::filesystem::path libraryIngestJournalPath(const std::string &dbPath);
std::filesystem::path libraryJournalPath(const std::string& dbPath);
std::filesystem::file_status libraryJournalStatus(const std::filesystem::path &path);
std::string libraryFileError(const std::string &operation, std::filesystem::path path, const std::error_code &error);

// 多个读取者可并行；建库持有独占锁，覆盖归一化、重命名及崩溃恢复。
class LibraryAccess
{
public:
    LibraryAccess(const std::string& dbPath, bool exclusive, int waitMilliseconds = 0);
    ~LibraryAccess();
    LibraryAccess(const LibraryAccess&) = delete;
    LibraryAccess& operator=(const LibraryAccess&) = delete;
    bool acquired() const
    {
        return m_errorCode == nullptr;
    }
    const char *errorCode() const
    {
        return m_errorCode;
    }
    const std::string &error() const
    {
        return m_error;
    }

private:
    void setError(const char *code, const std::string &operation, const std::filesystem::path &path,
                  const std::error_code &error);
    const char *m_errorCode = nullptr;
    std::string m_error;
#ifdef _WIN32
    void* m_handle = nullptr;
#else
    int m_fd = -1;
#endif
};

} // namespace mosaicraft
