#include "ProjectService.h"
#include "ProjectManifest.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/runtime/WorkerPool.h"
#include "core/mosaic/MosaicPlanning.h"
#include "core/mosaic/analysis/MosaicMetrics.h"
#include "core/output/OutputPublication.h"
#include "core/output/OutputPlan.h"
#include "core/runtime/HostMemory.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "core/image/ImageCache.h"
#include "core/app/RequestValidation.h"
#include "core/output/TileCompositor.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <mutex>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace mosaicraft
{
using namespace project_detail;

json ProjectService::info(const std::string &input) const
{
    const auto project = loadProject(input);
    const auto &manifest = project.manifest;
    uint64_t bytes = fs::file_size(project.root / "project.json");
    for (const auto &resource : manifest["resources"])
    {
        bytes += resource["bytes"].get<uint64_t>();
    }
    auto appearance = manifest.at("appearance");
    appearance.erase(legacyBrightnessJitter);
    return {{"path", pathToUtf8(project.root)},
            {"grid", manifest["grid"]},
            {"outputTile", manifest["outputTile"]},
            {"assetCount", manifest["assets"].size()},
            {"appearance", std::move(appearance)},
            {"seed", manifest["seed"]},
            {"estimatedBytes", bytes}};
}

ServiceResult ProjectService::check(const ProjectRequest &request, RuntimeContext &runtime) const
{
    try
    {
        const auto project = loadProject(request.projectPath, &runtime);
        verifyProject(project, request, runtime);
        return runtimeResult(ServiceResult::success("project integrity verified"), runtime);
    }
    catch (const std::exception &error)
    {
        return runtimeResult(runtimeFailure(runtime, 1, error.what(), "project_integrity_failed"), runtime);
    }
}

EditorPreviewResult ProjectService::preview(const ProjectRequest &request, RuntimeContext &runtime, int memoryPercent,
                                             cv::Size viewportPixels, const EditorPreviewSnapshot *saved) const
{
    try
    {
        std::lock_guard<std::mutex> lock(pipelineMutex());
        runtime.stage("reading_project");
        const auto validationStarted = std::chrono::steady_clock::now();
        const auto project = loadProject(request.projectPath, &runtime);
        const auto &manifest = project.manifest;
        auto config = request.config;
        if (!request.outputTileExplicit)
        {
            config.nativeTileW = manifest["outputTile"][0];
            config.nativeTileH = manifest["outputTile"][1];
        }
        if (!request.blendExplicit)
        {
            config.overlayStrength = manifest["appearance"]["targetBlend"];
        }
        // The seed belongs to the saved selection, not to the output settings.
        config.seed = manifest.at("seed").get<uint32_t>();
        MosaicRequest validation;
        validation.inputPath = "target.png";
        validation.outputPath = request.outputPath;
        validation.config = config;
        std::string error;
        if (!validateMosaicRequest(validation, error))
        {
            throw std::invalid_argument(error);
        }
        config = validation.config;

        const int columns = manifest["grid"]["columns"];
        const int rows = manifest["grid"]["rows"];
        const auto &selection = manifest["layout"];
        const auto preparation = targetConfig(manifest);
        config.tileW = preparation.tileW;
        config.tileH = preparation.tileH;
        config.outW = preparation.outW;
        config.outH = preparation.outH;

        const auto targetName = manifest["target"].get<std::string>();
        std::unordered_map<std::string, const json *> resourcesByName;
        resourcesByName.reserve(manifest["resources"].size());
        for (const auto &resource : manifest["resources"])
        {
            resourcesByName.emplace(resource["path"].get<std::string>(), &resource);
        }

        std::unordered_map<std::string, int> materialIds;
        std::vector<EditorPreviewMaterial> materials;
        std::vector<int> imageIds;
        imageIds.reserve(selection.size());
        for (const auto &cell : selection)
        {
            runtime.checkCanceled();
            const auto index = cell.get<int>();
            if (index < 0)
            {
                imageIds.push_back(0);
                continue;
            }
            const auto path = manifest["assets"][index]["path"].get<std::string>();
            auto [entry, inserted] = materialIds.try_emplace(path, static_cast<int>(materials.size()) + 1);
            if (inserted)
            {
                const auto &asset = manifest["assets"][index];
                const auto &resource = *resourcesByName.at(path);
                materials.push_back({entry->second,
                    pathToUtf8(resourcePath(project.root, path)),
                    resource["sha256"].get<std::string>(), resource["bytes"].get<uint64_t>(),
                    asset["width"].get<int>(), asset["height"].get<int>(), {}, true, true});
            }
            imageIds.push_back(entry->second);
        }

        // The manifest covers target and material checksums as well as the fixed arrangement.
        const auto digest = sha256File(project.root / "project.json");
        if (saved && (saved->identity.assetDigest != digest || saved->grid != cv::Size(columns, rows) ||
                      saved->imageIds != imageIds || saved->overview.empty()))
        {
            throw std::invalid_argument("the saved preview does not match the portable project");
        }
        runtime.stage("validating_project");
        cv::Mat target;
        std::set<std::string> usedAssets;
        for (const auto &material : materialIds)
        {
            usedAssets.insert(material.first);
        }
        std::vector<ResourceCheck> checks;
        checks.reserve(manifest["resources"].size());
        for (const auto &resource : manifest["resources"])
        {
            const auto &name = resource["path"].get_ref<const std::string &>();
            // 已选素材会在快照读取时校验摘要并解码，其余资源在此完整校验。
            if (name != targetName && usedAssets.count(name))
            {
                continue;
            }
            checks.push_back({&resource, name == targetName ? &target : nullptr});
        }
        verifyResources(project, checks, true, config.threads, runtime);
        verifySnapshot(project);

        TargetGeometry geometry;
        if (!resolveTargetGeometry(target.cols, target.rows, config, geometry, error) ||
            geometry.columns != columns || geometry.rows != rows)
        {
            throw std::invalid_argument("prepared target dimensions do not match project grid");
        }
        resizeTarget(target, geometry);
        padTarget(target, config, columns, rows);
        const auto validationMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - validationStarted).count();
        runtime.metric("portablePreviewValidationMs", validationMs);

        EditorPreviewLayout layout;
        layout.config = config;
        layout.snapshot = u8path(request.outputPath);
        layout.layout = request.projectPath;
        layout.seed = *config.seed;
        layout.columns = columns;
        layout.rows = rows;
        layout.matchTileWidth = preparation.tileW;
        layout.matchTileHeight = preparation.tileH;
        layout.viewportPixels = viewportPixels;
        layout.referencePixels = std::make_shared<TargetImage>(std::move(target));
        layout.imageIds = std::move(imageIds);
        layout.materials = std::move(materials);
        if (saved)
        {
            layout.savedOverview = saved->overview;
        }
        auto result = buildEditorPreview(std::move(layout), runtime, memoryPercent);
        result.identity.assetDigest = digest;
        const auto metrics = runtime.snapshot().metrics;
        if (const auto found = metrics.find("editorPreviewOverviewReadyMs"); found != metrics.end())
        {
            runtime.metric("portablePreviewOverviewReadyMs", validationMs + found->second);
        }
        if (const auto found = metrics.find("editorPreviewCenterReadyMs"); found != metrics.end())
        {
            runtime.metric("portablePreviewCenterReadyMs", found->second < 0 ? -1 : validationMs + found->second);
        }
        result.status.runtime = runtime.snapshot();
        return result;
    }
    catch (const std::exception &error)
    {
        return {runtimeResult(runtimeFailure(runtime, 1, error.what(), "project_preview_failed"), runtime)};
    }
}

ServiceResult ProjectService::render(const ProjectRequest &request, RuntimeContext &runtime) const
{
    try
    {
        std::lock_guard<std::mutex> lock(pipelineMutex());
        runtime.stage("reading_project");
        const auto project = loadProject(request.projectPath, &runtime);
        auto config = request.config;
        const auto &manifest = project.manifest;
        if (!request.outputTileExplicit)
        {
            config.nativeTileW = manifest["outputTile"][0];
            config.nativeTileH = manifest["outputTile"][1];
        }
        if (!request.blendExplicit)
        {
            config.overlayStrength = manifest["appearance"]["targetBlend"];
        }
        config.seed = manifest.at("seed").get<uint32_t>();
        MosaicRequest validation;
        validation.inputPath = "target.png";
        validation.outputPath = request.outputPath;
        validation.config = config;
        std::string error;
        if (!validateMosaicRequest(validation, error))
        {
            throw std::invalid_argument(error);
        }
        config = validation.config;
        const int columns = manifest["grid"]["columns"], rows = manifest["grid"]["rows"];
        const auto selection = manifest["layout"].get<std::vector<int>>();
        const auto preparation = targetConfig(manifest);
        config.tileW = preparation.tileW;
        config.tileH = preparation.tileH;
        config.outW = preparation.outW;
        config.outH = preparation.outH;
        const auto targetName = manifest["target"].get<std::string>();
        struct Usage
        {
            size_t count = 0, first = 0;
            int id = 0;
        };
        std::vector<Usage> usage(manifest["assets"].size());
        for (size_t i = 0; i < selection.size(); ++i)
        {
            if (selection[i] >= 0)
            {
                auto &item = usage[selection[i]];
                if (item.count++ == 0)
                {
                    item.first = i;
                    item.id = selection[i] + 1;
                }
            }
        }
        const auto priority = [](const Usage &a, const Usage &b)
        {
            return a.count != b.count ? a.count > b.count : a.first < b.first;
        };
        std::unordered_map<std::string, Usage> required;
        std::vector<ImageRecord> assets;
        assets.reserve(usage.size());
        for (const auto &asset : manifest["assets"])
        {
            const auto name = asset.at("path").get<std::string>();
            ImageRecord record;
            record.id = static_cast<int>(assets.size()) + 1;
            record.filePath = pathToUtf8(resourcePath(project.root, name));
            auto &entry = required[name];
            if (priority(usage[assets.size()], entry))
            {
                entry = usage[assets.size()];
            }
            assets.push_back(std::move(record));
        }
        runtime.stage("validating_project");
        cv::Mat target;
        std::vector<ResourceCheck> checks;
        std::vector<std::pair<Usage, size_t>> ranked;
        uint64_t targetBytes = 0, largestDecode = 0;
        checks.reserve(required.size() + 1);
        for (const auto &resource : manifest["resources"])
        {
            const auto &name = resource["path"].get_ref<const std::string &>();
            const auto asset = required.find(name);
            if (asset != required.end() || name == targetName)
            {
                const auto pixels = resource["width"].get<uint64_t>() * resource["height"].get<uint64_t>() * 3;
                const auto encoded = resource["bytes"].get<uint64_t>();
                largestDecode = std::max(largestDecode, pixels + std::min(UINT64_MAX - pixels, encoded));
                if (name == targetName)
                {
                    targetBytes = pixels;
                }
                if (asset != required.end() && asset->second.id)
                {
                    ranked.emplace_back(asset->second, checks.size());
                }
                checks.push_back({&resource, name == targetName ? &target : nullptr});
            }
        }
        cv::Size tileSize;
        std::vector<VerifiedOutputTile> verifiedTiles;
        HostMemorySample verificationMemory;
        uint64_t verificationBytes = 0;
        detail::OutputPlan plan;
        const detail::OutputFormat format{config.outputFormat, config.formatExplicit ? "explicit" : "fallback"};
        if (config.outputMode != OutputMode::Html && !ranked.empty() &&
            detail::makeOutputPlan(format, request.outputPath, columns, rows, config.nativeTileW, config.nativeTileH,
                                   config.outputMode == OutputMode::Image, plan, error))
        {
            verificationMemory = outputHostMemory();
            const uint64_t headroom = verificationMemory.total
                ? hostMemoryHeadroom(verificationMemory.total, verificationMemory.available) : 0;
            tileSize = {plan.tileWidth, plan.tileHeight};
            const uint64_t tileBytes = uint64_t(plan.tileWidth) * plan.tileHeight * 3;
            const uint64_t preparedBytes = uint64_t(columns) * rows * config.tileW * config.tileH * 3;
            const auto workers = std::min<uint64_t>(selection.size(), outputThreadLimit(config, plan));
            const auto overlayBytes = config.overlayStrength > 0 ? workers * TileCompositor::workingBytes(tileSize) : 0;
            const auto writer = outputBudget(config, plan, preparedBytes, overlayBytes, ranked.size(), verificationMemory);
            // 校验和写出先后执行，各自预留本阶段的在途内存。目标在缩放或补边时可能同时保留两份。
            const auto decodeWorkers = verificationWorkers(checks.size(), config.threads);
            const auto targetPeak = std::max(targetBytes, preparedBytes) * 2;
            const auto workerShare = headroom / decodeWorkers;
            const auto sourceBytes = std::min(largestDecode, workerShare);
            const auto workerPeak = (sourceBytes + std::min(tileBytes, workerShare - sourceBytes)) * decodeWorkers;
            const auto verifyFree = headroom - workerPeak - std::min(headroom - workerPeak, targetPeak);
            const auto verifyCacheBytes = std::min(verifyFree, headroom / 4);
            // 校验预算另计索引开销，写出的缓存额度只计贴图像素。
            const auto tileLimit = std::min({uint64_t(ranked.size()), verifyCacheBytes / (tileBytes + 128),
                                             writer.cacheBytes / tileBytes});
            verificationBytes = headroom - verifyFree + tileLimit * (tileBytes + 128);
            if (tileLimit)
            {
                std::partial_sort(ranked.begin(), ranked.begin() + tileLimit, ranked.end(),
                                  [&](const auto &a, const auto &b) { return priority(a.first, b.first); });
                verifiedTiles.resize(static_cast<size_t>(tileLimit));
                for (size_t i = 0; i < verifiedTiles.size(); ++i)
                {
                    verifiedTiles[i].id = ranked[i].first.id;
                    checks[ranked[i].second].tile = &verifiedTiles[i].pixels;
                }
            }
        }
        {
            // 校验完成后，写出预算会把已预热的贴图作为驻留像素计入。
            const DesktopOutputReservation verification(verificationMemory, verificationBytes);
            verifyResources(project, checks, true, config.threads, runtime, tileSize);
        }
        const auto targetPath = pathToUtf8(resourcePath(project.root, targetName));
        TargetGeometry geometry;
        if (!resolveTargetGeometry(target.cols, target.rows, config, geometry, error) ||
            geometry.columns != columns || geometry.rows != rows)
        {
            throw std::invalid_argument("prepared target dimensions do not match project grid");
        }
        if (config.outputMode != OutputMode::Html)
        {
            resizeTarget(target, geometry);
            padTarget(target, config, columns, rows);
        }
        protectOutput(request.outputPath, {pathToUtf8(project.root)});
        OutputPublication publication(request.outputPath, config.outputMode != OutputMode::Image, request.overwrite,
                                      {pathToUtf8(project.root)});
        const auto path = detail::mosaicOutputBase(publication.workPath(), config.outputMode != OutputMode::Image,
                                                  config.outputMode);
        OutputStats stats;
        runtime.metric("seed", *config.seed);
        runtime.backends("none", "none");
        const bool ok = config.outputMode == OutputMode::Html
                            ? writeHtmlProject(config, path, targetPath, columns, rows, assets, selection, stats, runtime)
                            : writeIndexedMosaicOutput(
                                  config, path, columns,
                                  rows, config.nativeTileW, config.nativeTileH, assets, selection, stats, target, &runtime,
                                  std::move(verifiedTiles));
        if (!ok)
        {
            const auto diagnostic = runtime.snapshot().diagnostic;
            runtime.discardArtifacts();
            return runtimeResult(ServiceResult::failure(diagnostic.code == "out_of_memory" ? 3 : 1,
                diagnostic.message.empty() ? "project rendering failed" : diagnostic.message), runtime);
        }
        publication.commit(runtime);
        if (config.benchmark)
        {
            runtime.metric("threadsRequested", config.threads);
            detail::reportOutputBenchmark(stats, config, runtime, true);
        }
        return runtimeResult(ServiceResult::success("project rendered without matching"), runtime);
    }
    catch (const std::exception &error)
    {
        runtime.discardArtifacts();
        return runtimeResult(runtimeFailure(runtime, 1, error.what(), "project_render_failed"), runtime);
    }
}
} // namespace mosaicraft
