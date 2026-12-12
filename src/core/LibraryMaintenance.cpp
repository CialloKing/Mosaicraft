#include "LibraryMaintenance.h"

#include "RequestValidation.h"
#include "json.hpp"
#include "BuildService.h"
#include "Database.h"
#include "DatabaseService.h"
#include "NormalizeService.h"
#include "LibraryAccess.h"
#include "ManagedLibrary.h"
#include "MosaicPlanning.h"
#include "OutputPublication.h"
#include "ProjectService.h"
#include "UnicodeIO.h"
#include "third_party/picosha2/picosha2.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace mosaicraft
{
using namespace managed_library;
using nlohmann::json;
namespace fs = std::filesystem;

namespace
{
constexpr char receiptFile[] = "desktop-library.json";

std::string activeGeneration(const fs::path &directory)
{
    std::ifstream file(directory / activeLibraryFile, std::ios::binary);
    char name[64];
    file.read(name, sizeof(name));
    const std::string result(name, static_cast<size_t>(file.gcount()));
    return isLibraryGeneration(result) ? result : std::string{};
}

json readJson(const fs::path &path)
{
    std::ifstream file(path, std::ios::binary);
    auto value = file ? json::parse(file, nullptr, false) : json{};
    return value.is_object() ? std::move(value) : json::object();
}

struct SourceSnapshot
{
    std::string hash;
    size_t count;
    bool complete;
};

SourceSnapshot sourceSnapshot(const fs::path &source, const fs::path &managed,
                              const BuildRequest &request, RuntimeContext &runtime)
{
    std::vector<fs::path> images;
    bool complete = detail::scanSourceImages(source, request.recursive, runtime, [&](const fs::directory_entry &entry)
    {
        if (entry.is_symlink() && pathWithin(entry.path(), managed))
        {
            throw std::invalid_argument("a source image points into the generated library: " + pathToUtf8(entry.path()));
        }
        images.push_back(entry.path());
    });
    std::sort(images.begin(), images.end());

    auto buildOptions = json::array({pathToUtf8(source), request.recursive, request.normalizeWidth,
        request.normalizeHeight, request.encoding.jpgQuality, request.encoding.pngLevel,
        request.encoding.webpQuality.value_or(0)});
    if (request.cropMode != CropMode::Center)
    {
        buildOptions.push_back(cropModeName(request.cropMode));
        buildOptions.push_back(cropDeviceName(request.cropDevice.value_or(CropDevice::Auto)));
    }
    const auto options = buildOptions.dump();
    picosha2::hash256_one_by_one hash;
    hash.process(options.begin(), options.end());
    const auto total = images.size();
    size_t checked = 0;
    runtime.stage("verifying_source");
    runtime.advance("source_files", 0, total, "images");
    for (const auto &image : images)
    {
        runtime.checkCanceled();
        try
        {
            const auto record = json::array({image.lexically_relative(source).generic_u8string(), sha256File(image)}).dump();
            hash.process(record.begin(), record.end());
        }
        catch (const std::runtime_error &error)
        {
            complete = false;
            runtime.emit("warning", "source_hash_failed", error.what(), "inputDir", pathToUtf8(image));
        }
        ++checked;
        runtime.advance("source_files", checked, total, "images", checked == total);
    }
    hash.finish();
    return {picosha2::get_hash_hex_string(hash), images.size(), complete};
}

void writeFile(const fs::path &path, const std::string &contents)
{
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << contents;
    output.close();
    if (!output) throw std::runtime_error("cannot write " + pathToUtf8(path));
}

bool containsOnlyGeneratedFiles(const fs::path &directory)
{
    const auto marker = readJson(directory / ".mosaicraft-output.json");
    const auto entries = marker.find("files");
    if (entries == marker.end() || !entries->is_array()) return false;

    std::set<std::string> files{".mosaicraft-output.json", "mosaicraft.db.library.lock", "mosaicraft.db-wal",
        "mosaicraft.db-shm", "features/lib.ann196", "features/lib.ann196.meta", "features/lib.ann196.tmp",
        "features/lib.ann196.meta.tmp", "index/lib.ann196", "index/lib.ann196.meta", "index/lib.ann196.tmp",
        "index/lib.ann196.meta.tmp"};
    std::set<fs::path> directories{"index"};
    for (const auto &entry : *entries)
    {
        if (!entry.is_string()) return false;
        const auto &name = entry.get_ref<const std::string &>();
        files.insert(name);
        for (auto parent = u8path(name).parent_path(); !parent.empty(); parent = parent.parent_path())
        {
            if (parent.has_root_path()) return false;
            directories.insert(parent);
        }
    }
    for (const auto &entry : fs::recursive_directory_iterator(directory))
    {
        if (entry.is_symlink() || !pathWithin(entry.path(), directory)) return false;
        const auto relative = entry.path().lexically_relative(directory);
        if (entry.is_directory() ? !directories.count(relative) :
            !entry.is_regular_file() || !files.count(relative.generic_u8string())) return false;
    }
    return true;
}

void removeObsolete(const fs::path &directory, const std::string &active, const RuntimeContext &runtime,
                    bool preserveComplete = false)
{
    try
    {
        for (const auto &generation : fs::directory_iterator(directory))
        {
            if (runtime.cancellationRequested()) return;
            const auto path = generation.path();
            const auto name = pathToUtf8(path.filename());
            std::error_code error;
            if (name == active || !isLibraryGeneration(name) || !generation.is_directory(error) || error ||
                fs::canonical(path, error) != path || error) continue;
            const auto receipt = readJson(path / receiptFile);
            // Keep the last complete generation until a full sync supersedes it.
            if (preserveComplete && receipt.contains("sourceHash"))
            {
                continue;
            }
            if (!receipt.contains("generation") || receipt["generation"] != name || !containsOnlyGeneratedFiles(path)) continue;

            const auto database = path / databaseFile;
            const auto lock = u8path(pathToUtf8(database) + ".library.lock");
            {
                const LibraryAccess access(pathToUtf8(database), true);
                if (!access.acquired()) continue;
                // A render started before publication may still be reading the old generation.
                for (const auto &entry : fs::directory_iterator(path))
                {
                    if (entry.path() != lock && pathWithin(entry.path(), path)) fs::remove_all(entry.path(), error);
                }
            }
            fs::remove(lock, error);
            fs::remove(path, error);
        }
    }
    catch (const fs::filesystem_error &)
    {
        // Cleanup can be retried on the next launch and does not affect the active generation.
    }
}

DesktopLibraryResult verifiedLibrary(const fs::path &database, const DatabaseHealthResult &health, bool rebuilt)
{
    if (!health.status.ok)
    {
        return {health.status};
    }
    DesktopLibraryResult result{health.status, pathToUtf8(database)};
    result.rebuilt = rebuilt;
    result.empty = health.health.empty;
    return result;
}

DesktopLibraryResult maintain(BuildRequest request, RuntimeContext &runtime)
{
    const auto root = fs::weakly_canonical(fs::absolute(u8path(request.outputDir)));
    const auto directory = root / managedDirectory;
    if (fs::weakly_canonical(directory) != directory)
        throw std::invalid_argument("the managed library directory cannot be a link");
    // The only replaceable artifacts live inside the desktop's cache. A library supplied by the user stays usable.
    if (!request.inputDir.empty())
    {
        protectOutput(pathToUtf8(directory), {request.inputDir});
        fs::create_directories(directory);
    }

    const auto verify = [&](const fs::path &db) { return DatabaseService().health({pathToUtf8(db), true}, &runtime); };
    if (!fs::exists(directory))
        return verifiedLibrary(root / databaseFile, verify(root / databaseFile), false);

    const LibraryAccess maintenanceLock(pathToUtf8(directory / "maintenance"), true, 5000);
    if (!maintenanceLock.acquired())
    {
        return {ServiceResult::failure(2, maintenanceLock.error(), maintenanceLock.errorCode())};
    }
    const auto active = activeGeneration(directory);
    const auto activePath = directory / active;
    const auto database = (active.empty() ? root : activePath) / databaseFile;
    runtime.stage("checking_library");
    const auto health = verify(database);
    if (request.inputDir.empty()) return verifiedLibrary(database, health, false);

    const auto source = fs::canonical(u8path(request.inputDir));
    runtime.stage("checking_source");
    const auto snapshot = sourceSnapshot(source, directory, request, runtime);
    auto receipt = readJson(activePath / receiptFile);
    if (snapshot.complete && health.status.ok && !active.empty() && receipt["generation"] == active &&
        receipt["sourceHash"] == snapshot.hash && receipt["records"] == health.health.total)
    {
        removeObsolete(directory, active, runtime);
        return verifiedLibrary(database, health, false);
    }

    std::random_device random;
    std::string generation;
    do { generation = std::string(generationPrefix) + std::to_string(random()); }
    while (fs::exists(directory / generation));
    OutputPublication publication(pathToUtf8(directory / generation), true, false, {pathToUtf8(source)});
    const auto stage = u8path(publication.workPath());
    const auto stagedDb = stage / databaseFile;
    bool complete = snapshot.complete;
    if (snapshot.count == 0)
    {
        if (!complete)
        {
            return {runtimeFailure(runtime, 1, "cannot verify an empty material source", "input_unreadable",
                                   "inputDir", request.inputDir)};
        }
        Database empty(pathToUtf8(stagedDb), Database::OpenMode::Build);
        if (!empty.createTables(request.normalizeWidth, request.normalizeHeight))
        {
            return {ServiceResult::failure(2, empty.error().empty() ?
                "cannot create an empty material library" : empty.error(), empty.errorCode(), "dbPath")};
        }
    }
    else
    {
        request.inputDir = pathToUtf8(source);
        request.outputDir = publication.workPath();
        request.dbPath.clear();
        request.appendMode = request.normalizeOnly = request.forceMode = false;
        // 由核心校验模型与设备，成功后才发布使用所选裁剪策略的图库。
        const auto built = BuildService().run(request, runtime);
        if (!built.ok) return {built};
        const auto report = runtime.snapshot();
        complete = complete && report.buildVisuals && report.buildVisuals->normalized == snapshot.count &&
                   !report.warnings.count("source_skipped") && !report.warnings.count("source_scan_skipped");
    }
    runtime.stage("checking_library");
    const auto rebuilt = verify(stagedDb);
    if (!rebuilt.status.ok)
    {
        return {rebuilt.status};
    }
    runtime.stage("checking_source");
    const auto current = sourceSnapshot(source, directory, request, runtime);
    complete = complete && current.complete && snapshot.hash == current.hash;
    json nextReceipt{{"generation", generation}, {"records", rebuilt.health.total}};
    if (complete)
    {
        nextReceipt["sourceHash"] = snapshot.hash;
    }
    else
    {
        if (rebuilt.health.empty)
        {
            return {runtimeFailure(runtime, 1, "cannot publish an empty library from an incomplete source",
                                   "input_unreadable", "inputDir", request.inputDir)};
        }
        // No hash means the next sync must retry, even if no file changed since this attempt.
        runtime.emit("warning", "library_sync_incomplete", "Source changed or could not be fully processed; sync again",
                     "inputDir", request.inputDir);
    }
    writeFile(stage / receiptFile, nextReceipt.dump());
    writeFile(stage / activeLibraryFile, generation);
    // The active pointer changes only after the complete library has been verified and moved into place.
    runtime.stage("publishing_library");
    publication.commit(runtime, [&] {
        fs::rename(directory / generation / activeLibraryFile, directory / activeLibraryFile);
    });
    removeObsolete(directory, generation, runtime, !complete);
    return verifiedLibrary(directory / generation / databaseFile, rebuilt, true);
}
} // namespace

DesktopLibraryResult runDesktopLibrary(DesktopLibraryRequest input, RuntimeContext &runtime)
{
    using Op = DesktopLibraryOperation;
    auto &request = input.build;
    input.read.dbPath = request.dbPath;
    runtime.checkCanceled();
    if (input.operation == Op::Summary || input.operation == Op::Import)
    {
        runtime.stage("reading_library");
        const auto &path = request.dbPath;
        Database database(path, Database::OpenMode::ReadOnly);
        DesktopLibraryResult result{ServiceResult::success(), path};
        if (!database.isOpen())
        {
            result.status = ServiceResult::failure(2, database.error(), database.errorCode(), "dbPath");
        }
        else if (!readLibraryDimensions(database, result.width, result.height))
        {
            result.status = ServiceResult::failure(2, "invalid library feature dimensions", "library_incompatible");
        }
        else
        {
            result.total = database.totalCount();
        }
        return result;
    }
    if (input.operation == Op::Report)
    {
        runtime.stage("reading_colors");
        auto report = DatabaseService().stats(input.read, &runtime);
        DesktopLibraryResult result{std::move(report.status)};
        result.stats = std::move(report.stats);
        return result;
    }
    if (input.operation == Op::Check)
    {
        runtime.stage("checking_library");
        auto check = DatabaseService().health(input.read, &runtime);
        DesktopLibraryResult result{std::move(check.status)};
        if (result.status.ok || result.status.runtime.diagnostic.code == "library_integrity_failed")
        {
            result.health = std::move(check.health);
        }
        runtime.stage("counting_library_bytes");
        uintmax_t bytes = 0;
        size_t files = 0;
        std::error_code error;
        for (auto it = fs::recursive_directory_iterator(u8path(request.outputDir), error);
             !error && it != fs::recursive_directory_iterator(); it.increment(error))
        {
            runtime.checkCanceled();
            if (fs::is_regular_file(it->symlink_status(error)) && !error)
            {
                runtime.advance("files", ++files, -1, "files");
                const auto size = it->file_size(error);
                if (!error)
                {
                    bytes += size;
                }
            }
        }
        if (!error)
        {
            runtime.advance("files", files, -1, "files", true);
            result.bytes = bytes;
        }
        return result;
    }

    request.appendMode = input.operation == Op::Append;
    request.normalizeOnly = request.forceMode = request.allowPrompt = false;
    std::string error, field;
    if (!validateBuildRequest(request, error, &field))
    {
        return {runtimeResult(runtimeFailure(runtime, 1, error, "invalid_argument", field), runtime)};
    }
    if (input.operation == Op::Maintain)
    {
        auto result = maintain(std::move(request), runtime);
        if (result.rebuilt.value_or(false))
        {
            result.status.runtime = runtime.snapshot();
        }
        return result;
    }
    if (input.operation == Op::Append)
    {
        if (request.inputDir.empty() || request.dbPath.empty())
        {
            throw std::invalid_argument("append requires a source and an existing library");
        }
        protectOutput(pathToUtf8(u8path(request.dbPath).parent_path()), {request.inputDir});
        return {BuildService().run(request, runtime)};
    }

    if (request.inputDir.empty() || request.outputDir.empty())
    {
        throw std::invalid_argument("library build requires source and output directories");
    }
    const auto destination = request.outputDir;
    OutputPublication publication(destination, true, false, {request.inputDir});
    request.outputDir = publication.workPath();
    request.dbPath.clear();
    if (input.operation == Op::CreateManaged)
    {
        auto result = maintain(std::move(request), runtime);
        if (result.status.ok)
        {
            const auto relative = u8path(result.database).lexically_relative(u8path(publication.workPath()));
            publication.commit(runtime);
            result.database = pathToUtf8(u8path(destination) / relative);
            result.status.runtime = runtime.snapshot();
        }
        return result;
    }
    auto result = BuildService().run(request, runtime);
    if (result.ok)
    {
        runtime.stage("publishing_library");
        publication.commit(runtime);
        result.runtime = runtime.snapshot();
    }
    return {std::move(result)};
}
} // namespace mosaicraft
