#include "ApiRequestParser.h"
#include "ApiRequestFields.h"
#include "core/runtime/NumericParsing.h"
#include "core/app/RequestValidation.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

namespace mosaicraft
{
using namespace api_fields;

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
    if (getIntField(values, {"avifGridMaxBlocks"}, intValue, error))
    {
        if (!requireIntBetween("avifGridMaxBlocks", intValue, 0, maxAvifGridBlocks, error))
        {
            return false;
        }
        options.maxBlocks = intValue;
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
    if (!error.empty() || !validateMosaicRequest(request, error.message, &error.field))
    {
        return false;
    }
    // 先解析显式格式或后缀，再检查原请求。即使显式值等于默认值，也不能静默忽略。
    if (cfg.outputMode != OutputMode::Image || cfg.outputFormat != "avif")
    {
        for (const auto *key : avifOptionFields)
        {
            if (values.contains(key))
            {
                error.field = key;
                error = "AVIF options require AVIF image output";
                return false;
            }
        }
    }
    return true;
}
} // namespace mosaicraft
