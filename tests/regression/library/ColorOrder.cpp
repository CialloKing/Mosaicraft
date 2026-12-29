#include "doctest.h"
#include "core/library/ColorOrder.h"
#include "core/library/DatabaseService.h"
#include "core/library/storage/FeatureIO.h"
#include "core/library/storage/LibraryAccess.h"
#include "core/library/storage/LibraryPaths.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "json.hpp"
#include "tests/support/RegressionFixtures.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <opencv2/core.hpp>
#include <sqlite3.h>
#include <string>
#include <utility>
#include <vector>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("color reorder preserves records and recovers interrupted name swaps")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    const auto request = makeBuildRequest(workspace);
    REQUIRE(BuildService().run(request).ok);
    std::vector<ImageRecord> records;
    std::string libraryUuid;
    {
        Database database(request.dbPath);
        records = database.allRecords();
        libraryUuid = database.getMeta("library_uuid");
    }
    std::vector<std::vector<uint8_t>> imageBytes;
    for (const auto &record : records)
    {
        imageBytes.push_back(readBytesUnicode(record.filePath));
    }
    const std::string token = "112233";
    const auto staging = workspace.libraryDir() / (".mosaicraft-color-order-" + token);
    fs::create_directory(staging);
    nlohmann::json journal = {{"version", 1}, {"uuid", libraryUuid}, {"database", utf8(fs::weakly_canonical(workspace.dbPath()))},
        {"token", token}, {"output", utf8(workspace.libraryDir())}, {"staging", utf8(staging)},
        {"phase", "staging"}, {"entries", nlohmann::json::array()}};
    for (int i = 0; i < 2; ++i)
    {
        journal["entries"].push_back({{"id", records[i].id}, {"old_db_path", records[i].filePath},
            {"original", records[i].filePath}, {"final", records[1 - i].filePath},
            {"temporary", utf8(staging / (std::to_string(records[i].id) + ".stage"))},
            {"hash", records[i].fileHash}, {"size", fs::file_size(u8path(records[i].filePath))}});
    }
    SUBCASE("interrupted staging")
    {
        fs::rename(u8path(records[0].filePath), u8path(journal["entries"][0]["temporary"].get<std::string>()));
    }
#ifdef _WIN32
    SUBCASE("Windows database path spelling is case insensitive")
    {
        auto path = journal["database"].get<std::string>();
        std::transform(path.begin(), path.end(), path.begin(),
            [](unsigned char character)
            {
                return static_cast<char>(std::tolower(character));
            });
        journal["database"] = path;
    }
    SUBCASE("interrupted chained moves")
    {
        auto &entries = journal["entries"];
        std::swap(entries[0], entries[1]);
        entries[0]["final"] = utf8(workspace.libraryDir() / "free.png");
        journal["phase"] = "chained";
        for (auto &entry : entries)
        {
            const auto path = u8path(entry["original"].get<std::string>());
            const auto handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
            REQUIRE(handle != INVALID_HANDLE_VALUE);
            BY_HANDLE_FILE_INFORMATION info{};
            wchar_t filesystem[16]{};
            const bool read = GetFileInformationByHandle(handle, &info);
            const bool ntfs = GetVolumeInformationByHandleW(handle, nullptr, 0, nullptr, nullptr, nullptr, filesystem, 16)
                && std::wstring_view(filesystem) == L"NTFS";
            CloseHandle(handle);
            REQUIRE(read);
            if (!ntfs)
            {
                return;
            }
            entry["volume"] = info.dwVolumeSerialNumber;
            entry["file_id"] = (uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
        }
        bool reversed = false, committed = false;
        SUBCASE("during publication") {}
        SUBCASE("during rollback")
        {
            reversed = true;
        }
        SUBCASE("after database commit")
        {
            committed = true;
        }
        Database database(request.dbPath, Database::OpenMode::Build);
        REQUIRE(database.isOpen());
        REQUIRE(database.beginImmediateTransaction());
        for (size_t i = 0; i < (reversed || committed ? entries.size() : 1); ++i)
        {
            const auto &entry = entries[i];
            fs::rename(u8path(entry["original"].get<std::string>()), u8path(entry["final"].get<std::string>()));
            REQUIRE(database.updateImagePath(entry["id"], entry["old_db_path"], entry["final"]));
        }
        if (committed)
        {
            REQUIRE(database.setMeta("color_order_batch", token));
            REQUIRE(database.commitTransaction());
        }
        else
        {
            database.rollbackTransaction();
            if (reversed)
            {
                const auto &entry = entries.back();
                fs::rename(u8path(entry["final"].get<std::string>()), u8path(entry["original"].get<std::string>()));
            }
        }
    }
#endif
    SUBCASE("interrupted publishing")
    {
        for (const auto& entry : journal["entries"])
        {
            fs::rename(u8path(entry["original"].get<std::string>()), u8path(entry["temporary"].get<std::string>()));
        }
        const auto& first = journal["entries"][0];
        fs::rename(u8path(first["temporary"].get<std::string>()), u8path(first["final"].get<std::string>()));
        journal["phase"] = "publishing";
    }
    SUBCASE("interrupted direct publish")
    {
        for (auto &entry : journal["entries"])
        {
            entry["final"] = utf8(workspace.libraryDir() / ("direct-" + entry["id"].dump() + ".png"));
        }
        const auto &first = journal["entries"][0];
        fs::rename(u8path(first["original"].get<std::string>()), u8path(first["final"].get<std::string>()));
        journal["phase"] = "direct";
    }
    SUBCASE("interrupted rollback")
    {
        const auto& second = journal["entries"][1];
        fs::rename(u8path(second["original"].get<std::string>()), u8path(second["temporary"].get<std::string>()));
        journal["phase"] = "restoring";
    }
    SUBCASE("committed before journal cleanup")
    {
        Database database(request.dbPath, Database::OpenMode::Build);
        REQUIRE(database.isOpen());
        REQUIRE(database.beginImmediateTransaction());
        for (const auto& entry : journal["entries"])
        {
            fs::rename(u8path(entry["original"].get<std::string>()), u8path(entry["temporary"].get<std::string>()));
            REQUIRE(database.updateImagePath(entry["id"], entry["old_db_path"], entry["temporary"]));
        }
        for (const auto& entry : journal["entries"])
        {
            fs::rename(u8path(entry["temporary"].get<std::string>()), u8path(entry["final"].get<std::string>()));
            REQUIRE(database.updateImagePath(entry["id"], entry["temporary"], entry["final"]));
        }
        REQUIRE(database.setMeta("color_order_batch", token));
        REQUIRE(database.commitTransaction());
        journal["phase"] = "publishing";
    }
    {
        std::ofstream output(libraryJournalPath(request.dbPath));
        auto stored = journal;
        stored["version"] = kJournalVersion;
        stored["library_version"] = kLibraryVersion;
        stored["feature_version"] = kFeatureVersion;
        const LibraryPaths paths(utf8(workspace.dbPath()));
        stored["database"] = paths.store(stored["database"].get<std::string>());
        stored["output"] = ".";
        stored["staging"] = paths.store(stored["staging"].get<std::string>());
        for (auto &entry : stored["entries"])
        {
            for (const auto *key : {"old_db_path","original","final","temporary"})
            {
                entry[key] = paths.store(entry[key].get<std::string>());
            }
        }
        output << stored;
    }
    {
        Database blocked(request.dbPath, Database::OpenMode::Existing);
        CHECK_FALSE(blocked.isOpen());
        CHECK(blocked.error().find("unfinished color reorder") != std::string::npos);
    }
    const auto journalPath = utf8(libraryJournalPath(request.dbPath));
    const auto journalBytes = readBytesUnicode(journalPath);
    const auto databaseBytes = readBytesUnicode(request.dbPath);
    for (bool dryRun : {true, false})
    {
        const auto result = DatabaseService().purge({request.dbPath, dryRun, !dryRun});
        CHECK_FALSE(result.status.ok);
        CHECK(result.status.message.find("library add") != std::string::npos);
        CHECK(result.purge.orphanCount == 0);
        CHECK(result.purge.removedCount == 0);
        CHECK(readBytesUnicode(journalPath) == journalBytes);
        CHECK(readBytesUnicode(request.dbPath) == databaseBytes);
        for (const auto &record : records)
        {
        }
    }
    auto append = request;
    append.appendMode = true;
    append.inputDir = utf8(workspace.emptyInputDir());
    const auto recovered = BuildService().run(append);
    REQUIRE_MESSAGE(recovered.ok, recovered.message);
    {
        Database database(request.dbPath, Database::OpenMode::ReadOnly);
        REQUIRE(database.isOpen());
        const auto restored = database.allRecords();
        REQUIRE(restored.size() == records.size());
        for (size_t i = 0; i < restored.size(); ++i)
        {
            CHECK(restored[i].id == records[i].id);
            CHECK(restored[i].fileHash == records[i].fileHash);
            CHECK(readBytesUnicode(restored[i].filePath) == imageBytes[i]);
        }
    }
    CHECK_FALSE(fs::exists(staging));
    CHECK_FALSE(fs::exists(libraryJournalPath(request.dbPath)));
}

TEST_CASE("color reorder handles occupied paths and releases library locks")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    const auto request = makeBuildRequest(workspace);
    REQUIRE(BuildService().run(request).ok);
    Database database(request.dbPath, Database::OpenMode::Build);
    REQUIRE(database.isOpen());
    Database blocked(request.dbPath, Database::OpenMode::Existing);
    CHECK_FALSE(blocked.isOpen());
    auto records = database.allRecords();
    ColorOrderResult result;
    std::string error;
    SUBCASE("unindexed file is preserved")
    {
        const auto destination = workspace.outputDir();
        requireWriteImage(destination / "000000.png", cv::Mat(32, 32, CV_8UC3, cv::Scalar(1, 2, 3)));
        CHECK_FALSE(reorderLibraryByColor(database, utf8(destination), result, error));
        CHECK(error.find("unindexed file") != std::string::npos);
        CHECK(fs::exists(destination / "000000.png"));
    }
    SUBCASE("color cache and stable reordering")
    {
        REQUIRE_MESSAGE(reorderLibraryByColor(database, request.outputDir, result, error), error);
        CHECK(result.computed == 0);
        ColorOrderResult repeated;
        REQUIRE_MESSAGE(reorderLibraryByColor(database, request.outputDir, repeated, error), error);
        CHECK(repeated.computed == 0);
        CHECK(repeated.renamed == 0);
        CHECK(database.imageColorOrders().size() == 10);
    }
    SUBCASE("cycles retain the two-phase moves")
    {
        const auto colors = database.imageColorOrders();
        auto first = colors.at(records[0].id);
        auto second = colors.at(records[1].id);
        REQUIRE(first.key != second.key);
        std::swap(first.key, second.key);
        REQUIRE(database.saveImageColorOrder(records[0].id, first));
        REQUIRE(database.saveImageColorOrder(records[1].id, second));
        REQUIRE_MESSAGE(reorderLibraryByColor(database, request.outputDir, result, error), error);
        CHECK(result.renamed == 2);
        CHECK(result.fileMoves == 4);
    }
    SUBCASE("invalid color cache is recomputed without modifying matching features")
    {
        auto cached = database.imageColorOrders().at(records[0].id);
        cached.version = 0;
        REQUIRE(database.saveImageColorOrder(records[0].id, cached));
        REQUIRE_MESSAGE(reorderLibraryByColor(database, request.outputDir, result, error), error);
        CHECK(result.computed == 1);
        CHECK(result.renamed == 0);
        CHECK(database.imageColorOrders().at(records[0].id).version == kColorOrderVersion);
    }
    SUBCASE("average changes invalidate the cache even with the same content hash")
    {
        auto changed = records[0];
        changed.avgA += 0.1;
        sqlite3 *raw = nullptr;
        REQUIRE(sqlite3_open(database.path().c_str(), &raw) == SQLITE_OK);
        const auto sql = "UPDATE images SET avg_a=" + std::to_string(changed.avgA) + " WHERE id=" + std::to_string(changed.id);
        REQUIRE(sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(raw);
        REQUIRE_MESSAGE(reorderLibraryByColor(database, request.outputDir, result, error), error);
        CHECK(result.computed == 1);
        CHECK(database.imageColorOrders().at(changed.id).sourceA == doctest::Approx(changed.avgA));
        ColorOrderResult repeated;
        REQUIRE(reorderLibraryByColor(database, request.outputDir, repeated, error));
        CHECK(repeated.computed == 0);
        CHECK(repeated.renamed == 0);
    }
    SUBCASE("missing average fails before moving indexed files")
    {
        sqlite3* raw = nullptr;
        REQUIRE(sqlite3_open(request.dbPath.c_str(), &raw) == SQLITE_OK);
        const auto sql = "UPDATE images SET avg_a=NULL WHERE id=" + std::to_string(records[0].id);
        const int updated = sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr);
        sqlite3_close(raw);
        REQUIRE(updated == SQLITE_OK);
        CHECK_FALSE(reorderLibraryByColor(database, utf8(workspace.outputDir()), result, error));
        CHECK(error.find("invalid average color") != std::string::npos);
        CHECK(result.renamed == 0);
        CHECK_FALSE(fs::exists(libraryJournalPath(request.dbPath)));
    }
#ifdef _WIN32
    SUBCASE("locked source rolls back already staged files")
    {
        const auto handle = CreateFileW(u8path(records[3].filePath).c_str(), GENERIC_READ,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        REQUIRE(handle != INVALID_HANDLE_VALUE);
        const bool reordered = reorderLibraryByColor(database, utf8(workspace.outputDir()), result, error);
        CloseHandle(handle);
        CHECK_FALSE(reordered);
        CHECK_FALSE(fs::exists(libraryJournalPath(request.dbPath)));
    }
#endif
    for (const auto& record : database.allRecords())
    {
        CHECK(fs::exists(u8path(record.filePath)));
    }
}
