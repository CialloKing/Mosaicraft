#include "DesktopWorker.h"
#include "core/EditorSession.h"
#include "core/ApiJson.h"
#include "core/ApiRequestParser.h"
#include "core/Base64.h"
#include "core/LibraryMaintenance.h"
#include "core/UnicodeIO.h"

#include <opencv2/imgcodecs.hpp>
#include <iostream>

namespace mosaicraft
{
using nlohmann::json;
namespace
{
MosaicRequest parseEditorRequest(const json &payload)
{
    const auto fields = payload.find("request");
    if (fields == payload.end() || !fields->is_object())
    {
        throw std::invalid_argument("editor requires a request object; use the matching desktop version");
    }
    MosaicRequest request;
    RequestError error;
    if (!parseMosaicRequestJson(fields->dump(), request, error))
    {
        throw std::invalid_argument(error.message);
    }
    return request;
}

std::string encodeImage(const EditorPixels &image, int quality)
{
    std::vector<unsigned char> jpeg;
    if (!image || !cv::imencode(".jpg", *image, jpeg, {cv::IMWRITE_JPEG_QUALITY, quality}))
    {
        throw std::runtime_error("cannot encode editor preview");
    }
    return encodeBase64(jpeg);
}

EditorEdit readEdit(const json &payload)
{
    const auto &position = payload.at("position");
    const auto &id = payload.at("imageId");
    if (!position.is_number_unsigned() || position.get<uint64_t>() > SIZE_MAX ||
        !id.is_number_unsigned() || id.get<uint64_t>() > INT_MAX)
    {
        throw std::invalid_argument("invalid tile position or image ID");
    }
    return {position.get<size_t>(), id.get<int>(), payload.at("version").get<std::string>()};
}

DesktopLibraryRequest desktopLibraryRequest(const std::string &operation, const json &fields)
{
    using Op = DesktopLibraryOperation;
    const std::map<std::string, Op> operations{{"library-summary", Op::Summary}, {"library-import", Op::Import},
        {"report-library", Op::Report}, {"check-library", Op::Check}, {"create-managed-library", Op::CreateManaged},
        {"build-library", Op::Build}, {"append-library", Op::Append}, {"maintain-library", Op::Maintain}};
    const auto it = operations.find(operation);
    if (it == operations.end())
    {
        throw std::invalid_argument("unknown editor session operation");
    }
    DesktopLibraryRequest result{it->second};
    if (it->second == Op::Summary || it->second == Op::Import || it->second == Op::Report || it->second == Op::Check)
    {
        result.build.dbPath = fields.at("dbPath").get<std::string>();
        result.build.outputDir = fields.value("root", std::string{});
    }
    else
    {
        RequestError error;
        if (!parseBuildRequestJson(fields.dump(), result.build, error))
        {
            throw std::invalid_argument(error.message);
        }
    }
    return result;
}

json desktopLibraryToJson(const DesktopLibraryResult &result)
{
    auto reply = serviceResultToJson(result.status);
    if (!result.database.empty())
    {
        reply["database"] = result.database;
    }
    if (!result.status.runtime.diagnostic.code.empty())
    {
        reply["code"] = result.status.runtime.diagnostic.code;
    }
    if (result.width)
    {
        reply.update({{"width", result.width}, {"height", result.height}, {"total", result.total}});
    }
    if (result.stats)
    {
        reply["stats"] = databaseStatsToJson(*result.stats);
    }
    if (result.health)
    {
        reply["health"] = databaseHealthToJson(*result.health);
    }
    if (result.bytes)
    {
        reply["bytes"] = *result.bytes;
    }
    if (result.rebuilt)
    {
        reply["state"] = *result.rebuilt ? "rebuilt" : "verified";
        reply["empty"] = result.empty;
    }
    return reply;
}

json dispatch(EditorSession &session, const json &payload, RuntimeContext &runtime)
{
    const auto operation = payload.at("op").get<std::string>();
    if (operation == "preview")
    {
        EditorPreviewRequest input;
        input.mosaic = parseEditorRequest(payload);
        input.snapshot = u8path(payload.at("previewDirectory").get<std::string>());
        input.layout = payload.value("layout", std::string{});
        try
        {
            const auto edits = payload.value("edits", json::array());
            if (!edits.is_array())
            {
                throw std::invalid_argument("expected saved edits array");
            }
            for (const auto &edit : edits)
            {
                input.edits.push_back(readEdit(edit));
            }
        }
        catch (const std::exception &error)
        {
            return {{"ok", false}, {"code", "saved_edits_stale"}, {"message", error.what()}};
        }
        const auto result = session.preview(std::move(input), runtime);
        if (!result.status.ok)
        {
            auto reply = serviceResultToJson(result.status);
            reply["code"] = result.status.runtime.diagnostic.code;
            return reply;
        }
        return {{"ok", true}, {"image", encodeImage(result.overview, 91)}, {"reference", encodeImage(result.reference, 85)},
                {"seed", result.seed}, {"columns", result.columns}, {"rows", result.rows},
                {"tileWidth", result.tileWidth}, {"tileHeight", result.tileHeight},
                {"layout", result.layout}, {"distinctTiles", result.distinctTiles}};
    }
    if (operation == "export")
    {
        return serviceResultToJson(session.exportSelection(parseEditorRequest(payload), runtime));
    }
    if (operation == "replace")
    {
        const auto result = session.replace(readEdit(payload), runtime);
        if (!result.status.ok)
        {
            return serviceResultToJson(result.status);
        }
        return {{"ok", true}, {"image", encodeImage(result.overview, 91)}, {"tileKey", result.tileKey},
                {"imageId", result.imageId}};
    }
    if (operation == "candidates")
    {
        const auto result = session.candidates(payload.at("position").get<size_t>(), runtime);
        if (!result.status.ok)
        {
            return serviceResultToJson(result.status);
        }
        auto items = json::array();
        for (const auto &item : result.items)
        {
            items.push_back({{"id", item.imageId}, {"path", item.path}, {"name", item.name},
                             {"version", item.version}, {"weight", item.weight ? json(*item.weight) : json(nullptr)}});
        }
        return {{"ok", true}, {"imageId", result.imageId}, {"candidates", std::move(items)}};
    }
    return desktopLibraryToJson(runDesktopLibrary(desktopLibraryRequest(operation, payload.at("request")), runtime));
}
} // namespace

int runEditorSession(std::istream &input, std::ostream &output, const std::filesystem::path &cancelFile)
{
    EditorSession session;
    std::string line;
    while (std::getline(input, line))
    {
        try
        {
            if (line.size() > 16 * 1024 * 1024)
            {
                throw std::invalid_argument("editor request is too large");
            }
            const auto payload = json::parse(line);
            RuntimeContext::ProgressHandler progress;
            RuntimeContext::StageHandler stages;
            const auto requestId = payload.value("progressRequestId", 0);
            if (requestId > 0)
            {
                progress = [requestId](const ProgressSnapshot &snapshot)
                {
                    writeDesktopProgress(snapshot, requestId);
                };
            }
            else if (payload.value("progress", false))
            {
                stages = [](const std::string &name)
                {
                    std::cerr << "MOSAICRAFT_STAGE " << name << std::endl;
                };
            }
            RuntimeContext runtime(false, cancelFile, std::move(stages), std::move(progress));
            runtime.checkCanceled();
            const auto result = dispatch(session, payload, runtime);
            output << result.dump(-1, ' ', false, json::error_handler_t::replace) << std::endl;
            if (runtime.cancellationRequested())
            {
                break;
            }
        }
        catch (const std::exception &error)
        {
            output << json{{"ok", false}, {"message", error.what()}}.dump(-1, ' ', false, json::error_handler_t::replace)
                   << std::endl;
        }
        std::error_code error;
        if (!cancelFile.empty() && std::filesystem::exists(cancelFile, error))
        {
            break;
        }
    }
    return 0;
}
} // namespace mosaicraft
