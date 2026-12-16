#include "ProjectService.h"
#include "WorkerPool.h"
#include "MosaicPlanning.h"
#include "MosaicMetrics.h"
#include "OutputPublication.h"
#include "OutputPlan.h"
#include "HostMemory.h"
#include "DesktopPreviewMemory.h"
#include "ImageCache.h"
#include "PortableViewer.h"
#include "RequestValidation.h"
#include "TileCompositor.h"
#include "UnicodeIO.h"
#include "third_party/miniz/miniz.h"
#include "third_party/picosha2/picosha2.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <set>
#include <unordered_map>

namespace mosaicraft
{
namespace fs = std::filesystem;
using json = nlohmann::json;
namespace
{
constexpr uint64_t manifestLimit = 128ULL * 1024 * 1024;
// 旧版读取器要求工程清单及浏览快照中的此字段为零。
constexpr char legacyBrightnessJitter[] = "brightnessJitter";

constexpr size_t verificationBatch = 128;

unsigned verificationWorkers(size_t total, int requestedThreads)
{
    return total < 32 ? 1 : cpuWorkers(std::min(total, verificationBatch), requestedThreads);
}

fs::path resourcePath(const fs::path &root, const std::string &name)
{
    const auto relative = u8path(name);
    if (name.empty() || name.find('\\') != std::string::npos || name.find(':') != std::string::npos ||
        relative.is_absolute() || relative.has_root_path() || relative.lexically_normal() != relative)
    {
        throw std::invalid_argument("invalid project resource path: " + name);
    }
    for (const auto &part : relative)
    {
        if (part == ".." || part == ".")
        {
            throw std::invalid_argument("escaping project resource: " + name);
        }
    }
    const auto path = root / relative;
    if (!pathWithin(path, root) || fs::is_symlink(path))
    {
        throw std::invalid_argument("project resource escapes its directory: " + name);
    }
    return path;
}

struct Project
{
    fs::path root;
    json manifest;
};

MosaicEngine::Config targetConfig(const json &manifest)
{
    MosaicEngine::Config config;
    config.tileW = manifest.at("grid").at("matchTile")[0];
    config.tileH = manifest.at("grid").at("matchTile")[1];
    if (manifest.contains("targetPreparation"))
    {
        const auto &preparation = manifest.at("targetPreparation");
        const auto &resize = preparation.at("resize");
        if (!resize.is_array() || resize.size() != 2 || !resize[0].is_number_integer() ||
            !resize[1].is_number_integer() ||
            !validImageSize(resize[0].get<int64_t>(), resize[1].get<int64_t>(), kMaxResizedTargetPixels))
        {
            throw std::invalid_argument("invalid project target preparation");
        }
        if (const auto upscale = preparation.find("upscale"); upscale != preparation.end())
        {
            if (!upscale->is_number_integer() || *upscale < 1)
            {
                throw std::invalid_argument("invalid project target preparation");
            }
            // Only the old no-op factor can be reproduced by a single resize.
            if (*upscale != 1)
            {
                throw std::invalid_argument("legacy project target upscale is unsupported; recreate the HTML project");
            }
        }
        config.outW = resize[0];
        config.outH = resize[1];
    }
    return config;
}

Project loadProject(const std::string &input, RuntimeContext *runtime = nullptr)
{
    auto path = fs::absolute(u8path(input));
    if (!fs::is_directory(path))
    {
        if (path.filename() != "project.json" && path.filename() != "index.html")
        {
            throw std::invalid_argument(
                "project input must be a directory, project.json or index.html; unpack ZIP first");
        }
        path = path.parent_path();
    }
    // 尾斜杠会保留空的 filename()，不能用作 ZIP 根目录名。
    while (path.has_relative_path() && (path.filename().empty() || path.filename() == "."))
    {
        path = path.parent_path();
    }
    const auto manifestPath = resourcePath(path, "project.json");
    if (fs::file_size(manifestPath) > manifestLimit)
    {
        throw std::invalid_argument("project manifest exceeds 128 MiB");
    }
    std::ifstream inputFile(manifestPath, std::ios::binary);
    Project project{path, json::parse(inputFile)};
    const auto &m = project.manifest;
    if (m.at("type") != "mosaicraft-project")
    {
        throw std::invalid_argument("invalid Mosaicraft project type");
    }
    // 工程只使用当前内部结构，旧版总览/缩略图结构不再参与回导。
    if (m.contains("overview") || m.contains("targetDisplay"))
    {
        throw std::invalid_argument("legacy project structure is unsupported; create a new HTML project");
    }
    if (!m.at("grid").at("columns").is_number_integer() || !m.at("grid").at("rows").is_number_integer())
    {
        throw std::invalid_argument("project grid dimensions must be integers");
    }
    const int64_t columns = m.at("grid").at("columns").get<int64_t>();
    const int64_t rows = m.at("grid").at("rows").get<int64_t>();
    if (columns <= 0 || rows <= 0 || columns > 1000000 || rows > 1000000 || columns * rows > 100000000 ||
        m.at("layout").size() != size_t(columns * rows) || !m.at("layout").is_array() || !m.at("assets").is_array() ||
        !m.at("resources").is_array())
    {
        throw std::invalid_argument("invalid project grid or layout");
    }
    std::set<std::string> resources;
    std::unordered_map<std::string, const json *> resourceTable;
    for (const auto &resource : m.at("resources"))
    {
        if (runtime) runtime->checkCanceled();
        const auto name = resource.at("path").get<std::string>();
        resourcePath(path, name);
        const auto hash = resource.at("sha256").get<std::string>();
        if (name == "project.json" || !resources.insert(name).second || hash.size() != 64 ||
            hash.find_first_not_of("0123456789abcdef") != std::string::npos ||
            !resource.at("bytes").is_number_unsigned())
        {
            throw std::invalid_argument("invalid or repeated project resource: " + name);
        }
        resourceTable[name] = &resource;
        const auto &width = resource.at("width"), &height = resource.at("height");
        if (!width.is_number_integer() || !height.is_number_integer() ||
            !((width == 0 && height == 0) || validImageSize(width.get<int64_t>(), height.get<int64_t>())))
        {
            throw std::invalid_argument("invalid project resource dimensions: " + name);
        }
    }
    const auto requireResource = [&](const std::string &name)
    {
        if (!resources.count(name))
        {
            throw std::invalid_argument("unlisted project resource: " + name);
        }
    };
    requireResource(m.at("target"));
    requireResource(m.at("entry"));
    for (const auto &asset : m.at("assets"))
    {
        if (runtime) runtime->checkCanceled();
        requireResource(asset.at("path"));
        const auto &resource = *resourceTable.at(asset.at("path").get<std::string>());
        if (asset.at("sha256") != resource.at("sha256") || asset.at("width") != resource.at("width") ||
            asset.at("height") != resource.at("height") || !asset.at("width").is_number_integer() ||
            !asset.at("height").is_number_integer() ||
            !validImageSize(asset.at("width").get<int64_t>(), asset.at("height").get<int64_t>()))
        {
            throw std::invalid_argument("project asset metadata differs from its resource");
        }
    }
    for (const auto &cell : m.at("layout"))
    {
        if (!cell.is_number_integer() || cell.get<int64_t>() < -1 ||
            cell.get<int64_t>() >= static_cast<int64_t>(m.at("assets").size()))
        {
            throw std::invalid_argument("project layout contains an invalid asset index");
        }
    }
    for (const auto &dimensions : {m.at("outputTile"), m.at("grid").at("matchTile")})
    {
        if (!dimensions.is_array() || dimensions.size() != 2 || !dimensions[0].is_number_integer() ||
            !dimensions[1].is_number_integer() ||
            !validImageSize(dimensions[0].get<int64_t>(), dimensions[1].get<int64_t>()))
        {
            throw std::invalid_argument("invalid project tile dimensions");
        }
    }
    const auto tile = m.at("outputTile").get<std::vector<int>>();
    const auto match = m.at("grid").at("matchTile").get<std::vector<int>>();
    const double blend = m.at("appearance").at("targetBlend");
    const double jitter = m.at("appearance").at(legacyBrightnessJitter);
    const double seed = m.at("seed").get<double>();
    if (tile.size() != 2 || match.size() != 2 || !validImageSize(tile[0], tile[1]) ||
        !validImageSize(match[0], match[1]) || !std::isfinite(blend) || blend < 0 || blend > 1 || jitter != 0 ||
        !m.at("seed").is_number_integer() || seed < 0 || seed > UINT32_MAX)
    {
        throw std::invalid_argument("invalid project appearance, seed or dimensions");
    }
    const auto &targetResource = *resourceTable.at(m.at("target").get<std::string>());
    TargetGeometry geometry;
    std::string error;
    // 补边从已验证的工作图和匹配 Tile 推导，取整后允许超过切块前的像素上限。
    if (!resolveTargetGeometry(targetResource.at("width"), targetResource.at("height"), targetConfig(m),
                               geometry, error) || geometry.columns != columns || geometry.rows != rows ||
        (!m.contains("targetPreparation") &&
         (targetResource.at("width") != columns * match[0] || targetResource.at("height") != rows * match[1])))
    {
        throw std::invalid_argument("prepared target dimensions do not match project grid");
    }
    return project;
}

json browseSnapshot(const json &manifest)
{
    json snapshot;
    for (const auto &key : {"grid", "outputTile", "layout", "assets", "appearance", "target"})
    {
        snapshot[key] = manifest.at(key);
    }
    if (manifest.contains("targetPreparation"))
    {
        snapshot["targetPreparation"] = manifest.at("targetPreparation");
    }
    return snapshot;
}

cv::Mat verifyResource(const Project &project, const json &resource, bool deep)
{
    const auto &name = resource.at("path").get_ref<const std::string &>();
    const auto path = resourcePath(project.root, name);
    const auto size = resource.at("bytes").get<uint64_t>();
    const auto &digest = resource.at("sha256").get_ref<const std::string &>();
    const auto integrityError = [&]
    {
        return std::runtime_error("project resource missing, truncated or checksum mismatch: " + name);
    };
    if (!fs::is_regular_file(path) || fs::file_size(path) != size)
    {
        throw integrityError();
    }
    const bool decode = deep && resource.value("width", 0) > 0;
    cv::Mat image;
    // 小素材共用校验与解码的压缩字节。大图先流式验摘要，以限制并行校验的内存开销。
    constexpr uint64_t bufferedImageLimit = 4ULL * 1024 * 1024;
    if (decode && size > 0 && size <= bufferedImageLimit)
    {
        std::vector<uint8_t> bytes(static_cast<size_t>(size));
        std::ifstream input(path, std::ios::binary);
        if (!input.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(size)) ||
            input.peek() != std::char_traits<char>::eof() || input.bad() ||
            picosha2::hash256_hex_string(bytes) != digest)
        {
            throw integrityError();
        }
        image = decodeImageBytes(bytes);
    }
    else
    {
        if (sha256File(path) != digest)
        {
            throw integrityError();
        }
        if (decode)
        {
            image = imreadUnicode(pathToUtf8(path));
        }
    }
    if (decode && (image.empty() || image.cols != resource.at("width") || image.rows != resource.at("height")))
    {
        throw std::runtime_error("project resource decode or dimension mismatch: " + name);
    }
    return image;
}

struct ResourceCheck
{
    const json *resource;
    cv::Mat *pixels = nullptr;
    cv::Mat *tile = nullptr;
};

void verifyResources(const Project &project, const std::vector<ResourceCheck> &resources, bool deep,
                     int requestedThreads, RuntimeContext &runtime, cv::Size tileSize = {})
{
    const auto total = resources.size();
    const auto verify = [&](size_t i)
    {
        const auto &entry = resources[i];
        auto image = verifyResource(project, *entry.resource, deep);
        if (entry.tile)
        {
            *entry.tile = ImageCache::resizeTile(image, tileSize);
        }
        if (entry.pixels)
        {
            *entry.pixels = std::move(image);
        }
    };
    const auto report = [&](size_t completed)
    {
        runtime.advance("resources", completed, total, "files", completed == total);
    };
    report(0);
    const auto workers = verificationWorkers(total, requestedThreads);
    if (workers == 1)
    {
        for (size_t i = 0; i < total; ++i)
        {
            runtime.checkCanceled();
            verify(i);
            report(i + 1);
        }
        return;
    }

    std::array<std::exception_ptr, verificationBatch> errors;
    WorkerPool pool(workers);
    for (size_t first = 0; first < total;)
    {
        runtime.checkCanceled();
        const auto count = std::min(verificationBatch, total - first);
        std::fill_n(errors.begin(), count, nullptr);
        // 同批的资源独立校验，调用线程仍按清单顺序报告进度和第一处错误。
        pool.run(count, [&](size_t i)
        {
            if (runtime.cancellationRequested())
            {
                return;
            }
            try
            {
                verify(first + i);
            }
            catch (...)
            {
                errors[i] = std::current_exception();
            }
        });
        runtime.checkCanceled();
        for (size_t i = 0; i < count; ++i)
        {
            if (errors[i])
            {
                std::rethrow_exception(errors[i]);
            }
            report(first + i + 1);
        }
        first += count;
    }
}

void verifySnapshot(const Project &project)
{
    const auto bytes = readBytesUnicode(pathToUtf8(resourcePath(project.root, project.manifest.at("entry"))));
    const std::string html(bytes.begin(), bytes.end());
    const std::string start = "<script id=\"mosaicraft-snapshot\" type=\"application/json\">";
    const auto position = html.find(start);
    const auto end = html.find("</script>", position == std::string::npos ? 0 : position + start.size());
    if (position == std::string::npos || end == std::string::npos ||
        json::parse(html.substr(position + start.size(), end - position - start.size())) !=
            browseSnapshot(project.manifest))
    {
        throw std::runtime_error("HTML browse snapshot differs from project.json");
    }
}

void verifyProject(const Project &project, const ProjectRequest &request, RuntimeContext &runtime)
{
    runtime.stage("checking_project");
    std::vector<ResourceCheck> resources;
    resources.reserve(project.manifest["resources"].size());
    for (const auto &resource : project.manifest["resources"])
    {
        resources.push_back({&resource});
    }
    verifyResources(project, resources, request.deep, request.config.threads, runtime);
    runtime.checkCanceled();
    verifySnapshot(project);
}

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

void archiveManifest(mz_zip_archive &zip, const Project &project, const std::string &archiveName, mz_uint level)
{
    const auto path = resourcePath(project.root, "project.json");
    const auto size = fs::file_size(path);
    if (size > manifestLimit)
    {
        throw std::invalid_argument("project manifest exceeds 128 MiB");
    }
    // 校验和写入同一份清单字节，避免打包期间重读到另一份清单。
    std::string bytes(static_cast<size_t>(size), '\0');
    std::ifstream input(path, std::ios::binary);
    if (!input.read(bytes.data(), static_cast<std::streamsize>(size)) ||
        input.peek() != std::char_traits<char>::eof() || input.bad() || json::parse(bytes) != project.manifest)
    {
        throw std::runtime_error("project manifest changed during packing");
    }
    const auto read = [](void *opaque, mz_uint64 offset, void *buffer, size_t count) -> size_t
    {
        const auto &source = *static_cast<const std::string *>(opaque);
        if (offset >= source.size())
        {
            return 0;
        }
        return source.copy(static_cast<char *>(buffer), count, static_cast<size_t>(offset));
    };
    if (!mz_zip_writer_add_read_buf_callback(&zip, archiveName.c_str(), read, &bytes, size, nullptr, nullptr, 0,
                                             level, nullptr, 0, nullptr, 0))
    {
        throw std::runtime_error("cannot archive project resource: project.json");
    }
}

void archiveResource(mz_zip_archive &zip, const Project &project, const json &resource, const std::string &prefix,
                     mz_uint level)
{
    const auto &name = resource.at("path").get_ref<const std::string &>();
    const auto path = resourcePath(project.root, name);
    if (!fs::is_regular_file(path))
    {
        throw std::runtime_error("cannot archive project resource: " + name);
    }
    struct Input
    {
        std::ifstream stream;
        picosha2::hash256_one_by_one hash;
        uint64_t bytesRead = 0;
        bool failed = false;
    };
    Input input;
    input.stream.open(path, std::ios::binary);
    if (!input.stream)
    {
        throw std::runtime_error("cannot archive project resource: " + name);
    }
    const auto size = resource.at("bytes").get<uint64_t>();
    if (size == 0)
    {
        // miniz 不会调用空条目的读取回调，仍需确认文件确实为空。
        input.stream.peek();
    }
    const auto read = [](void *opaque, mz_uint64 offset, void *buffer, size_t count) -> size_t
    {
        auto &source = *static_cast<Input *>(opaque);
        if (offset != source.bytesRead)
        {
            source.failed = true;
            return 0;
        }
        try
        {
            auto *bytes = static_cast<char *>(buffer);
            source.stream.read(bytes, static_cast<std::streamsize>(count));
            const auto length = static_cast<size_t>(source.stream.gcount());
            source.hash.process(bytes, bytes + length);
            source.bytesRead += length;
            return length;
        }
        catch (...)
        {
            // 让 miniz 先释放它的缓冲区，再由调用方放弃临时归档。
            source.failed = true;
            return 0;
        }
    };
    if (!mz_zip_writer_add_read_buf_callback(&zip, (prefix + name).c_str(), read, &input, size, nullptr, nullptr, 0,
                                             level, nullptr, 0, nullptr, 0))
    {
        throw std::runtime_error("cannot archive project resource: " + name);
    }
    // 以 ZIP 实际接收的字节为准，重读源文件可能漏掉打包过程中发生的修改。
    input.hash.finish();
    if (input.failed || !input.stream.eof() || input.stream.bad() || input.bytesRead != size ||
        picosha2::get_hash_hex_string(input.hash) != resource.at("sha256").get_ref<const std::string &>())
    {
        throw std::runtime_error("project resource missing, truncated or checksum mismatch: " + name);
    }
}
} // namespace

std::string sha256File(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
    {
        throw std::runtime_error("cannot read resource: " + pathToUtf8(path));
    }
    picosha2::hash256_one_by_one hash;
    std::array<char, 65536> buffer;
    while (input)
    {
        input.read(buffer.data(), buffer.size());
        hash.process(buffer.begin(), buffer.begin() + input.gcount());
    }
    if (!input.eof())
    {
        throw std::runtime_error("resource read failed: " + pathToUtf8(path));
    }
    hash.finish();
    return picosha2::get_hash_hex_string(hash);
}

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

ServiceResult ProjectService::pack(const ProjectRequest &request, RuntimeContext &runtime,
                                   const std::function<void()> &beforeFinalize) const
{
    try
    {
        // miniz 用同一参数传递等级和标志位，只允许标准的 STORE / DEFLATE 等级。
        if (request.zipCompressionLevel < MZ_NO_COMPRESSION || request.zipCompressionLevel > MZ_BEST_COMPRESSION)
        {
            throw std::invalid_argument("ZIP compression level must be between 0 and 9");
        }
        const auto level = static_cast<mz_uint>(request.zipCompressionLevel);
        const auto project = loadProject(request.projectPath, &runtime);
        try
        {
            verifyProject(project, request, runtime);
        }
        catch (const std::exception &error)
        {
            return runtimeResult(runtimeFailure(runtime, 1, error.what(), "project_integrity_failed"), runtime);
        }
        protectOutput(request.outputPath, {pathToUtf8(project.root)});
        OutputPublication publication(request.outputPath, false, request.overwrite, {pathToUtf8(project.root)});
        struct Output
        {
            std::ofstream stream;
            mz_uint64 position = 0;
        };
        Output output;
        output.stream.open(u8path(publication.workPath()), std::ios::binary);
        mz_zip_archive zip{};
        zip.m_pIO_opaque = &output;
        zip.m_pWrite = [](void *opaque, mz_uint64 offset, const void *buffer, size_t size) -> size_t
        {
            auto &destination = *static_cast<Output *>(opaque);
            // 连续写入 ZIP 头、文件名和内容时，跳过会刷新缓冲区的 seekp。
            if (offset != destination.position)
            {
                destination.stream.seekp(static_cast<std::streamoff>(offset));
            }
            destination.stream.write(static_cast<const char *>(buffer), static_cast<std::streamsize>(size));
            if (!destination.stream)
            {
                return 0;
            }
            destination.position = offset + size;
            return size;
        };
        if (!mz_zip_writer_init_v2(&zip, 0, MZ_ZIP_FLAG_WRITE_ZIP64))
        {
            throw std::runtime_error("cannot initialize ZIP64 writer");
        }
        struct ZipGuard
        {
            mz_zip_archive &zip;
            ~ZipGuard()
            {
                mz_zip_writer_end(&zip);
            }
        } guard{zip};
        const auto prefix = pathToUtf8(project.root.filename()) + "/";
        const auto &resources = project.manifest.at("resources");
        const auto total = resources.size() + 1;
        runtime.stage("packing_project");
        runtime.checkCanceled();
        archiveManifest(zip, project, prefix + "project.json", level);
        size_t completed = 1;
        runtime.advance("resources", completed, total, "files");
        for (const auto &resource : resources)
        {
            runtime.checkCanceled();
            archiveResource(zip, project, resource, prefix, level);
            ++completed;
            runtime.advance("resources", completed, total, "files", completed == total);
        }
        if (!mz_zip_writer_finalize_archive(&zip))
        {
            throw std::runtime_error("cannot finalize ZIP64 archive");
        }
        output.stream.close();
        if (!output.stream)
        {
            throw std::runtime_error("ZIP64 write failed");
        }
        runtime.artifact("archive", "project-archive", publication.workPath(), "application/zip");
        publication.commit(runtime, beforeFinalize);
        return runtimeResult(ServiceResult::success("project packed"), runtime);
    }
    catch (const std::exception &error)
    {
        runtime.discardArtifacts();
        return runtimeResult(runtimeFailure(runtime, 1, error.what(), "project_pack_failed"), runtime);
    }
}

EditorPreviewResult ProjectService::preview(const ProjectRequest &request, RuntimeContext &runtime, int memoryPercent,
                                             cv::Size viewportPixels) const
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
        auto result = buildEditorPreview(std::move(layout), runtime, memoryPercent);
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
