#include "ProjectService.h"
#include "ProjectManifest.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/mosaic/MosaicPlanning.h"
#include "core/app/RequestValidation.h"
#include "core/output/OutputPublication.h"

#include <algorithm>
#include <fstream>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace mosaicraft::project_detail
{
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

Project loadProject(const std::string &input, RuntimeContext *runtime)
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
} // namespace mosaicraft::project_detail
