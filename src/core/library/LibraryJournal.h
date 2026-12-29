#pragma once

#include "core/runtime/platform/UnicodeIO.h"
#include "json.hpp"

#include <cstdint>
#include <filesystem>
#include <string>

namespace mosaicraft::library_journal
{
namespace fs = std::filesystem;
using Json = nlohmann::json;

struct FileInformation
{
    uint64_t volume, size, fileId;
    bool regular;
    bool singleLink;
};

fs::path absolutePath(const std::string& path);
fs::path normalizedIdentity(const fs::path &normalized);
fs::path identity(const fs::path &path);
FileInformation fileInformation(const fs::path &path, [[maybe_unused]] bool *ntfs = nullptr);
void moveFile(const fs::path& from, const fs::path& to);
void persistJournal(const fs::path &path, const Json &contents);
void removeJournalEntry(const fs::path &path);

#ifdef _WIN32
void renameWriteThrough(const fs::path &from, const fs::path &to, DWORD flags = 0);
#endif
} // namespace mosaicraft::library_journal
