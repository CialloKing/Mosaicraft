#include "ApiHandlers.h"
#include "ApiJson.h"
#include "ApiOperations.h"
#include "ApiResponses.h"
#include "ApiImages.h"
#include "core/image/ImageFile.h"
#include "core/runtime/HostMemory.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/library/LibraryVisuals.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <climits>
#include <filesystem>
#include <list>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <opencv2/imgproc.hpp>

namespace mosaicraft::api_detail
{
namespace
{
class PreviewImageCache
{
    using Entry = std::pair<std::string, ApiResponse::Image>;
    std::mutex m_mutex;
    std::list<Entry> m_recent;
    std::unordered_map<std::string, std::list<Entry>::iterator> m_entries;
    size_t m_bytes = 0;


  public:
    ApiResponse::Image get(const std::string &key)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto entry = m_entries.find(key);
        if (entry == m_entries.end())
        {
            return {};
        }
        m_recent.splice(m_recent.begin(), m_recent, entry->second);
        return entry->second->second;
    }

    void put(const std::string &key, const ApiResponse::Image &image)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto budget = ImageRead{}.budget() / 4;
        const size_t bytes = key.size() * 2 + image->capacity();
        if (image->empty() || bytes > budget || m_entries.find(key) != m_entries.end())
        {
            return;
        }
        m_recent.emplace_front(key, image);
        try
        {
            m_entries.emplace(key, m_recent.begin());
        }
        catch (...)
        {
            m_recent.pop_front();
            throw;
        }
        m_bytes += bytes;
        while (m_bytes > budget || m_entries.size() > 16384)
        {
            const auto &old = m_recent.back();
            m_bytes -= old.first.size() * 2 + old.second->capacity();
            m_entries.erase(old.first);
            m_recent.pop_back();
        }
    }
};

PreviewImageCache &previewImages()
{
    static PreviewImageCache images;
    return images;
}

const char *browserImageMime(const std::vector<unsigned char> &data)
{
    const std::string_view bytes(reinterpret_cast<const char *>(data.data()), data.size());
    // Detect the payload, not the library filename: imported files can have a different suffix.
    if (bytes.substr(0, 3) == "\xff\xd8\xff")
    {
        return "image/jpeg";
    }
    if (bytes.substr(0, 8) == "\x89PNG\r\n\x1a\n")
    {
        return "image/png";
    }
    if (bytes.size() >= 12 && bytes.substr(0, 4) == "RIFF" && bytes.substr(8, 4) == "WEBP")
    {
        return "image/webp";
    }
    if (bytes.substr(0, 2) == "BM")
    {
        return "image/bmp";
    }
    return nullptr;
}
} // namespace

ApiResponse imageResponse(std::vector<unsigned char> bytes, const std::string &key)
{
    if (bytes.empty())
    {
        return previewImageNotFound();
    }
    const auto *mime = browserImageMime(bytes);
    if (!mime)
    {
        // TIFF 等按原尺寸转 PNG。释放源文件缓冲，避免用大容量的输入向量缓存小图。
        const auto decoded = cv::imdecode(bytes, cv::IMREAD_COLOR);
        std::vector<unsigned char>().swap(bytes);
        if (decoded.empty() || !cv::imencode(".png", decoded, bytes, {cv::IMWRITE_PNG_COMPRESSION, 1}))
        {
            return previewImageNotFound();
        }
        mime = "image/png";
    }
    auto image = std::make_shared<const std::vector<unsigned char>>(std::move(bytes));
    if (!key.empty())
    {
        previewImages().put(key, image);
    }
    return {200, apiOkJson(), {}, std::move(image), mime};
}

ApiResponse libraryImageResponse(const PreviewAsset &asset, int edge)
{
    if (!asset.available)
    {
        return previewImageNotFound();
    }
    if (!asset.current())
    {
        return previewConflict("selected image changed; refresh the preview");
    }
    try
    {
        // 缓存跨预览共享，仍需先通过当前预览的素材访问和版本检查。
        const std::string cacheKey = asset.path + '\0' + asset.version() + ':' + std::to_string(edge);
        if (auto cached = previewImages().get(cacheKey))
        {
            return {200, apiOkJson(), {}, cached, browserImageMime(*cached)};
        }
        if (!edge && !needsFileDecoder(asset.bytes))
        {
            auto bytes = readBytesUnicode(asset.path);
            if (!asset.current())
            {
                return previewConflict("selected image changed; refresh the preview");
            }
            return imageResponse(std::move(bytes), cacheKey);
        }
        const auto image = imreadUnicode(asset.path, cv::IMREAD_COLOR);
        if (image.empty())
        {
            return previewImageNotFound();
        }
        if (!asset.current())
        {
            return previewConflict("selected image changed; refresh the preview");
        }
        if (!edge)
        {
            // 超长文件不经单行的压缩字节缓冲区，直接为浏览器提供原尺寸像素。
            std::vector<unsigned char> png;
            cv::imencode(".png", image, png, {cv::IMWRITE_PNG_COMPRESSION, 1});
            return imageResponse(std::move(png), cacheKey);
        }
        const double scale = std::min(1.0, static_cast<double>(edge) / std::max(image.cols, image.rows));
        cv::Mat thumbnail;
        cv::resize(image, thumbnail, {std::max(1, cvRound(image.cols * scale)),
                                      std::max(1, cvRound(image.rows * scale))}, 0, 0, cv::INTER_AREA);
        std::vector<unsigned char> jpeg;
        cv::imencode(".jpg", thumbnail, jpeg, {cv::IMWRITE_JPEG_QUALITY, 80});
        return imageResponse(std::move(jpeg), cacheKey);
    }
    catch (const std::exception &error)
    {
        return internalError(error.what());
    }
}

namespace
{
ApiResponse referenceImage(const PreviewSnapshot &snapshot, const std::string &asset)
{
    const auto &selection = *snapshot.selection;
    const auto &image = selection.referencePixels;
    if (!image)
    {
        return previewImageNotFound();
    }
    cv::Rect region({}, selection.referenceSize);
    cv::Size output = region.size();
    if (asset != "reference")
    {
        int level = 0, x = 0, y = 0;
        if (!imageCoordinates<3>(std::string_view(asset).substr(10), {&level, &x, &y}) || level > 12)
        {
            return badRequest("invalid target level or tile");
        }
        const int step = 1 << level, side = 512 * step;
        if (x > (image->cols - 1) / side || y > (image->rows - 1) / side)
        {
            return badRequest("target tile outside image");
        }
        region = cv::Rect(x * side, y * side, side, side) & cv::Rect({}, image->size());
        output = {(region.width + step - 1) / step, (region.height + step - 1) / step};
    }
    else if (std::max(output.width, output.height) > 2048)
    {
        const auto scale = 2048.0 / std::max(output.width, output.height);
        output = {std::max(1, cvRound(output.width * scale)), std::max(1, cvRound(output.height * scale))};
    }
    // 限制每个服务进程同时构建的窗口数量。即使命中编码缓存也必须复核目标版本。
    static std::array<std::mutex, 2> slots;
    const std::lock_guard lock(slots[std::hash<std::string>{}(asset) % slots.size()]);
    // 新视口只从已授权的工作图取像素。对大文件复用编辑器的大小和修改时间检查，
    // 避免每拖动一次都顺序扫描数 GiB。创建、导出及原文件响应仍核对完整字节指纹。
    if (snapshot.canceled && *snapshot.canceled)
    {
        return previewImageNotFound();
    }
    const bool quick = asset != "reference" && selection.targetStamp.first > 16 * hostMiB;
    const auto &path = snapshot.request.inputPath;
    if (quick ? fileStamp(path) != selection.targetStamp : previewPathVersion(path) != selection.targetVersion)
    {
        return previewConflict("target changed; refresh the preview");
    }
    if (asset == "reference")
    {
        // 旧客户端对小图依赖原始 MIME 和字节。限制长边与文件大小，避免巨图穿透预览预算。
        std::error_code error;
        if (std::filesystem::file_size(u8path(path), error) <= 16 * hostMiB && !error)
        {
            const auto size = openImageSource(path)->metadata().size();
            if (std::max(size.width, size.height) <= 2048)
            {
                auto bytes = readBytesUnicode(path);
                if (browserImageMime(bytes) && previewFileVersion(bytes) == selection.targetVersion)
                {
                    return imageResponse(std::move(bytes));
                }
            }
        }
    }
    const auto key = snapshot.id + "/target/" + std::to_string(selection.targetVersion) + "/" + asset;
    if (auto cached = previewImages().get(key))
    {
        return {200, apiOkJson(), {}, cached, "image/png"};
    }
    try
    {
        RuntimeContext runtime(false, {}, {}, snapshot.canceled.get());
        const auto task = imageRead(&runtime, snapshot.request.config.threads);
        const auto pixels = image->readScaledRegion(region, output, task);
        runtime.checkCanceled();
        if (quick && fileStamp(path) != selection.targetStamp)
        {
            return previewConflict("target changed; refresh the preview");
        }
        std::vector<unsigned char> bytes;
        if (cv::imencode(".png", pixels, bytes, {cv::IMWRITE_PNG_COMPRESSION, 1}))
        {
            return imageResponse(std::move(bytes), key);
        }
    }
    catch (const std::exception &)
    {
        return previewImageNotFound();
    }
    return previewImageNotFound();
}
} // namespace

ApiResponse previewImage(const ApiRequest &request, JobManager &jobs)
{
    PreviewSnapshot snapshot;
    if (!jobs.getPreview(request.id, snapshot) || !snapshot.selection)
    {
        return previewNotFound();
    }
    if (request.artifactId == "reference" || request.artifactId.rfind("reference-", 0) == 0)
    {
        return referenceImage(snapshot, request.artifactId);
    }
    // Older clients included the thumbnail size. It no longer selects another rendition.
    const std::string_view key = request.artifactId;
    const auto dash = key.find('-');
    const auto id = key.substr(0, dash);
    int imageId = 0;
    const auto parsed = std::from_chars(id.data(), id.data() + id.size(), imageId);
    if (parsed.ec != std::errc{} || parsed.ptr != id.data() + id.size() || imageId <= 0)
    {
        return badRequest("invalid preview image ID");
    }
    if (dash != std::string_view::npos)
    {
        const auto size = key.substr(dash + 1);
        if (size != "16" && size != "32" && size != "64" && size != "128")
        {
            return badRequest("invalid legacy thumbnail size");
        }
    }
    const auto selected = snapshot.selection->assets.find(imageId);
    PreviewAsset asset;
    if (selected != snapshot.selection->assets.end())
    {
        asset = selected->second;
    }
    else if (snapshot.selection->catalog)
    {
        if (const auto *entry = snapshot.selection->catalog->find(imageId))
        {
            asset = previewAsset(*entry);
        }
    }
    return libraryImageResponse(asset);
}
} // namespace mosaicraft::api_detail
