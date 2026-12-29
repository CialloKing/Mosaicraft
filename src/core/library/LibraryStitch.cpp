#include "LibraryStitch.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "core/output/MosaicOutput.h"
#include "core/mosaic/MosaicSelection.h"
#include "core/runtime/NumericParsing.h"
#include "core/output/OutputPublication.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/runtime/WorkerPool.h"
#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <cmath>
#include <tuple>

namespace mosaicraft
{
namespace
{
std::string_view imageName(std::string_view path)
{
    const auto separator = path.find_last_of("/\\");
    return separator == std::string_view::npos ? path : path.substr(separator + 1);
}

std::optional<std::string_view> numberFromName(std::string_view name)
{
    const auto stem = name.substr(0, name.find_last_of('.'));
    if (stem.empty() || stem.find_first_not_of("0123456789") != std::string_view::npos)
    {
        return std::nullopt;
    }
    // 去掉零填充后，位数和字典序就等价于数值排序，不受整数溢出影响。
    const auto start = stem.find_first_not_of('0');
    return start == std::string_view::npos ? stem.substr(0, 1) : stem.substr(start);
}

bool numberOrder(const ImageRecord &left, const ImageRecord &right)
{
    const auto a = imageName(left.filePath), b = imageName(right.filePath);
    const auto x = numberFromName(a), y = numberFromName(b);
    if (x && y && *x != *y)
    {
        return std::make_pair(x->size(), *x) < std::make_pair(y->size(), *y);
    }
    if (x.has_value() != y.has_value())
    {
        return x.has_value();
    }
    return std::tie(a, left.filePath, left.id) < std::tie(b, right.filePath, right.id);
}

int rowsFor(int count, int columns)
{
    return 1 + (count - 1) / columns;
}

int nearestColumns(int count, int tileWidth, int tileHeight, long double aspect)
{
    const auto ratio = [=](int columns)
    {
        return static_cast<long double>(columns) * tileWidth /
               (static_cast<int64_t>(rowsFor(count, columns)) * tileHeight);
    };
    int low = 1, high = count;
    // 随列数增加，行数只会减少，因此最接近的布局必在穿过目标比例的两侧。
    while (low < high)
    {
        const int mid = low + (high - low) / 2;
        if (ratio(mid) < aspect)
        {
            low = mid + 1;
        }
        else
        {
            high = mid;
        }
    }
    const auto score = [&](int columns)
    {
        return std::make_tuple(std::abs(ratio(columns) - aspect),
            static_cast<int64_t>(columns) * rowsFor(count, columns) - count, columns);
    };
    return low > 1 && score(low - 1) < score(low) ? low - 1 : low;
}

ServiceResult loadLayout(Database &db, const LibraryStitchOptions &options, LibraryStitchLayout &layout)
{
    if (!db.isOpen())
    {
        return ServiceResult::failure(2, db.error(), db.errorCode(), "dbPath");
    }
    if (!readLibraryDimensions(db, layout.tileWidth, layout.tileHeight))
    {
        return ServiceResult::failure(2, "library tile dimensions are unavailable", "library_incompatible", "dbPath");
    }
    const int count = db.totalCount();
    if (count <= 0)
    {
        return ServiceResult::failure(1, "library has no images", "library_empty", "dbPath");
    }
    if (options.columns < 0 || (options.columns && !options.aspect.empty()))
    {
        return ServiceResult::failure(1, "choose one of aspect ratio or positive columns", "invalid_argument", "columns");
    }
    const auto aspect = options.aspect.empty() ? std::string("1:1") : options.aspect;
    int w = 0, h = 0;
    const auto separator = aspect.find(':');
    if (!options.columns &&
        (separator == std::string::npos || !parsePositiveInt(aspect.substr(0, separator), w) ||
         !parsePositiveInt(aspect.substr(separator + 1), h)))
    {
        return ServiceResult::failure(1, "aspect must be a positive W:H ratio", "invalid_argument", "aspect");
    }
    layout.columns = options.columns ? options.columns :
        nearestColumns(count, layout.tileWidth, layout.tileHeight, static_cast<long double>(w) / h);
    layout.rows = rowsFor(count, layout.columns);
    if (static_cast<int64_t>(layout.columns) * layout.tileWidth > INT_MAX ||
        static_cast<int64_t>(layout.rows) * layout.tileHeight > INT_MAX ||
        static_cast<int64_t>(layout.columns) * layout.rows > INT_MAX)
    {
        return ServiceResult::failure(1, "library output exceeds the integer dimension limit", "invalid_argument", "columns");
    }
    layout.ordered = db.metadataRecords(false);
    if (layout.ordered.size() != static_cast<size_t>(count))
    {
        return ServiceResult::failure(2, db.error(), db.errorCode(), "dbPath");
    }
    layout.version = std::to_string(previewLibraryVersion(db.assetKey(), layout.ordered, layout.tileWidth,
                                                           layout.tileHeight, false));
    std::sort(layout.ordered.begin(), layout.ordered.end(), numberOrder);
    return ServiceResult::success();
}
} // namespace

ServiceResult planLibraryStitch(const std::string &dbPath, const LibraryStitchOptions &options,
                               LibraryStitchLayout &layout)
try
{
    Database db(resolveDbPathForService(dbPath), Database::OpenMode::ReadOnly);
    return loadLayout(db, options, layout);
}
catch (const std::exception &error)
{
    return ServiceResult::failure(2, error.what(), "library_unavailable", "dbPath");
}

bool planLibraryStitchOutput(const LibraryStitchLayout &layout, const std::string &path,
                             const std::string &format, detail::OutputPlan &output, std::string &error)
{
    detail::OutputFormat resolved;
    if (!detail::resolveOutputFormat({}, path, format, !format.empty(), true, resolved, error))
    {
        return false;
    }
    if (detail::isSingleImageOnlyFormat(resolved.format))
    {
        error = "library stitch output format must be jpg, png, webp or tiff";
        return false;
    }
    return detail::makeOutputPlan(resolved, path, layout.columns, layout.rows, layout.tileWidth, layout.tileHeight,
                                  true, output, error, true);
}

ServiceResult exportLibraryStitch(const LibraryStitchRequest &request, RuntimeContext &runtime,
                                 LibraryStitchLayout *completed)
try
{
    if (request.outputPath.empty())
    {
        return ServiceResult::failure(1, "output path is required", "invalid_argument", "outputPath");
    }
    if (request.quality < 1 || request.quality > 100 || request.pngLevel < 1 || request.pngLevel > 9 ||
        request.threads < 0 || request.threads > 256)
    {
        return ServiceResult::failure(1, "quality must be 1..100, pngLevel 1..9 and threads 0..256",
                                      "invalid_argument");
    }
    runtime.stage("reading_library");
    // 导出期间持有现有的共享图库锁，避免追加素材或重新编号导致格位变化。
    Database db(resolveDbPathForService(request.dbPath), Database::OpenMode::ReadOnly);
    LibraryStitchLayout layout;
    const auto status = loadLayout(db, request.layout, layout);
    if (!status.ok)
    {
        return status;
    }
    if (!request.version.empty() && request.version != layout.version)
    {
        return ServiceResult::failure(1, "library changed; refresh the preview", "preview_conflict", "dbPath");
    }
    detail::OutputPlan output;
    std::string error;
    if (!planLibraryStitchOutput(layout, request.outputPath, request.format, output, error))
    {
        return ServiceResult::failure(1, error, "invalid_argument", "format");
    }
    MosaicEngine::Config config;
    config.writeMode = "stream";
    config.jpegQuality = request.quality;
    config.pngCompressionLevel = request.pngLevel;
    config.generatePreview = request.thumbnail;
    config.threads = request.threads;
    if (output.format == "webp")
    {
        const auto memory = outputHostMemory();
        if ((memory.total || memory.available) &&
            outputBudget(config, output, 0, 0, 0, memory).batchBytes > memory.available)
        {
            return ServiceResult::failure(3, "not enough memory for a WebP canvas; choose PNG or TIFF",
                                          "out_of_memory", "format");
        }
    }
    std::vector<std::string> inputs{db.path()};
    inputs.reserve(layout.ordered.size() + 1);
    for (const auto &record : layout.ordered)
    {
        inputs.push_back(record.filePath);
    }
    OutputPublication publication(output.path, false, request.overwrite, std::move(inputs));
    output.path = publication.workPath();
    OutputStats stats;
    if (!writeLibraryGridOutput(config, output, layout.ordered, stats, runtime))
    {
        runtime.discardArtifacts();
        return runtimeResult(ServiceResult::failure(1, "library stitch failed"), runtime);
    }
    publication.commit(runtime);
    if (completed)
    {
        *completed = std::move(layout);
    }
    return runtimeResult(ServiceResult::success("library stitched"), runtime);
}
catch (const std::exception &error)
{
    runtime.discardArtifacts();
    return runtimeResult(runtimeFailure(runtime, 1, error.what(), "library_stitch_failed"), runtime);
}

cv::Mat renderLibraryStitchPreview(const LibraryStitchLayout &layout, const cv::Rect &cells, int maxEdge,
                                  RuntimeContext *runtime)
{
    if (cells.empty() || cells.x < 0 || cells.y < 0 || cells.width > layout.columns - cells.x ||
        cells.height > layout.rows - cells.y || maxEdge < 1 || maxEdge > 1600)
    {
        throw std::invalid_argument("invalid library preview bounds");
    }
    const int w = cells.width * layout.tileWidth, h = cells.height * layout.tileHeight;
    const double scale = std::min(1.0, static_cast<double>(maxEdge) / std::max(w, h));
    cv::Mat image(std::max(1, static_cast<int>(std::lround(h * scale))),
                  std::max(1, static_cast<int>(std::lround(w * scale))), CV_8UC3,
                  cv::Scalar::all(kLibraryStitchBackground));
    auto edge = [](int cell, int pixels, int count)
    {
        return static_cast<int>(static_cast<int64_t>(cell) * pixels / count);
    };
    // 每个执行位同时只解码一张原尺寸素材，不能按缩小后的预览大小估算。
    const auto tileBytes = uint64_t(layout.tileWidth) * layout.tileHeight * 3;
    const auto rows = std::min(cells.height, image.rows);
    WorkerPool workers(cpuWorkers(std::min<uint64_t>(rows, hostBufferBudget(8) / tileBytes)));
    workers.run(cells.height, [&](size_t row)
    {
        if (runtime)
        {
            runtime->checkCanceled();
        }
        const int y = static_cast<int>(row);
        const int top = edge(y, image.rows, cells.height), bottom = edge(y + 1, image.rows, cells.height);
        if (bottom == top)
        {
            return;
        }
        const size_t start = static_cast<size_t>(cells.y + y) * layout.columns + cells.x;
        for (int x = 0; x < cells.width && start + x < layout.ordered.size(); ++x)
        {
            const int left = edge(x, image.cols, cells.width), right = edge(x + 1, image.cols, cells.width);
            if (right == left)
            {
                continue;
            }
            const auto tile = imreadUnicode(layout.ordered[start + x].filePath, cv::IMREAD_COLOR);
            if (!tile.empty())
            {
                auto destination = image(cv::Rect(left, top, right - left, bottom - top));
                cv::resize(tile, destination, destination.size(), 0, 0, cv::INTER_AREA);
            }
        }
    });
    return image;
}
} // namespace mosaicraft
