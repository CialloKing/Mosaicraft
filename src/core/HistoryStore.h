#pragma once

#include "json.hpp"
#include <filesystem>
#include <mutex>

struct sqlite3;

namespace mosaicraft
{
struct JobSnapshot;

class HistoryStore
{
public:
    HistoryStore() noexcept;
    explicit HistoryStore(const std::filesystem::path &path) noexcept;
    ~HistoryStore();
    bool available() const noexcept { return m_db != nullptr; }
    bool record(const std::string &session, const JobSnapshot &snapshot) noexcept;
    bool recordDetails(const std::string &session, const JobSnapshot &snapshot) noexcept;
    bool list(nlohmann::json &records) const;
    bool clear(int &removed);

private:
    void open(const std::filesystem::path &path) noexcept;
    bool write(const std::string &key, const JobSnapshot &snapshot, bool details) noexcept;
    mutable std::mutex m_mutex;
    sqlite3 *m_db = nullptr;
};
} // namespace mosaicraft
