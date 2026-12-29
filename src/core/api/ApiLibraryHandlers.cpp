#include "ApiHandlers.h"
#include "ApiJson.h"
#include "ApiOperations.h"
#include "ApiResponses.h"
#include "ApiImages.h"
#include "core/library/LibraryVisuals.h"
#include "core/library/LibraryStitch.h"
#include "core/runtime/platform/UnicodeIO.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <climits>
#include <list>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <opencv2/imgproc.hpp>

namespace mosaicraft
{
namespace api_detail
{
namespace
{
bool previewNumber(const ApiQueryParams &query, const char *key, size_t &value, bool required)
{
    const auto entry = query.find(key);
    if (entry == query.end())
    {
        return !required;
    }
    const auto &text = entry->second;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size();
}

nlohmann::json previewCatalogItem(const PreviewCatalogEntry &entry)
{
    const auto asset = previewAsset(entry);
    return {{"id", entry.id}, {"name", entry.name}, {"version", asset.version()}, {"available", asset.available}};
}
} // namespace

ApiResponse previewRecommendations(const ApiRequest &request, JobManager &jobs)
{
    PreviewSnapshot snapshot;
    if (!jobs.getPreview(request.id, snapshot) || !snapshot.selection || !snapshot.selection->catalog)
    {
        return previewNotFound();
    }
    size_t position = 0;
    const auto &selection = *snapshot.selection;
    if (!previewNumber(request.query, "position", position, true) || position >= selection.indices.size())
    {
        return badRequest("invalid tile position");
    }
    auto images = nlohmann::json::array();
    for (int id : selection.recommendationsAt(position))
    {
        if (const auto *entry = selection.catalog->find(id))
        {
            images.push_back(previewCatalogItem(*entry));
        }
    }
    return {200, apiOkJson("recommendations", {{"position", position}, {"images", std::move(images)}})};
}

namespace
{
std::string lowerAscii(std::string value)
{
    for (auto &ch : value)
    {
        if (ch >= 'A' && ch <= 'Z')
        {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return value;
}
} // namespace

ApiResponse browsePreviewLibrary(const ApiRequest &request, JobManager &jobs)
{
    PreviewSnapshot snapshot;
    if (!jobs.getPreview(request.id, snapshot) || !snapshot.selection || !snapshot.selection->catalog)
    {
        return previewNotFound();
    }
    size_t offset = 0;
    const auto query = request.query.find("q");
    const auto filter = query == request.query.end() ? std::string{} : lowerAscii(query->second);
    if (!previewNumber(request.query, "offset", offset, false) || filter.size() > 256)
    {
        return badRequest("invalid library query");
    }
    constexpr size_t pageSize = 24;
    auto images = nlohmann::json::array();
    const auto &entries = snapshot.selection->catalog->entries;
    size_t total = 0;
    if (filter.empty())
    {
        total = entries.size();
        // 无筛选时直接定位页面，避免大图库跳页时遍历此前的所有素材。
        if (offset < total)
        {
            const size_t end = offset + std::min(pageSize, total - offset);
            for (size_t i = offset; i < end; ++i)
            {
                images.push_back(previewCatalogItem(entries[i]));
            }
        }
    }
    else
    {
        for (const auto &entry : entries)
        {
            if (std::to_string(entry.id) != filter && lowerAscii(entry.name).find(filter) == std::string::npos)
            {
                continue;
            }
            if (total >= offset && images.size() < pageSize)
            {
                images.push_back(previewCatalogItem(entry));
            }
            ++total;
        }
    }
    const bool more = offset < total && total - offset > images.size();
    return {200, apiOkJson("library", {{"images", std::move(images)}, {"offset", offset}, {"more", more}, {"total", total}})};
}

namespace
{
struct BrowserStore
{
    using Clock = std::chrono::steady_clock;
    std::mutex mutex;
    uint64_t next = 1;
    std::list<std::pair<Clock::time_point, std::shared_ptr<LibraryBrowser>>> recent;

    std::shared_ptr<const LibraryBrowser> get(const std::string &id)
    {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto now = Clock::now();
        recent.remove_if([&](const auto &item) { return now - item.first > std::chrono::minutes(10); });
        const auto found = std::find_if(recent.begin(), recent.end(), [&](const auto &item) { return item.second->id == id; });
        if (found == recent.end())
        {
            return {};
        }
        found->first = now;
        recent.splice(recent.begin(), recent, found);
        return found->second;
    }

    void add(const std::shared_ptr<LibraryBrowser> &browser)
    {
        const std::lock_guard<std::mutex> lock(mutex);
        browser->id = "catalog-" + std::to_string(next++);
        recent.emplace_front(Clock::now(), browser);
        if (recent.size() > 4)
        {
            recent.pop_back();
        }
    }
};

BrowserStore &browserStore()
{
    static BrowserStore store;
    return store;
}

ApiResponse catalogPage(const LibraryBrowser &browser, size_t offset)
{
    if (browser.stitch)
    {
        const auto &layout = *browser.stitch;
        auto formats = nlohmann::json::object();
        for (const auto *format : {"png", "jpg", "webp", "tiff"})
        {
            detail::OutputPlan output;
            std::string error;
            planLibraryStitchOutput(layout, "gallery", format, output, error);
            formats[format] = std::move(error);
        }
        return {200, apiOkJson("catalog", {{"id", browser.id}, {"total", layout.ordered.size()},
            {"version", layout.version}, {"formats", std::move(formats)}, {"background", kLibraryStitchBackground},
            {"rows", layout.rows}, {"columns", layout.columns}, {"tileWidth", layout.tileWidth},
            {"tileHeight", layout.tileHeight}, {"width", layout.width()}, {"height", layout.height()}})};
    }
    auto items = nlohmann::json::array();
    const auto total = browser.ordered.size();
    const auto count = offset < total ? std::min<size_t>(24, total - offset) : 0;
    for (size_t i = 0; i < count; ++i)
    {
        const auto &entry = browser.ordered[offset + i];
        auto item = previewCatalogItem(entry);
        const auto tiles = browser.tiles.find(entry.id);
        const auto distance = browser.distances.find(entry.id);
        if (tiles != browser.tiles.end())
        {
            item["tiles"] = tiles->second;
        }
        if (distance != browser.distances.end())
        {
            item["distance"] = distance->second;
        }
        items.push_back(std::move(item));
    }
    return {200, apiOkJson("catalog", {{"id", browser.id}, {"version", std::to_string(browser.version)},
                                      {"total", total}, {"offset", offset}, {"items", std::move(items)}})};
}
} // namespace

ApiResponse openCatalog(const std::string &body)
{
    const auto payload = nlohmann::json::parse(body, nullptr, false);
    if (!payload.is_object() || !payload.contains("dbPath") || !payload["dbPath"].is_string() ||
        !payload.contains("sort") || !payload["sort"].is_string() ||
        (payload.contains("anchor") && (!payload["anchor"].is_number_integer() ||
                                        payload["anchor"] <= 0 || payload["anchor"] > INT_MAX)))
    {
        return badRequest("catalog requires dbPath, sort and an optional positive anchor ID");
    }
    const auto sort = payload["sort"].get<std::string>();
    if (sort != "color" && sort != "usage" && sort != "similarity" && sort != "number")
    {
        return badRequest("unknown catalog sort");
    }
    static std::mutex buildMutex;
    const std::unique_lock<std::mutex> lock(buildMutex, std::try_to_lock);
    if (!lock.owns_lock())
    {
        return resultResponse(400, ServiceResult::failure(1, "another catalog is being prepared", "library_busy"));
    }
    auto browser = std::make_shared<LibraryBrowser>();
    ServiceResult result;
    const auto dbPath = payload["dbPath"].get<std::string>();
    if (sort == "number")
    {
        if ((payload.contains("aspect") && (!payload["aspect"].is_string() || payload["aspect"] == "")) ||
            (payload.contains("columns") && (!payload["columns"].is_number_integer() ||
                                           payload["columns"] <= 0 || payload["columns"] > INT_MAX)))
        {
            return badRequest("sheet layout requires a W:H ratio or positive columns");
        }
        auto layout = std::make_shared<LibraryStitchLayout>();
        result = planLibraryStitch(dbPath, {payload.value("aspect", std::string{}), payload.value("columns", 0)}, *layout);
        browser->stitch = std::move(layout);
        browser->stitchDbPath = dbPath;
    }
    else
    {
        result = browseLibrary(dbPath, sort, payload.value("anchor", 0), *browser);
    }
    if (!result.ok)
    {
        return resultResponse(400, result);
    }
    browserStore().add(browser);
    return catalogPage(*browser, 0);
}

namespace
{
ApiResponse stitchCatalogImage(const LibraryStitchLayout &layout, const std::string &key)
{
    cv::Rect region(0, 0, layout.columns, layout.rows);
    int edge = 1200;
    if (key != "overview")
    {
        if (!imageCoordinates<5>(key, {&region.x, &region.y, &region.width, &region.height, &edge}))
        {
            return badRequest("invalid sheet region");
        }
    }
    try
    {
        const auto image = renderLibraryStitchPreview(layout, region, edge);
        std::vector<unsigned char> jpeg;
        if (!cv::imencode(".jpg", image, jpeg, {cv::IMWRITE_JPEG_QUALITY, 90}))
        {
            return previewImageNotFound();
        }
        return imageResponse(std::move(jpeg));
    }
    catch (const std::invalid_argument &error)
    {
        return badRequest(error.what());
    }
    catch (const std::exception &error)
    {
        return resultResponse(500, ServiceResult::failure(1, error.what(), "preview_failed"));
    }
}
} // namespace

ApiResponse readCatalog(const ApiRequest &request)
{
    const auto browser = browserStore().get(request.id);
    if (!browser)
    {
        return resultResponse(404, ServiceResult::failure(1, "catalog has expired", "catalog_expired"));
    }
    if (request.operation == ApiOperation::GetCatalog)
    {
        size_t offset = 0;
        if (!previewNumber(request.query, "offset", offset, false))
        {
            return badRequest("invalid catalog offset");
        }
        return catalogPage(*browser, offset);
    }
    if (browser->stitch)
    {
        return stitchCatalogImage(*browser->stitch, request.artifactId);
    }
    int id = 0;
    const auto &key = request.artifactId;
    const auto dash = key.find('-');
    if (dash == std::string::npos)
    {
        return badRequest("catalog image requires an ID and version");
    }
    const auto result = std::from_chars(key.data(), key.data() + dash, id);
    if (result.ec != std::errc{} || result.ptr != key.data() + dash)
    {
        return badRequest("invalid catalog image ID");
    }
    const auto found = browser->positions.find(id);
    if (found == browser->positions.end())
    {
        return previewImageNotFound();
    }
    const auto asset = previewAsset(browser->ordered[found->second]);
    auto version = asset.version();
    std::replace(version.begin(), version.end(), ':', '-');
    if (key.substr(dash + 1) != version)
    {
        return previewConflict("catalog image changed; refresh the catalog");
    }
    return libraryImageResponse(asset, 128);
}

ApiResponse submitDatabaseJob(const std::string &body, JobManager &jobs)
{
    const auto fields = nlohmann::json::parse(body, nullptr, false);
    if (!fields.is_object() || fields.size() != 2 || !fields.contains("action") || !fields["action"].is_string() ||
        !fields.contains("request") || !fields["request"].is_object())
    {
        return badRequest("expected a database action and request object");
    }

    const auto action = fields["action"].get<std::string>();
    const auto payload = fields["request"].dump();
    const auto submit = [&](auto request, auto run, const char *key, auto convert)
    {
        const auto path = request.dbPath;
        const auto id = jobs.submitResultJob("db-" + action, path,
            [request = std::move(request), run, key, convert](RuntimeContext &runtime, nlohmann::json &data)
            {
                auto result = (DatabaseService().*run)(request, &runtime);
                data["database"][key] = convert(result);
                return std::move(result.status);
            });
        JobSnapshot snapshot;
        jobs.getJob(id, snapshot);
        return ApiResponse{202, apiJobJson(snapshot)};
    };
    RequestError error;
    if (action == "stitch")
    {
        const auto &options = fields["request"];
        for (const auto *key : {"catalogId", "outputPath", "format"})
        {
            if (!options.contains(key) || !options[key].is_string() || options[key] == "")
            {
                return badRequest(std::string("library stitch requires ") + key);
            }
        }
        for (const auto *flag : {"overwrite", "thumbnail"})
        {
            if (options.contains(flag) && !options[flag].is_boolean())
            {
                return badRequest(std::string(flag) + " must be a boolean");
            }
        }
        if ((options.contains("quality") && (!options["quality"].is_number_integer() ||
                                            options["quality"] < 1 || options["quality"] > 100)) ||
            (options.contains("pngLevel") && (!options["pngLevel"].is_number_integer() ||
                                             options["pngLevel"] < 1 || options["pngLevel"] > 9)))
        {
            return badRequest("quality must be 1..100 and pngLevel must be 1..9");
        }
        if (options.contains("threads") && (!options["threads"].is_number_integer() ||
                                            options["threads"] < 0 || options["threads"] > 256))
        {
            return badRequest("threads must be an integer in [0, 256]");
        }
        const auto browser = browserStore().get(options["catalogId"].get<std::string>());
        if (!browser || !browser->stitch)
        {
            return badRequest("sheet preview expired; refresh the library layout");
        }
        LibraryStitchRequest request;
        request.dbPath = browser->stitchDbPath;
        request.version = browser->stitch->version;
        request.layout.columns = browser->stitch->columns;
        request.outputPath = options["outputPath"].get<std::string>();
        request.format = options["format"].get<std::string>();
        request.thumbnail = options.value("thumbnail", false);
        request.overwrite = options.value("overwrite", false);
        request.quality = options.value("quality", 100);
        request.pngLevel = options.value("pngLevel", 6);
        request.threads = options.value("threads", 0);
        detail::OutputPlan output;
        std::string message;
        if (!planLibraryStitchOutput(*browser->stitch, request.outputPath, request.format, output, message))
        {
            return badRequest(message);
        }
        const auto id = jobs.submitResultJob("db-stitch", output.path, [request](RuntimeContext &runtime, nlohmann::json &)
        {
            return exportLibraryStitch(request, runtime);
        });
        JobSnapshot snapshot;
        jobs.getJob(id, snapshot);
        return {202, apiJobJson(snapshot)};
    }
    if (action == "stats" || action == "health")
    {
        DatabaseRequest request;
        const auto operation = action == "stats" ? ApiOperation::DatabaseStats : ApiOperation::DatabaseHealth;
        if (!parseDatabaseRequestApi({}, payload, request, error, operation))
        {
            return badRequest(error);
        }
        if (action == "stats")
        {
            return submit(std::move(request), &DatabaseService::stats, "stats",
                          [](const auto &result) { return databaseStatsToJson(result.stats); });
        }
        return submit(std::move(request), &DatabaseService::health, "health",
                      [](const auto &result) { return databaseHealthToJson(result.health); });
    }
    if (action == "usage")
    {
        DatabaseUsageRequest request;
        if (!parseDatabaseUsageRequestApi({}, payload, request, error))
        {
            return badRequest(error);
        }
        return submit(std::move(request), &DatabaseService::usage, "usage",
                      [](const auto &result) { return databaseUsageToJson(result.usage); });
    }
    if (action == "export")
    {
        DatabaseUsageExportRequest request;
        if (!parseDatabaseUsageExportRequestApi({}, payload, request, error))
        {
            return badRequest(error);
        }
        return submit(std::move(request), &DatabaseService::exportUsage, "export",
                      [](const auto &result) { return databaseUsageExportToJson(result.exportInfo); });
    }
    if (action == "purge")
    {
        DatabasePurgeRequest request;
        if (!parseDatabasePurgeRequestApi({}, payload, request, error))
        {
            return badRequest(error);
        }
        return submit(std::move(request), &DatabaseService::purge, "purge",
                      [](const auto &result) { return databasePurgeToJson(result.purge); });
    }
    return badRequest("unknown database action");
}
} // namespace api_detail

using namespace api_detail;

namespace
{
int databaseMaintenanceErrorStatus(const ServiceResult& status)
{
    return status.exitCode == 2 ? 500 : 400;
}
} // namespace

ApiResponse apiDatabaseStats(const ApiQueryParams& query, const std::string& body)
{
    DatabaseRequest request;
    RequestError error;
    if (!parseDatabaseRequestApi(query, body, request, error)) return badRequest(error);

    DatabaseService service;
    const auto result = service.stats(request);
    if (!result.status.ok) return resultResponse(500, result.status);
    if (request.dimensionsOnly)
    {
        return {200, apiPayloadJson(result.status, "stats", {{"featureWidth", result.stats.featureWidth},
                                                            {"featureHeight", result.stats.featureHeight}})};
    }
    return {200, apiPayloadJson(result.status, "stats", databaseStatsToJson(result.stats))};
}

ApiResponse apiDatabaseHealth(const ApiQueryParams& query, const std::string& body)
{
    DatabaseRequest request;
    RequestError error;
    if (!parseDatabaseRequestApi(query, body, request, error, ApiOperation::DatabaseHealth))
    {
        return badRequest(error);
    }

    DatabaseService service;
    const auto result = service.health(request);
    if (!result.status.ok) return resultResponse(500, result.status);
    return {200, apiPayloadJson(result.status, "health", databaseHealthToJson(result.health))};
}

ApiResponse apiDatabaseUsage(const ApiQueryParams& query, const std::string& body)
{
    DatabaseUsageRequest request;
    RequestError error;
    if (!parseDatabaseUsageRequestApi(query, body, request, error)) return badRequest(error);

    DatabaseService service;
    const auto result = service.usage(request);
    if (!result.status.ok) return resultResponse(500, result.status);
    return {200, apiPayloadJson(result.status, "usage", databaseUsageToJson(result.usage))};
}

ApiResponse apiDatabaseUsageExport(const ApiQueryParams& query, const std::string& body)
{
    DatabaseUsageExportRequest request;
    RequestError error;
    if (!parseDatabaseUsageExportRequestApi(query, body, request, error)) return badRequest(error);

    DatabaseService service;
    const auto result = service.exportUsage(request);
    return {
        result.status.ok ? 200 : databaseMaintenanceErrorStatus(result.status),
        apiPayloadJson(result.status, "export", databaseUsageExportToJson(result.exportInfo))
    };
}

ApiResponse apiDatabasePurge(const ApiQueryParams& query, const std::string& body)
{
    DatabasePurgeRequest request;
    RequestError error;
    if (!parseDatabasePurgeRequestApi(query, body, request, error)) return badRequest(error);

    DatabaseService service;
    const auto result = service.purge(request);
    return {
        result.status.ok ? 200 : databaseMaintenanceErrorStatus(result.status),
        apiPayloadJson(result.status, "purge", databasePurgeToJson(result.purge))
    };
}

ApiResponse apiInspect(const ApiQueryParams& query, const std::string& body)
{
    InspectRequest request;
    RequestError error;
    if (!parseInspectRequestApi(query, body, request, error)) return badRequest(error);

    InspectService service;
    const auto result = service.inspect(request);
    if (!result.status.ok) return resultResponse(400, result.status);
    return {200, apiPayloadJson(result.status, "inspect", inspectResultToJson(result))};
}
} // namespace mosaicraft
