#include "ApiJson.h"
#include "core/runtime/NumericParsing.h"

#include <utility>

namespace mosaicraft
{
nlohmann::json mosaicRequestToJson(const MosaicRequest &request)
{
    const auto &cfg = request.config;
    nlohmann::json value = {
        {"inputPath", request.inputPath}, {"dbPath", request.dbPath}, {"outputPath", request.outputPath}};
    value["tileW"] = cfg.tileW;
    value["tileH"] = cfg.tileH;
    value["candidates"] = cfg.candidates;
    value["lRange"] = cfg.lRange;
    value["usePenalty"] = cfg.usePenalty;
    if (cfg.targetPercentMilli > 0)
    {
        value["targetSize"] = formatTargetPercent(cfg.targetPercentMilli);
    }
    else
    {
        value["outW"] = cfg.outW;
        value["outH"] = cfg.outH;
    }
    if (cfg.outputTileExplicit)
    {
        value["nativeTileW"] = cfg.nativeTileW;
        value["nativeTileH"] = cfg.nativeTileH;
    }
    value["labWeight"] = cfg.labWeight;
    value["gridWeight"] = cfg.gridWeight;
    value["tinyWeight"] = cfg.tinyWeight;
    value["edgeWeight"] = cfg.edgeWeight;
    value["lbpWeight"] = cfg.lbpWeight;
    value["neighborWindow"] = cfg.neighborWindow;
    value["neighborPenalty"] = cfg.neighborPenalty;
    value["topNRandom"] = cfg.topNRandom;
    value["useGpu"] = cfg.useGpu;
    value["backend"] = backendName(cfg.backend);
    value["device"] = cfg.device;
    value["scoreMode"] = scoreModeName(cfg.scoreMode);
    value["threads"] = cfg.threads;
    if (request.atomicOutput)
    {
        value["outputMode"] = outputModeName(cfg.outputMode);
        value["overwrite"] = request.overwrite;
    }
    if (cfg.seed)
    {
        value["seed"] = *cfg.seed;
    }
    value["deepZoom"] = cfg.outputMode == OutputMode::DeepZoom;
    value["generatePreview"] = cfg.generatePreview;
    value["overlayStrength"] = cfg.overlayStrength;
    value["benchmark"] = cfg.benchmark;
    value["resourceMonitor"] = request.resourceMonitor;
    value["adaptiveWeights"] = cfg.adaptiveWeights;
    value["analyze"] = cfg.analyze;
    value["pngLevel"] = cfg.pngCompressionLevel;
    value["writeMode"] = cfg.writeMode;
    writeAvifOptions(value, cfg.avif);
    if (cfg.jpegQuality)
    {
        value["quality"] = *cfg.jpegQuality;
    }
    if (cfg.outputMode == OutputMode::Image)
    {
        value["jxlEffort"] = cfg.jxlEffort;
    }
    value["tiled"] = cfg.outputMode == OutputMode::Tiles || cfg.outputMode == OutputMode::DeepZoom;
    if (cfg.formatExplicit)
    {
        value["format"] = cfg.outputFormat;
    }
    if (cfg.outputMode == OutputMode::Html)
    {
        for (const auto &key : {"quality", "pngLevel", "writeMode", "generatePreview"})
        {
            value.erase(key);
        }
    }
    else if (request.atomicOutput && cfg.outputMode != OutputMode::Image)
    {
        for (const auto &key : {"pngLevel", "writeMode", "generatePreview"})
        {
            value.erase(key);
        }
    }
    return value;
}

void writeAvifOptions(nlohmann::json &value, const AvifEncodingOptions &options)
{
    const AvifEncodingOptions defaults;
    if (options.quality != defaults.quality)
    {
        value["avifQuality"] = options.quality;
    }
    if (options.speed != defaults.speed)
    {
        value["avifSpeed"] = options.speed;
    }
    if (options.depth != defaults.depth)
    {
        value["avifDepth"] = options.depth;
    }
    if (options.lossless != defaults.lossless)
    {
        value["avifLossless"] = options.lossless;
    }
    if (options.chroma != defaults.chroma)
    {
        value["avifChroma"] = options.chroma;
    }
    if (options.grid != defaults.grid)
    {
        value["avifGrid"] = options.grid;
    }
    if (options.gridPolicy != defaults.gridPolicy)
    {
        value["avifGridPolicy"] = std::string(avifGridPolicyName(options.gridPolicy));
    }
    if (options.maxBlocks)
    {
        value["avifGridMaxBlocks"] = options.maxBlocks;
    }
    if (options.deduplicate != defaults.deduplicate)
    {
        value["avifDedup"] = "off";
    }
    if (options.codec != defaults.codec)
    {
        value["avifCodec"] = options.codec;
    }
    if (options.range != defaults.range)
    {
        value["avifRange"] = options.range;
    }
    if (options.matrix != defaults.matrix)
    {
        value["avifMatrix"] = options.matrix;
    }
    if (options.tileWidth != defaults.tileWidth)
    {
        value["avifTileWidth"] = options.tileWidth;
    }
    if (options.tileHeight != defaults.tileHeight)
    {
        value["avifTileHeight"] = options.tileHeight;
    }
    if (options.workers != defaults.workers)
    {
        value["avifWorkers"] = options.workers;
    }
    if (options.threadsPerWorker != defaults.threadsPerWorker)
    {
        value["avifThreadsPerWorker"] = options.threadsPerWorker;
    }
    if (options.tileRowsLog2 != defaults.tileRowsLog2)
    {
        value["avifTileRowsLog2"] = options.tileRowsLog2;
    }
    if (options.tileColsLog2 != defaults.tileColsLog2)
    {
        value["avifTileColsLog2"] = options.tileColsLog2;
    }
    if (options.memoryMiB != defaults.memoryMiB)
    {
        value["avifMemoryMiB"] = options.memoryMiB;
    }
}

nlohmann::json projectRequestToJson(const ProjectRequest &request)
{
    const auto &cfg = request.config;
    nlohmann::json value{{"projectPath", request.projectPath},
                         {"outputPath", request.outputPath},
                         {"outputMode", outputModeName(cfg.outputMode)},
                         {"threads", cfg.threads},
                         {"deep", request.deep},
                         {"overwrite", request.overwrite},
                         {"resourceMonitor", request.resourceMonitor},
                         {"benchmark", cfg.benchmark}};
    if (request.outputTileExplicit)
    {
        value["nativeTileW"] = cfg.nativeTileW;
        value["nativeTileH"] = cfg.nativeTileH;
    }
    if (request.blendExplicit)
    {
        value["overlayStrength"] = cfg.overlayStrength;
    }
    if (cfg.outputMode != OutputMode::Html)
    {
        if (cfg.jpegQuality)
        {
            value["quality"] = *cfg.jpegQuality;
        }
        if (cfg.formatExplicit)
        {
            value["format"] = cfg.outputFormat;
        }
        if (cfg.outputMode == OutputMode::Image)
        {
            value["jxlEffort"] = cfg.jxlEffort;
            value["pngLevel"] = cfg.pngCompressionLevel;
            value["writeMode"] = cfg.writeMode;
            writeAvifOptions(value, cfg.avif);
            value["generatePreview"] = cfg.generatePreview;
        }
    }
    return value;
}

nlohmann::json buildRequestToJson(const BuildRequest &request)
{
    nlohmann::json value = {{"inputDir", request.inputDir},
                            {"outputDir", request.outputDir},
                            {"dbPath", request.dbPath},
                            {"threads", request.threads},
                            {"backend", backendName(request.backend)},
                            {"device", request.device},
                            {"appendMode", request.appendMode},
                            {"normalizeOnly", request.normalizeOnly},
                            {"forceMode", request.forceMode},
                            {"recursive", request.recursive},
                            {"normalizeWidth", request.normalizeWidth},
                            {"normalizeHeight", request.normalizeHeight},
                            {"resourceMonitor", request.resourceMonitor},
                            {"benchmark", request.benchmark}};
    if (request.normalizeOnly || request.cropMode != CropMode::Center)
    {
        value["cropMode"] = cropModeName(request.cropMode);
        if (request.cropMode != CropMode::Center)
        {
            value["cropDevice"] = cropDeviceName(request.cropDevice.value_or(CropDevice::Auto));
        }
    }
    if (!request.normalizeOnly)
    {
        value["jpgQuality"] = request.encoding.jpgQuality;
        value["pngLevel"] = request.encoding.pngLevel;
        if (request.encoding.webpQuality)
        {
            value["webpQuality"] = *request.encoding.webpQuality;
        }
    }
    if (request.cudaSessions)
    {
        value["cudaSessions"] = *request.cudaSessions ? nlohmann::json(*request.cudaSessions) : nlohmann::json("auto");
    }
    if (request.cudaRetune)
    {
        value["cudaRetune"] = true;
    }
    return value;
}
} // namespace mosaicraft
