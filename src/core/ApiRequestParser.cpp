#include "ApiRequestParser.h"
#include "NumericParsing.h"

#include "ApiMetadata.h"
#include "json.hpp"
#include "RequestValidation.h"

#include <algorithm>
#include <set>
#include <stdexcept>
#include <cerrno>
#include <cctype>
#include <cstdlib>
#include <climits>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <string>

namespace mosaicraft
{

namespace
{

using json = nlohmann::json;



bool validateFields(const json &body, ApiOperation operation, RequestError &error)
{
    for (const auto &endpoint : apiEndpointMetadata())
    {
        if (endpoint.operation != operation)
        {
            continue;
        }
        for (auto value = body.begin(); value != body.end(); ++value)
        {
            if (std::find(endpoint.requestFields.begin(), endpoint.requestFields.end(), value.key()) == endpoint.requestFields.end() || value->is_null())
            {
                error.field = value.key();
                error = "unknown or null field: " + value.key();
                return false;
            }
        }
        if (operation == ApiOperation::Mosaic || operation == ApiOperation::SubmitBuildJob)
        {
            for (const auto &field : endpoint.requiredFields)
            {
                if (!body.contains(field))
                {
                    error.field = field;
                    error = "required field: " + field;
                    return false;
                }
            }
        }
        return true;
    }
    error = "unsupported operation";
    return false;
}

bool requireIntAtLeast(const std::string &field, int value, int minimum, RequestError &error)
{
    if (value >= minimum)
    {
        return true;
    }
    error.field = field;
    error = field + " must be at least " + std::to_string(minimum);
    return false;
}

bool requireIntBetween(const std::string &field, int value, int minimum, int maximum, RequestError &error)
{
    if (value >= minimum && value <= maximum)
    {
        return true;
    }
    error.field = field;
    error = field + " must be between " + std::to_string(minimum) + " and " + std::to_string(maximum);
    return false;
}

bool requireDoubleAtLeast(const std::string &field, double value, double minimum, RequestError &error)
{
    if (value >= minimum)
    {
        return true;
    }
    error.field = field;
    error = field + " must be at least " + std::to_string(minimum);
    return false;
}

bool requireDoubleBetween(const std::string &field, double value, double minimum, double maximum, RequestError &error)
{
    if (value >= minimum && value <= maximum)
    {
        return true;
    }
    error.field = field;
    error = field + " must be between " + std::to_string(minimum) + " and " + std::to_string(maximum);
    return false;
}

bool parseJsonObject(const std::string &body, json &values, RequestError &error)
{
    if (body.empty())
    {
        values = json::object();
        return true;
    }
    try
    {
        std::vector<std::set<std::string>> keys;
        auto uniqueKeys = [&](int, json::parse_event_t event, json &value)
        {
            if (event == json::parse_event_t::object_start)
            {
                keys.emplace_back();
            }
            else if (event == json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
            {
                throw std::runtime_error("duplicate JSON key: " + value.get<std::string>());
            }
            else if (event == json::parse_event_t::object_end)
            {
                keys.pop_back();
            }
            return true;
        };
        values = json::parse(body, uniqueKeys);
    }
    catch (const json::parse_error &e)
    {
        error = std::string("invalid JSON body: ") + e.what();
        return false;
    }
    catch (const std::runtime_error &e)
    {
        error = e.what();
        return false;
    }
    if (!values.is_object())
    {
        error = "JSON body must be an object";
        return false;
    }
    return true;
}

bool validateQuery(const ApiQueryParams &query, const std::string &body, ApiOperation operation, RequestError &error)
{
    json values;
    if (!parseJsonObject(body, values, error))
    {
        return false;
    }
    for (const auto &endpoint : apiEndpointMetadata())
    {
        if (endpoint.operation != operation)
        {
            continue;
        }
        for (const auto &item : query)
        {
            if (std::find(endpoint.acceptedQueryKeys.begin(), endpoint.acceptedQueryKeys.end(), item.first) == endpoint.acceptedQueryKeys.end() || values.contains(item.first))
            {
                error.field = item.first;
                error = "unknown or repeated parameter: " + item.first;
                return false;
            }
        }
        return true;
    }
    return false;
}

bool getStringField(const json &body, const std::vector<std::string> &keys, std::string &out, RequestError &error)
{
    if (!error.empty())
    {
        return false;
    }
    for (const auto &key : keys)
    {
        auto it = body.find(key);
        if (it == body.end() || it->is_null())
        {
            continue;
        }
        if (!it->is_string())
        {
            error.field = keys.front();
            error = key + " must be a string";
            return false;
        }
        out = it->get<std::string>();
        return true;
    }
    return false;
}

bool getIntField(const json &body, const std::vector<std::string> &keys, int &out, RequestError &error)
{
    if (!error.empty())
    {
        return false;
    }
    for (const auto &key : keys)
    {
        auto it = body.find(key);
        if (it == body.end() || it->is_null())
        {
            continue;
        }
        if (!it->is_number_integer() && !it->is_number_unsigned())
        {
            error.field = keys.front();
            error = key + " must be a number";
            return false;
        }
        double value = it->get<double>();
        if (!std::isfinite(value) || value < static_cast<double>(std::numeric_limits<int>::min()) ||
            value > static_cast<double>(std::numeric_limits<int>::max()))
        {
            error.field = keys.front();
            error = key + " is out of range";
            return false;
        }
        if (std::floor(value) != value)
        {
            error.field = keys.front();
            error = key + " must be an integer";
            return false;
        }
        out = static_cast<int>(value);
        return true;
    }
    return false;
}

bool getDoubleField(const json &body, const std::vector<std::string> &keys, double &out, RequestError &error)
{
    if (!error.empty())
    {
        return false;
    }
    for (const auto &key : keys)
    {
        auto it = body.find(key);
        if (it == body.end() || it->is_null())
        {
            continue;
        }
        if (!it->is_number())
        {
            error.field = keys.front();
            error = key + " must be a number";
            return false;
        }
        double value = it->get<double>();
        if (!std::isfinite(value))
        {
            error.field = keys.front();
            error = key + " is out of range";
            return false;
        }
        out = value;
        return true;
    }
    return false;
}

bool getBoolField(const json &body, const std::vector<std::string> &keys, bool &out, RequestError &error)
{
    if (!error.empty())
    {
        return false;
    }
    for (const auto &key : keys)
    {
        auto it = body.find(key);
        if (it == body.end() || it->is_null())
        {
            continue;
        }
        if (!it->is_boolean())
        {
            error.field = keys.front();
            error = key + " must be a boolean";
            return false;
        }
        out = it->get<bool>();
        return true;
    }
    return false;
}

bool hasQuery(const ApiQueryParams &query, const std::string &key)
{
    return query.find(key) != query.end();
}

std::string getQuery(const ApiQueryParams &query, const std::string &key)
{
    auto it = query.find(key);
    return it == query.end() ? std::string() : it->second;
}

std::vector<std::string> keysFor(const std::string &field)
{
    return {field};
}

bool getQueryField(const ApiQueryParams &query, const std::string &field, std::string &out)
{
    for (const auto &key : keysFor(field))
    {
        if (hasQuery(query, key))
        {
            out = getQuery(query, key);
            return true;
        }
    }
    return false;
}

bool getQueryBool(const ApiQueryParams &query, const std::string &field,
                  bool defaultForPresence, bool &out, RequestError &error)
{
    std::string value;
    if (!getQueryField(query, field, value))
    {
        return false;
    }
    if (value == "true")
    {
        out = true;
        return true;
    }
    if (value == "false")
    {
        out = false;
        return true;
    }
    error.field = field;
    error = field + " must be a boolean";
    return false;
}

bool getQueryInt(const ApiQueryParams &query, const std::string &field, int &out,
                 RequestError &error)
{
    std::string value;
    if (!getQueryField(query, field, value))
    {
        return false;
    }
    if (!parseStrictInt(value, out))
    {
        error.field = field;
        error = field + " must be a number";
        return false;
    }
    return true;
}

} // namespace

bool parseProjectRequestJson(const std::string &body, ApiOperation operation, ProjectRequest &request,
                             RequestError &error)
{
    json fields;
    if (!parseJsonObject(body, fields, error) || !validateFields(fields, operation, error))
    {
        return false;
    }
    try
    {
        if (!fields.contains("projectPath") || !fields["projectPath"].is_string() ||
            fields["projectPath"].get<std::string>().empty())
        {
            throw std::invalid_argument("projectPath is required");
        }
        request.projectPath = fields["projectPath"];
        for (const auto &flag : {"deep", "overwrite", "resourceMonitor"})
        {
            if (fields.contains(flag) && !fields[flag].is_boolean())
            {
                throw std::invalid_argument(std::string(flag) + " must be a boolean");
            }
        }
        request.deep = fields.value("deep", false);
        request.overwrite = fields.value("overwrite", false);
        request.resourceMonitor = fields.value("resourceMonitor", false);
        if (fields.contains("outputPath"))
        {
            request.outputPath = fields["outputPath"].get<std::string>();
        }
        if ((operation == ApiOperation::SubmitRenderJob || operation == ApiOperation::SubmitProjectPackJob) &&
            request.outputPath.empty())
        {
            throw std::invalid_argument("outputPath is required");
        }
        if (operation != ApiOperation::SubmitRenderJob)
        {
            return true;
        }
        json config = fields;
        config.erase("projectPath");
        config.erase("deep");
        config["inputPath"] = "target.png";
        if (!config.contains("outputMode"))
        {
            const auto suffix = std::filesystem::u8path(request.outputPath).extension().u8string();
            const auto extension = detail::normalizeOutputFormat(suffix.empty() ? "" : suffix.substr(1));
            if (!detail::isSingleImageFormat(extension))
            {
                throw std::invalid_argument("outputMode is required without a recognized image suffix");
            }
            config["outputMode"] = "image";
        }
        MosaicRequest parsed;
        if (!parseMosaicRequestJson(config.dump(), parsed, error))
        {
            return false;
        }
        request.config = parsed.config;
        request.outputTileExplicit = fields.contains("nativeTileW") || fields.contains("nativeTileH");
        if (request.outputTileExplicit && (!fields.contains("nativeTileW") || !fields.contains("nativeTileH")))
        {
            throw std::invalid_argument("nativeTileW and nativeTileH must be provided together");
        }
        request.blendExplicit = fields.contains("overlayStrength");
        if (request.config.outputMode == OutputMode::Html)
        {
            for (const auto &key : {"quality", "jxlEffort", "pngLevel", "format", "writeMode", "generatePreview"})
            {
                if (fields.contains(key))
                {
                    throw std::invalid_argument(std::string(key) + " is incompatible with HTML");
                }
            }
        }
        return true;
    }
    catch (const std::exception &exception)
    {
        error = exception.what();
        return false;
    }
}

bool readAvifOptions(const nlohmann::json &values, AvifEncodingOptions &options, RequestError &error)
{
    int intValue = 0;
    if (getIntField(values, {"avifQuality"}, intValue, error))
    {
        if (!requireIntBetween("avifQuality", intValue, 0, 100, error))
        {
            return false;
        }
        options.quality = intValue;
    }
    if (getIntField(values, {"avifSpeed"}, intValue, error))
    {
        if (!requireIntBetween("avifSpeed", intValue, 0, 10, error))
        {
            return false;
        }
        options.speed = intValue;
    }
    if (getIntField(values, {"avifDepth"}, intValue, error))
    {
        if (!requireIntBetween("avifDepth", intValue, 8, 12, error))
        {
            return false;
        }
        options.depth = intValue;
    }
    getBoolField(values, {"avifLossless"}, options.lossless, error);
    getStringField(values, {"avifChroma"}, options.chroma, error);
    getStringField(values, {"avifGrid"}, options.grid, error);
    std::string avifValue;
    if (getStringField(values, {"avifGridPolicy"}, avifValue, error))
    {
        if (avifValue == "auto")
        {
            options.gridPolicy = AvifGridPolicy::Auto;
        }
        else if (avifValue == "material")
        {
            options.gridPolicy = AvifGridPolicy::Material;
        }
        else if (avifValue == "large")
        {
            options.gridPolicy = AvifGridPolicy::Large;
        }
        else
        {
            error.field = "avifGridPolicy";
            error = "AVIF Grid policy must be auto, material or large";
            return false;
        }
    }
    if (getStringField(values, {"avifDedup"}, avifValue, error))
    {
        if (avifValue != "on" && avifValue != "off")
        {
            error.field = "avifDedup";
            error = "AVIF dedup must be on or off";
            return false;
        }
        options.deduplicate = avifValue == "on";
    }
    getStringField(values, {"avifCodec"}, options.codec, error);
    getStringField(values, {"avifRange"}, options.range, error);
    getStringField(values, {"avifMatrix"}, options.matrix, error);
    if (getIntField(values, {"avifTileWidth"}, intValue, error))
    {
        if (!requireIntBetween("avifTileWidth", intValue, 0, 8192, error))
        {
            return false;
        }
        options.tileWidth = intValue;
    }
    if (getIntField(values, {"avifTileHeight"}, intValue, error))
    {
        if (!requireIntBetween("avifTileHeight", intValue, 0, 8192, error))
        {
            return false;
        }
        options.tileHeight = intValue;
    }
    if (getIntField(values, {"avifWorkers"}, intValue, error))
    {
        if (!requireIntBetween("avifWorkers", intValue, 0, 256, error))
        {
            return false;
        }
        options.workers = intValue;
    }
    if (getIntField(values, {"avifThreadsPerWorker"}, intValue, error))
    {
        if (!requireIntBetween("avifThreadsPerWorker", intValue, 0, 256, error))
        {
            return false;
        }
        options.threadsPerWorker = intValue;
    }
    if (getIntField(values, {"avifTileRowsLog2"}, intValue, error))
    {
        if (!requireIntBetween("avifTileRowsLog2", intValue, 0, 6, error))
        {
            return false;
        }
        options.tileRowsLog2 = intValue;
    }
    if (getIntField(values, {"avifTileColsLog2"}, intValue, error))
    {
        if (!requireIntBetween("avifTileColsLog2", intValue, 0, 6, error))
        {
            return false;
        }
        options.tileColsLog2 = intValue;
    }
    if (getIntField(values, {"avifMemoryMiB"}, intValue, error))
    {
        if (!requireIntBetween("avifMemoryMiB", intValue, 0, 2147483647, error))
        {
            return false;
        }
        options.memoryMiB = intValue;
    }
    return error.empty();
}

bool parseMosaicRequestJson(const std::string &body, MosaicRequest &request, RequestError &error)
{
    json values;
    if (!parseJsonObject(body, values, error))
    {
        return false;
    }

    std::string text;
    int intValue = 0;
    double doubleValue = 0.0;
    bool boolValue = false;
    if (!validateFields(values, ApiOperation::Mosaic, error))
    {
        return false;
    }

    if (getStringField(values, keysFor("inputPath"), text, error))
    {
        request.inputPath = text;
    }
    if (getStringField(values, keysFor("dbPath"), text, error))
    {
        request.dbPath = text;
    }
    if (getStringField(values, keysFor("outputPath"), text, error))
    {
        request.outputPath = text;
    }

    auto &cfg = request.config;
    if (getIntField(values, keysFor("tileW"), intValue, error))
    {
        if (!requireIntAtLeast("tileW", intValue, 4, error))
        {
            return false;
        }
        cfg.tileW = intValue;
    }
    if (getIntField(values, keysFor("tileH"), intValue, error))
    {
        if (!requireIntAtLeast("tileH", intValue, 4, error))
        {
            return false;
        }
        cfg.tileH = intValue;
    }
    if (getStringField(values, keysFor("targetSize"), text, error))
    {
        if (values.contains("outW") || values.contains("outH"))
        {
            error.field = "targetSize";
            error = "targetSize cannot be combined with outW or outH";
            return false;
        }
        if (!parseTargetSize(text, cfg.outW, cfg.outH, cfg.targetPercentMilli))
        {
            error.field = "targetSize";
            error = "targetSize (--target-size) requires positive WxH with at most one auto axis, "
                    "or a positive percentage with up to three decimal places";
            return false;
        }
    }
    if (getIntField(values, keysFor("outW"), intValue, error))
    {
        if (!requireIntAtLeast("outW", intValue, 0, error))
        {
            return false;
        }
        cfg.outW = intValue;
    }
    if (getIntField(values, keysFor("outH"), intValue, error))
    {
        if (!requireIntAtLeast("outH", intValue, 0, error))
        {
            return false;
        }
        cfg.outH = intValue;
    }
    if (getIntField(values, keysFor("nativeTileW"), intValue, error))
    {
        if (!requireIntAtLeast("nativeTileW", intValue, 1, error))
        {
            return false;
        }
        cfg.nativeTileW = intValue;
        cfg.outputTileExplicit = true;
    }
    if (getIntField(values, keysFor("nativeTileH"), intValue, error))
    {
        if (!requireIntAtLeast("nativeTileH", intValue, 1, error))
        {
            return false;
        }
        cfg.nativeTileH = intValue;
        cfg.outputTileExplicit = true;
    }
    if (getIntField(values, keysFor("candidates"), intValue, error))
    {
        if (!requireIntAtLeast("candidates", intValue, 10, error))
        {
            return false;
        }
        cfg.candidates = intValue;
    }
    if (getIntField(values, keysFor("topNRandom"), intValue, error))
    {
        if (!requireIntAtLeast("topNRandom", intValue, 1, error))
        {
            return false;
        }
        cfg.topNRandom = intValue;
    }
    if (getIntField(values, keysFor("neighborWindow"), intValue, error))
    {
        if (!requireIntAtLeast("neighborWindow", intValue, 0, error))
        {
            return false;
        }
        cfg.neighborWindow = intValue;
    }
    if (getIntField(values, keysFor("quality"), intValue, error))
    {
        if (!requireIntBetween("quality", intValue, 1, 100, error))
        {
            return false;
        }
        cfg.jpegQuality = intValue;
    }
    if (getIntField(values, keysFor("jxlEffort"), intValue, error))
    {
        if (!requireIntBetween("jxlEffort", intValue, 1, 10, error))
        {
            return false;
        }
        cfg.jxlEffort = intValue;
    }
    if (!readAvifOptions(values, cfg.avif, error))
    {
        return false;
    }
    if (getIntField(values, keysFor("pngLevel"), intValue, error))
    {
        if (!requireIntBetween("pngLevel", intValue, 1, 9, error))
        {
            return false;
        }
        cfg.pngCompressionLevel = intValue;
    }

    if (getDoubleField(values, keysFor("lRange"), doubleValue, error))
    {
        if (!requireDoubleAtLeast("lRange", doubleValue, 0.0, error))
        {
            return false;
        }
        cfg.lRange = doubleValue;
    }
    if (getDoubleField(values, keysFor("usePenalty"), doubleValue, error))
    {
        cfg.usePenalty = doubleValue;
    }
    if (getDoubleField(values, keysFor("labWeight"), doubleValue, error))
    {
        cfg.labWeight = doubleValue;
    }
    if (getDoubleField(values, keysFor("gridWeight"), doubleValue, error))
    {
        cfg.gridWeight = doubleValue;
    }
    if (getDoubleField(values, keysFor("tinyWeight"), doubleValue, error))
    {
        cfg.tinyWeight = doubleValue;
    }
    if (getDoubleField(values, keysFor("edgeWeight"), doubleValue, error))
    {
        cfg.edgeWeight = doubleValue;
    }
    if (getDoubleField(values, keysFor("lbpWeight"), doubleValue, error))
    {
        cfg.lbpWeight = doubleValue;
    }
    if (getDoubleField(values, keysFor("neighborPenalty"), doubleValue, error))
    {
        if (!requireDoubleAtLeast("neighborPenalty", doubleValue, 0.0, error))
        {
            return false;
        }
        cfg.neighborPenalty = doubleValue;
    }
    if (getDoubleField(values, keysFor("overlayStrength"), doubleValue, error))
    {
        if (!requireDoubleBetween("overlayStrength", doubleValue, 0.0, 1.0, error))
        {
            return false;
        }
        cfg.overlayStrength = doubleValue;
    }

    if (getStringField(values, keysFor("format"), text, error))
    {
        if (!text.empty())
        {
            cfg.outputFormat = text;
            cfg.formatExplicit = true;
        }
    }
    if (getStringField(values, keysFor("writeMode"), text, error))
    {
        if (text == "auto" || text == "stream" || text == "batch")
        {
            cfg.writeMode = text;
        }
        else
        {
            error.field = "writeMode";
            error = "writeMode must be auto, stream, or batch";
            return false;
        }
    }


    if (getBoolField(values, keysFor("generatePreview"), boolValue, error))
    {
        cfg.generatePreview = boolValue;
    }
    if (getBoolField(values, keysFor("useGpu"), boolValue, error))
    {
        cfg.useGpu = boolValue;
    }

    if (getBoolField(values, keysFor("tiled"), boolValue, error))
    {
        cfg.outputMode = boolValue ? OutputMode::Tiles : OutputMode::Image;
    }
    if (getBoolField(values, keysFor("deepZoom"), boolValue, error))
    {
        if (boolValue)
        {
            cfg.outputMode = OutputMode::DeepZoom;
        }
    }
    try
    {
        if (getStringField(values, {"outputMode"}, text, error))
        {
            cfg.outputMode = parseOutputMode(text);
            if ((values.value("tiled", false) && cfg.outputMode != OutputMode::Tiles &&
                 cfg.outputMode != OutputMode::DeepZoom) ||
                (values.value("deepZoom", false) && cfg.outputMode != OutputMode::DeepZoom))
            {
                throw std::invalid_argument("outputMode conflicts with legacy tiled/deepZoom flags");
            }
            request.directoryOutput = cfg.outputMode != OutputMode::Image;
            request.atomicOutput = true;
        }
        if (getStringField(values, {"backend"}, text, error))
        {
            cfg.backend = parseBackend(text);
            if (cfg.backend != BackendPolicy::Auto && cfg.backend != BackendPolicy::Cpu && !cfg.useGpu)
            {
                throw std::invalid_argument("explicit GPU backend conflicts with useGpu false");
            }
        }
        if (getStringField(values, {"device"}, text, error))
        {
            cfg.device = text;
        }
        if (getStringField(values, {"scoreMode"}, text, error))
        {
            cfg.scoreMode = parseScoreMode(text);
        }
        if (getIntField(values, {"threads"}, intValue, error))
        {
            cfg.threads = intValue;
        }
        if (values.contains("seed"))
        {
            if ((!values["seed"].is_number_unsigned() && !values["seed"].is_number_integer()) ||
                values["seed"].get<double>() < 0 || values["seed"].get<double>() > 4294967295.0)
            {
                throw std::invalid_argument("seed must be an unsigned 32-bit integer");
            }
            cfg.seed = values["seed"].get<uint32_t>();
        }
        if (getBoolField(values, {"overwrite"}, boolValue, error))
        {
            request.overwrite = boolValue;
        }
    }
    catch (const std::exception &exception)
    {
        error = exception.what();
        return false;
    }
    if (getBoolField(values, keysFor("adaptiveWeights"), boolValue, error))
    {
        cfg.adaptiveWeights = boolValue;
    }
    if (getBoolField(values, keysFor("analyze"), boolValue, error))
    {
        cfg.analyze = boolValue;
    }
    if (getBoolField(values, keysFor("benchmark"), boolValue, error))
    {
        cfg.benchmark = boolValue;
    }
    if (getBoolField(values, keysFor("resourceMonitor"), boolValue, error))
    {
        request.resourceMonitor = boolValue;
    }
    if (values.contains("outputMode") && cfg.outputMode == OutputMode::Html)
    {
        for (const auto &key : {"quality", "jxlEffort", "pngLevel", "format", "writeMode", "generatePreview"})
        {
            if (values.contains(key))
            {
                error = std::string(key) + " is incompatible with HTML";
                return false;
            }
        }
    }
    if (values.contains("outputMode") && (cfg.outputMode == OutputMode::Tiles || cfg.outputMode == OutputMode::DeepZoom))
    {
        if ((cfg.formatExplicit && detail::normalizeOutputFormat(cfg.outputFormat) != "jpg") ||
            values.contains("jxlEffort") || values.contains("pngLevel") || values.contains("writeMode") ||
            values.contains("generatePreview"))
        {
            error = "tiles/deepzoom encode JPEG and do not support the selected encoding options";
            return false;
        }
    }
    for (const auto *key : {"avifQuality", "avifSpeed", "avifDepth", "avifLossless", "avifChroma", "avifGrid", "avifGridPolicy", "avifDedup", "avifCodec", "avifRange", "avifMatrix", "avifTileWidth", "avifTileHeight", "avifWorkers", "avifThreadsPerWorker", "avifTileRowsLog2", "avifTileColsLog2", "avifMemoryMiB"})
    {
        if (values.contains(key) && (cfg.outputMode != OutputMode::Image ||
            (cfg.formatExplicit && detail::normalizeOutputFormat(cfg.outputFormat) != "avif")))
        {
            error.field = key;
            error = "AVIF options require AVIF image output";
            return false;
        }
    }
    return error.empty() && validateMosaicRequest(request, error.message, &error.field);
}

bool parseBuildRequestJson(const std::string &body, BuildRequest &request, RequestError &error)
{
    json values;
    if (!parseJsonObject(body, values, error))
    {
        return false;
    }

    std::string text;
    int intValue = 0;
    bool boolValue = false;
    if (!validateFields(values, ApiOperation::SubmitBuildJob, error))
    {
        return false;
    }

    if (getStringField(values, keysFor("inputDir"), text, error))
    {
        request.inputDir = text;
    }
    if (getStringField(values, keysFor("outputDir"), text, error))
    {
        request.outputDir = text;
    }
    if (getStringField(values, keysFor("dbPath"), text, error))
    {
        request.dbPath = text;
    }

    if (getIntField(values, keysFor("threads"), intValue, error))
    {
        if (!requireIntAtLeast("threads", intValue, 0, error))
        {
            return false;
        }
        request.threads = intValue;
    }
    if (getIntField(values, keysFor("normalizeWidth"), intValue, error))
    {
        if (!requireIntAtLeast("normalizeWidth", intValue, 1, error))
        {
            return false;
        }
        request.normalizeWidth = intValue;
    }
    if (getIntField(values, keysFor("normalizeHeight"), intValue, error))
    {
        if (!requireIntAtLeast("normalizeHeight", intValue, 1, error))
        {
            return false;
        }
        request.normalizeHeight = intValue;
    }

    if (getBoolField(values, keysFor("appendMode"), boolValue, error))
    {
        request.appendMode = boolValue;
    }
    if (getBoolField(values, keysFor("normalizeOnly"), boolValue, error))
    {
        request.normalizeOnly = boolValue;
    }
    if (values.contains("cropMode") && error.empty())
    {
        const auto &value = values.at("cropMode");
        const auto crop = value.is_string() ? parseCropMode(value.get<std::string>()) : std::nullopt;
        if (!crop)
        {
            error.field = "cropMode";
            error = "cropMode must be center, smart-real or smart-anime";
            return false;
        }
        request.cropMode = *crop;
    }
    if (values.contains("cropDevice") && error.empty())
    {
        const auto &value = values.at("cropDevice");
        const auto device = value.is_string() ? parseCropDevice(value.get<std::string>()) : std::nullopt;
        if (!device)
        {
            error.field = "cropDevice";
            error = "cropDevice must be auto, cpu, cuda, vulkan or cuda+vulkan";
            return false;
        }
        request.cropDevice = *device;
    }
    if (values.contains("cudaSessions") && error.empty())
    {
        const auto &value = values.at("cudaSessions");
        if (value == "auto")
        {
            request.cudaSessions = 0;
        }
        else if (value.is_number_integer() && value >= 1 && value <= detail::kCudaCropMaxSessions)
        {
            request.cudaSessions = value.get<int>();
        }
        else
        {
            error.field = "cudaSessions";
            error = "cudaSessions must be auto or an integer in [1, 8]";
            return false;
        }
    }
    if (getBoolField(values, keysFor("cudaRetune"), boolValue, error))
    {
        request.cudaRetune = boolValue;
    }
    if (request.normalizeOnly && error.empty())
    {
        for (const auto *key : {"jpgQuality", "webpQuality", "pngLevel"})
        {
            if (values.contains(key))
            {
                error.field = key;
                error = std::string(key) + " is only available for library build or add";
                return false;
            }
        }
    }
    if (getIntField(values, {"jpgQuality"}, intValue, error))
    {
        request.encoding.jpgQuality = intValue;
    }
    if (getIntField(values, {"webpQuality"}, intValue, error))
    {
        request.encoding.webpQuality = intValue;
    }
    if (getIntField(values, {"pngLevel"}, intValue, error))
    {
        request.encoding.pngLevel = intValue;
    }
    if (getBoolField(values, keysFor("forceMode"), boolValue, error))
    {
        request.forceMode = boolValue;
    }
    if (getBoolField(values, keysFor("recursive"), boolValue, error))
    {
        request.recursive = boolValue;
    }
    if (getBoolField(values, keysFor("resourceMonitor"), boolValue, error))
    {
        request.resourceMonitor = boolValue;
    }
    if (getBoolField(values, keysFor("benchmark"), boolValue, error))
    {
        request.benchmark = boolValue;
    }

    request.allowPrompt = false;
    if (getStringField(values, {"backend"}, text, error))
    {
        try
        {
            request.backend = parseBackend(text);
        }
        catch (const std::exception &exception)
        {
            error = exception.what();
            return false;
        }
    }
    if (getStringField(values, {"device"}, text, error))
    {
        request.device = text;
    }
    return error.empty() && validateBuildRequest(request, error.message, &error.field);
}

bool applyDatabaseRequestJson(const std::string &body, DatabaseRequest &request, RequestError &error,
                              ApiOperation operation)
{
    json values;
    if (!parseJsonObject(body, values, error))
    {
        return false;
    }

    std::string text;
    if (!validateFields(values, operation, error))
    {
        return false;
    }
    if (getStringField(values, keysFor("dbPath"), text, error))
    {
        request.dbPath = text;
    }
    bool deep = false;
    if (getBoolField(values, {"deep"}, deep, error))
    {
        request.deep = deep;
    }
    getBoolField(values, {"dimensionsOnly"}, request.dimensionsOnly, error);
    getIntField(values, {"neutralChroma"}, request.neutralChroma, error);
    return error.empty() && requireIntBetween("neutralChroma", request.neutralChroma,
        ColorDistribution::minNeutralChroma, ColorDistribution::chromaLimits[0], error);
}

bool applyDatabaseUsageRequestJson(const std::string &body, DatabaseUsageRequest &request, RequestError &error)
{
    json values;
    if (!parseJsonObject(body, values, error))
    {
        return false;
    }

    std::string text;
    int intValue = 0;
    bool boolValue = false;
    if (!validateFields(values, ApiOperation::DatabaseUsage, error))
    {
        return false;
    }
    if (getStringField(values, keysFor("dbPath"), text, error))
    {
        request.dbPath = text;
    }
    if (getIntField(values, keysFor("limit"), intValue, error))
    {
        if (!requireIntAtLeast("limit", intValue, 0, error))
        {
            return false;
        }
        request.limit = intValue;
    }
    if (getBoolField(values, keysFor("showUnused"), boolValue, error))
    {
        request.showUnused = boolValue;
    }
    if (getStringField(values, {"sort"}, text, error))
    {
        if (text != "targets" && text != "tiles")
        {
            error = "sort must be targets or tiles";
            return false;
        }
        request.sortByTiles = text == "tiles";
    }
    return error.empty();
}

bool applyDatabaseUsageExportRequestJson(const std::string &body, DatabaseUsageExportRequest &request,
                                         RequestError &error)
{
    json values;
    if (!parseJsonObject(body, values, error))
    {
        return false;
    }

    std::string text;
    bool boolValue = false;
    if (!validateFields(values, ApiOperation::DatabaseUsageExport, error))
    {
        return false;
    }
    if (getStringField(values, keysFor("dbPath"), text, error))
    {
        request.dbPath = text;
    }
    if (getStringField(values, keysFor("outputDir"), text, error))
    {
        request.outputDir = text;
    }
    if (getBoolField(values, keysFor("confirm"), boolValue, error))
    {
        request.confirm = boolValue;
    }
    if (getStringField(values, {"selection"}, text, error))
    {
        if (text != "used" && text != "unused" && text != "all")
        {
            error = "selection must be used, unused or all";
            return false;
        }
        request.selection = text;
    }
    return error.empty();
}

bool applyDatabasePurgeRequestJson(const std::string &body, DatabasePurgeRequest &request, RequestError &error)
{
    json values;
    if (!parseJsonObject(body, values, error))
    {
        return false;
    }

    std::string text;
    bool boolValue = false;
    if (!validateFields(values, ApiOperation::DatabasePurge, error))
    {
        return false;
    }
    if (getStringField(values, keysFor("dbPath"), text, error))
    {
        request.dbPath = text;
    }
    if (getBoolField(values, keysFor("dryRun"), boolValue, error))
    {
        request.dryRun = boolValue;
    }
    if (getBoolField(values, keysFor("confirm"), boolValue, error))
    {
        request.confirm = boolValue;
    }
    return error.empty();
}

bool applyInspectRequestJson(const std::string &body, InspectRequest &request, RequestError &error)
{
    json values;
    if (!parseJsonObject(body, values, error))
    {
        return false;
    }

    std::string text;
    if (!validateFields(values, ApiOperation::Inspect, error))
    {
        return false;
    }
    if (getStringField(values, keysFor("imagePath"), text, error))
    {
        request.imagePath = text;
    }
    if (getStringField(values, keysFor("dbPath"), text, error))
    {
        request.dbPath = text;
    }
    return error.empty();
}

bool parseDatabaseRequestApi(const ApiQueryParams &query, const std::string &body, DatabaseRequest &request,
                             RequestError &error, ApiOperation operation)
{
    if (!validateQuery(query, body, operation, error))
    {
        return false;
    }
    std::string text;
    if (getQueryField(query, "dbPath", text))
    {
        request.dbPath = text;
    }
    bool deep = false;
    if (getQueryBool(query, "deep", false, deep, error))
    {
        request.deep = deep;
    }
    getQueryBool(query, "dimensionsOnly", false, request.dimensionsOnly, error);
    getQueryInt(query, "neutralChroma", request.neutralChroma, error);
    return applyDatabaseRequestJson(body, request, error, operation);
}

bool parseDatabaseUsageRequestApi(const ApiQueryParams &query, const std::string &body, DatabaseUsageRequest &request,
                                  RequestError &error)
{
    if (!validateQuery(query, body, ApiOperation::DatabaseUsage, error))
    {
        return false;
    }
    std::string text;
    int intValue = 0;
    bool boolValue = false;
    if (getQueryField(query, "dbPath", text))
    {
        request.dbPath = text;
    }
    if (getQueryInt(query, "limit", intValue, error))
    {
        if (!requireIntAtLeast("limit", intValue, 0, error))
        {
            return false;
        }
        request.limit = intValue;
    }
    if (!error.empty())
    {
        return false;
    }
    if (getQueryBool(query, "showUnused", false, boolValue, error))
    {
        request.showUnused = boolValue;
    }
    if (!error.empty())
    {
        return false;
    }
    if (getQueryField(query, "sort", text))
    {
        if (text != "targets" && text != "tiles")
        {
            error = "sort must be targets or tiles";
            return false;
        }
        request.sortByTiles = text == "tiles";
    }
    return applyDatabaseUsageRequestJson(body, request, error);
}

bool parseDatabaseUsageExportRequestApi(const ApiQueryParams &query, const std::string &body,
                                        DatabaseUsageExportRequest &request, RequestError &error)
{
    if (!validateQuery(query, body, ApiOperation::DatabaseUsageExport, error))
    {
        return false;
    }
    std::string text;
    bool boolValue = false;
    if (getQueryField(query, "dbPath", text))
    {
        request.dbPath = text;
    }
    if (getQueryField(query, "outputDir", text))
    {
        request.outputDir = text;
    }
    if (getQueryBool(query, "confirm", false, boolValue, error))
    {
        request.confirm = boolValue;
    }
    if (!error.empty())
    {
        return false;
    }
    if (getQueryField(query, "selection", text))
    {
        if (text != "used" && text != "unused" && text != "all")
        {
            error = "selection must be used, unused or all";
            return false;
        }
        request.selection = text;
    }
    return applyDatabaseUsageExportRequestJson(body, request, error);
}

bool parseDatabasePurgeRequestApi(const ApiQueryParams &query, const std::string &body, DatabasePurgeRequest &request,
                                  RequestError &error)
{
    if (!validateQuery(query, body, ApiOperation::DatabasePurge, error))
    {
        return false;
    }
    std::string text;
    bool boolValue = false;
    if (getQueryField(query, "dbPath", text))
    {
        request.dbPath = text;
    }
    if (getQueryBool(query, "dryRun", true, boolValue, error))
    {
        request.dryRun = boolValue;
    }
    if (!error.empty())
    {
        return false;
    }
    if (getQueryBool(query, "confirm", false, boolValue, error))
    {
        request.confirm = boolValue;
    }
    if (!error.empty())
    {
        return false;
    }
    return applyDatabasePurgeRequestJson(body, request, error);
}

bool parseInspectRequestApi(const ApiQueryParams &query, const std::string &body, InspectRequest &request,
                            RequestError &error)
{
    if (!validateQuery(query, body, ApiOperation::Inspect, error))
    {
        return false;
    }
    std::string text;
    if (getQueryField(query, "imagePath", text))
    {
        request.imagePath = text;
    }
    if (getQueryField(query, "dbPath", text))
    {
        request.dbPath = text;
    }
    return applyInspectRequestJson(body, request, error);
}

bool parseMosaicRequestJson(const std::string &body, MosaicRequest &request, std::string &error)
{
    RequestError detail;
    const bool ok = parseMosaicRequestJson(body, request, detail);
    error = detail.message;
    return ok;
}

bool parseBuildRequestJson(const std::string &body, BuildRequest &request, std::string &error)
{
    RequestError detail;
    const bool ok = parseBuildRequestJson(body, request, detail);
    error = detail.message;
    return ok;
}

bool applyDatabaseRequestJson(const std::string &body, DatabaseRequest &request, std::string &error)
{
    RequestError detail;
    const bool ok = applyDatabaseRequestJson(body, request, detail);
    error = detail.message;
    return ok;
}

bool applyDatabaseUsageRequestJson(const std::string &body, DatabaseUsageRequest &request, std::string &error)
{
    RequestError detail;
    const bool ok = applyDatabaseUsageRequestJson(body, request, detail);
    error = detail.message;
    return ok;
}

bool applyDatabaseUsageExportRequestJson(const std::string &body, DatabaseUsageExportRequest &request,
                                         std::string &error)
{
    RequestError detail;
    const bool ok = applyDatabaseUsageExportRequestJson(body, request, detail);
    error = detail.message;
    return ok;
}

bool applyDatabasePurgeRequestJson(const std::string &body, DatabasePurgeRequest &request, std::string &error)
{
    RequestError detail;
    const bool ok = applyDatabasePurgeRequestJson(body, request, detail);
    error = detail.message;
    return ok;
}

bool applyInspectRequestJson(const std::string &body, InspectRequest &request, std::string &error)
{
    RequestError detail;
    const bool ok = applyInspectRequestJson(body, request, detail);
    error = detail.message;
    return ok;
}

bool parseDatabaseRequestApi(const ApiQueryParams &query, const std::string &body, DatabaseRequest &request,
                             std::string &error)
{
    RequestError detail;
    const bool ok = parseDatabaseRequestApi(query, body, request, detail);
    error = detail.message;
    return ok;
}

bool parseDatabaseUsageRequestApi(const ApiQueryParams &query, const std::string &body, DatabaseUsageRequest &request,
                                  std::string &error)
{
    RequestError detail;
    const bool ok = parseDatabaseUsageRequestApi(query, body, request, detail);
    error = detail.message;
    return ok;
}

bool parseDatabaseUsageExportRequestApi(const ApiQueryParams &query, const std::string &body,
                                        DatabaseUsageExportRequest &request, std::string &error)
{
    RequestError detail;
    const bool ok = parseDatabaseUsageExportRequestApi(query, body, request, detail);
    error = detail.message;
    return ok;
}

bool parseDatabasePurgeRequestApi(const ApiQueryParams &query, const std::string &body, DatabasePurgeRequest &request,
                                  std::string &error)
{
    RequestError detail;
    const bool ok = parseDatabasePurgeRequestApi(query, body, request, detail);
    error = detail.message;
    return ok;
}

bool parseInspectRequestApi(const ApiQueryParams &query, const std::string &body, InspectRequest &request,
                            std::string &error)
{
    RequestError detail;
    const bool ok = parseInspectRequestApi(query, body, request, detail);
    error = detail.message;
    return ok;
}

} // namespace mosaicraft
