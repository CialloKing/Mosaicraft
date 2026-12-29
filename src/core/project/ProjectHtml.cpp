#include "ProjectService.h"
#include "ProjectManifest.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/mosaic/MosaicPlanning.h"
#include "core/output/OutputPublication.h"
#include "core/output/OutputPlan.h"
#include "PortableViewer.h"
#include "core/runtime/WorkerPool.h"
#include "core/app/RequestValidation.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace mosaicraft
{
using namespace project_detail;

namespace
{
void saveText(const fs::path &path, const std::string &text)
{
    std::ofstream output(path, std::ios::binary);
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
    output.close();
    if (!output)
    {
        throw std::runtime_error("cannot write project resource: " + pathToUtf8(path));
    }
}

void savePng(const fs::path &path, const cv::Mat &image)
{
    if (!imwriteUnicode(pathToUtf8(path), image, {cv::IMWRITE_PNG_COMPRESSION, 1}))
    {
        throw std::runtime_error("cannot encode project resource: " + pathToUtf8(path));
    }
}
} // namespace

bool writeHtmlProject(const MosaicEngine::Config &config, const std::string &directory, const std::string &targetPath,
                      int columns, int rows, const std::vector<ImageRecord> &library,
                      const std::vector<int> &selection, OutputStats &stats, RuntimeContext &runtime)
{
    try
    {
        runtime.stage("exporting_project");
        const auto root = u8path(directory);
        const auto source = u8path(targetPath);
        const auto sourceFormat = imageFileFormat(targetPath);
        const std::string targetFormat = sourceFormat == ".jpg" ? "jpg" : "png";
        // JPEG/PNG 沿用原名，其他格式只替换后缀，不携带来源目录。
        const auto targetName = detail::outputPathForFormat(pathToUtf8(source.filename()), targetFormat);
        const auto targetFile = resourcePath(root, targetName);
        const auto sourceHash = sha256File(source);
        // 目标资源保留原始像素尺寸；匹配所需的缩放和补边由清单记录，回导时重建。
        const bool copyTarget = sourceFormat == ".jpg" || sourceFormat == ".png";
        cv::Mat original;
        if (sourceFormat == ".jxl" || sourceFormat == ".avif")
        {
            // 离线查看器只读取单张目标资源。按原始尺寸写出工作色彩，不能用缩略图替代。
            const auto task = imageRead(&runtime, config.threads);
            auto input = openImageSource(targetPath, task);
            const auto size = input->metadata().size();
            if (!validImageSize(size.width, size.height))
            {
                throw std::runtime_error("HTML project target exceeds 100 million pixels");
            }
            original = input->readRegion({{}, size}, task);
        }
        else
        {
            original = imreadUnicode(targetPath, copyTarget ? cv::IMREAD_COLOR : cv::IMREAD_UNCHANGED);
        }
        if (original.empty() || !validImageSize(original.cols, original.rows))
        {
            throw std::runtime_error("cannot decode project target: " + targetPath);
        }
        TargetGeometry geometry;
        std::string error;
        if (!resolveTargetGeometry(original.cols, original.rows, config, geometry, error) ||
            geometry.columns != columns || geometry.rows != rows)
        {
            throw std::invalid_argument("target preparation does not match project grid: " + error);
        }
        fs::create_directories(root / "assets");
        json manifest{
            {"type", "mosaicraft-project"},
            {"grid",
             {{"columns", columns}, {"rows", rows}, {"matchTile", {config.tileW, config.tileH}}}},
            {"targetPreparation", {{"resize", {geometry.width, geometry.height}}}},
            {"outputTile", {config.nativeTileW, config.nativeTileH}},
            {"seed", config.seed.value_or(0)},
            {"appearance", {{"targetBlend", config.overlayStrength}, {legacyBrightnessJitter, 0}}},
            {"entry", "index.html"},
            {"target", targetName},
            {"assets", json::array()},
            {"layout", json::array()},
            {"resources", json::array()}};
        std::unordered_map<std::string, int> hashes;
        std::unordered_map<int, int> remap;
        const auto addResource = [&](const std::string &name, const cv::Size &dimensions = cv::Size(),
                                     const std::string &verifiedHash = {})
        {
            const auto path = resourcePath(root, name);
            manifest["resources"].push_back({{"path", name},
                                             {"bytes", fs::file_size(path)},
                                             {"sha256", verifiedHash.empty() ? sha256File(path) : verifiedHash},
                                             {"width", dimensions.width},
                                             {"height", dimensions.height}});
        };
        const auto copyAsset = [&](int index, int id, const std::string &hash)
        {
            runtime.checkCanceled();
            const auto source = u8path(library.at(index).filePath);
            const std::string name = "assets/" + std::to_string(id) + "/" + pathToUtf8(source.filename());
            const auto dest = resourcePath(root, name);
            fs::create_directories(dest.parent_path());
            fs::copy_file(source, dest);
            if (sha256File(dest) != hash)
            {
                throw std::runtime_error("asset changed while being copied");
            }
            const auto image = imreadUnicode(pathToUtf8(dest));
            if (image.empty())
            {
                throw std::runtime_error("selected asset cannot be decoded: " + pathToUtf8(source));
            }
            return json{{"path", name}, {"sha256", hash}, {"width", image.cols}, {"height", image.rows}};
        };
        const auto appendAsset = [&](json asset)
        {
            addResource(asset.at("path").get<std::string>(),
                        cv::Size(asset.at("width").get<int>(), asset.at("height").get<int>()),
                        asset.at("sha256").get<std::string>());
            manifest["assets"].push_back(std::move(asset));
        };
        // 单执行位不建额外计算池；正常任务只并行彼此独立的素材。
        if (cpuWorkers(selection.size(), config.threads) > 1)
        {
            std::vector<int> unique, owners;
            for (int index : selection)
            {
                if (index >= 0 && size_t(index) >= library.size())
                {
                    throw std::invalid_argument("selection asset index out of range");
                }
                if (index >= 0 && remap.emplace(index, -1).second)
                {
                    unique.push_back(index);
                }
            }
            WorkerPool pool(cpuWorkers(unique.size(), config.threads));
            std::vector<std::string> digests(unique.size());
            std::atomic<size_t> completed{0};
            runtime.stage("hashing_project_assets");
            runtime.advance("assets", 0, unique.size(), "assets", true);
            pool.run(unique.size(), [&](size_t i)
            {
                runtime.checkCanceled();
                digests[i] = sha256File(u8path(library.at(unique[i]).filePath));
                const auto done = ++completed;
                runtime.advance("assets", done, unique.size(), "assets", done == unique.size());
            });
            // 编号只取决于第一次出现的位置，不能依赖复制完成的顺序。
            for (size_t i = 0; i < unique.size(); ++i)
            {
                const auto entry = hashes.emplace(digests[i], static_cast<int>(owners.size()));
                if (entry.second)
                {
                    owners.push_back(static_cast<int>(i));
                }
                remap.at(unique[i]) = entry.first->second;
            }
            std::vector<json> assets(owners.size());
            completed = 0;
            runtime.stage("copying_project_assets");
            // 按哈希去重后才知道实际需要复制的资源总数。
            runtime.advance("assets", 0, owners.size(), "assets", true);
            pool.run(owners.size(), [&](size_t id)
            {
                const int owner = owners[id];
                assets[id] = copyAsset(unique[owner], static_cast<int>(id), digests[owner]);
                const auto done = ++completed;
                runtime.advance("assets", done, owners.size(), "assets", done == owners.size());
            });
            for (auto &asset : assets)
            {
                appendAsset(std::move(asset));
            }
            for (int index : selection)
            {
                manifest["layout"].push_back(index < 0 ? -1 : remap.at(index));
            }
        }
        else
        {
            runtime.stage("collecting_project_layout");
            runtime.advance("tiles", 0, selection.size(), "tiles", true);
            for (size_t i = 0; i < selection.size(); ++i)
            {
                runtime.checkCanceled();
                const int index = selection[i];
                if (index < 0)
                {
                    manifest["layout"].push_back(-1);
                }
                else
                {
                    if (size_t(index) >= library.size())
                    {
                        throw std::invalid_argument("selection asset index out of range");
                    }
                    if (!remap.count(index))
                    {
                        const auto hash = sha256File(u8path(library.at(index).filePath));
                        const auto entry = hashes.emplace(hash, static_cast<int>(hashes.size()));
                        if (entry.second)
                        {
                            appendAsset(copyAsset(index, entry.first->second, hash));
                        }
                        remap[index] = entry.first->second;
                    }
                    manifest["layout"].push_back(remap.at(index));
                }
                if ((i + 1) % 64 == 0 || i + 1 == selection.size())
                {
                    runtime.advance("tiles", i + 1, selection.size(), "tiles", i + 1 == selection.size());
                }
            }
        }
        runtime.stage("writing_project");
        if (copyTarget)
        {
            // JPEG/PNG 完整复制来源，保留编码、元数据与字节，不做有损重编码。
            fs::copy_file(source, targetFile);
            if (sourceHash != sha256File(targetFile))
            {
                throw std::runtime_error("target changed while being copied");
            }
        }
        else
        {
            savePng(targetFile, original);
        }
        if (sourceHash != sha256File(source))
        {
            throw std::runtime_error("target changed while being exported");
        }
        const auto storedTarget = imreadUnicode(pathToUtf8(targetFile));
        if (storedTarget.empty() || storedTarget.size() != original.size())
        {
            throw std::runtime_error("exported target dimensions differ from source");
        }
        addResource(targetName, storedTarget.size());
        auto snapshot = browseSnapshot(manifest).dump(-1, ' ', true);
        // JSON 放入 script 文本时必须转义 <，素材名不能提前结束元素。
        size_t at = 0;
        while ((at = snapshot.find('<', at)) != std::string::npos)
        {
            snapshot.replace(at, 1, "\\u003c");
            at += 6;
        }
        saveText(root / "index.html", std::string(portableViewerHead) + snapshot + portableViewerTail);
        addResource("index.html");
        saveText(root / "project.json", manifest.dump(2));
        stats.path = pathToUtf8(root / "index.html");
        stats.failed = static_cast<int>(std::count(selection.begin(), selection.end(), -1));
        stats.matched = static_cast<int>(selection.size()) - stats.failed;
        runtime.metric("projectAssetCount", hashes.size());
        uint64_t bytes = fs::file_size(root / "project.json");
        for (const auto &resource : manifest["resources"])
        {
            bytes += resource["bytes"].get<uint64_t>();
        }
        runtime.metric("projectBytes", double(bytes));
        runtime.output(int64_t(columns) * config.nativeTileW, int64_t(rows) * config.nativeTileH, "html", stats.matched,
                       stats.failed);
        runtime.artifact("project", "directory", directory);
        runtime.artifact("main", "project-entry", stats.path, "text/html");
        runtime.artifact("manifest", "project-manifest", pathToUtf8(root / "project.json"), "application/json");
        return true;
    }
    catch (const std::exception &error)
    {
        return runtime.fail("project_export_failed", error.what());
    }
}

void finalizeHtmlProject(const std::string &directory, RuntimeContext &runtime)
{
    auto project = loadProject(directory);
    auto &manifest = project.manifest;
    std::set<std::string> known{"project.json"};
    for (const auto &resource : manifest["resources"])
    {
        known.insert(resource["path"]);
    }
    // 可选分析在主输出之后生成，其副产物也必须进入完整交付和覆盖的资源边界。
    for (const auto &entry : fs::recursive_directory_iterator(project.root))
    {
        if (!entry.is_regular_file())
        {
            continue;
        }
        auto relative = pathToUtf8(entry.path().lexically_relative(project.root));
        std::replace(relative.begin(), relative.end(), '\\', '/');
        if (known.insert(relative).second)
        {
            manifest["resources"].push_back({{"path", relative},
                                             {"bytes", fs::file_size(entry.path())},
                                             {"sha256", sha256File(entry.path())},
                                             {"width", 0},
                                             {"height", 0}});
        }
    }
    saveText(project.root / "project.json", manifest.dump(2));
    uint64_t bytes = fs::file_size(project.root / "project.json");
    for (const auto &resource : manifest["resources"])
    {
        bytes += resource["bytes"].get<uint64_t>();
    }
    runtime.metric("projectBytes", double(bytes));
    runtime.artifact("manifest", "project-manifest", pathToUtf8(project.root / "project.json"), "application/json");
}
} // namespace mosaicraft
