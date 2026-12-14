#include "ImageNormalizer.h"
#include "ImageFile.h"
#include "LibraryPng.h"
#include "UnicodeIO.h"
#include "RequestValidation.h"
#include "SmartCrop.h"
#include "RuntimeContext.h"
#if MOSAICRAFT_SMART_CROP_CUTLASS
#include "cmake/ports/opencv5/cutlass_crop_precision.hpp"
#include "json.hpp"
#endif

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace mosaicraft
{

namespace
{
std::string imageFormat(const std::string& path)
{
    auto extension = pathToUtf8(u8path(path).extension());
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c)
                   {
                       return static_cast<char>(std::tolower(c));
                   });
    if (extension == ".jpeg")
    {
        return ".jpg";
    }
    if (extension == ".tif")
    {
        return ".tiff";
    }
    return extension;
}

std::vector<int> libraryWriteParams(const std::string& format, const LibraryEncodingOptions& encoding)
{
    if (format == ".jpg")
    {
        return {cv::IMWRITE_JPEG_QUALITY, encoding.jpgQuality};
    }
    if (format == ".png")
    {
        return {cv::IMWRITE_PNG_COMPRESSION, encoding.pngLevel};
    }
    if (format == ".webp" && encoding.webpQuality)
    {
        return {cv::IMWRITE_WEBP_QUALITY, *encoding.webpQuality};
    }
    return {};
}
} // namespace

std::string ImageNormalizer::standaloneOutputPath(const std::string &path)
{
    const auto format = imageFormat(path);
    return format == ".jxl" || format == ".avif" ? path + ".png" : path;
}

std::string ImageNormalizer::libraryOutputExtension(const std::string& inputPath)
{
    const auto format = imageFormat(inputPath);
    if (format == ".jpg" || format == ".png" || format == ".webp")
    {
        return pathToUtf8(u8path(inputPath).extension());
    }
    if (format == ".bmp" || format == ".tiff" || format == ".jxl" || format == ".avif")
    {
        return ".png";
    }
    return {};
}

cv::Mat ImageNormalizer::readLibrarySource(const std::string& inputPath, bool* requiresPngRewrite) try
{
    if (requiresPngRewrite)
    {
        *requiresPngRewrite = false;
    }
    ImageFile file(inputPath);
    const auto format = file.format();
    if (format.empty() || format != imageFormat(inputPath))
    {
        return {};
    }
    if (format == ".jxl" || format == ".avif")
    {
        return imreadUnicode(inputPath);
    }
    if (requiresPngRewrite && format == ".png" && !file.needsFileDecoder())
    {
        auto bytes = file.bytes(0, file.length);
        *requiresPngRewrite = stripOversizedPngText(bytes);
        return decodeImageBytes(bytes);
    }
    return file.decode();
}
catch (const std::exception &)
{
    return {};
}

ImageNormalizer::ImageNormalizer(int targetWidth, int targetHeight, SmartAnalysis smartCrop, SmartCropStats *stats,
                                 RuntimeContext *runtime, int threads)
    : m_targetWidth(targetWidth)
    , m_targetHeight(targetHeight)
    , m_smartCrop(std::move(smartCrop))
    , m_smartStats(stats)
    , m_runtime(runtime)
    , m_threads(threads)
{
}

bool ImageNormalizer::process(const std::string& inputPath, const std::string& outputPath,
                              const std::vector<int>& writeParams, cv::Mat* storedPixels)
{
    return processImpl(inputPath, outputPath, writeParams, storedPixels, false);
}

namespace
{
template<class Action>
bool normalizeStage(RuntimeContext *runtime, const std::string& inputPath, const std::string& outputPath, Action action)
{
    try
    {
        action();
        return true;
    }
    catch (const ImageNormalizer::WriteError &)
    {
        throw;
    }
    catch (const SmartCropError &error)
    {
        // A broken inference is a batch failure, not an unreadable source or a center fallback.
        throw SmartCropError(error.code(), inputPath + ": " + error.what(), error.cudaFault());
    }
    catch (const std::exception& error)
    {
        if (runtime)
        {
            runtime->emit("warning", "source_skipped", error.what(), "inputDir", inputPath);
        }
        std::cerr << "ERROR: Cannot normalize " << inputPath << " -> " << outputPath << ": " << error.what() << std::endl;
        return false;
    }
}

std::vector<int> standaloneWriteParams(const std::string& format)
{
    if (format == ".png")
    {
        return {cv::IMWRITE_PNG_COMPRESSION, 9};
    }
    if (format == ".jpg")
    {
        return {cv::IMWRITE_JPEG_QUALITY, 100};
    }
    return {};
}

bool encodeImage(const std::string &outputPath, ImageNormalizer::PreparedImage &image, const std::vector<int> &params)
{
    const auto extension = u8path(outputPath).extension().string();
    return cv::imencode(extension, image.pixels, image.bytes, params);
}
} // namespace

std::size_t ImageNormalizer::PreparedImage::bufferBytes() const
{
    return bytes.capacity() + (pixels.empty() ? 0 : static_cast<std::size_t>(pixels.datalimit - pixels.datastart)) +
        covered.total() * covered.elemSize();
}

void ImageNormalizer::CropTrace::emit([[maybe_unused]] const std::string &outputPath) const
{
    // OpenCV can write concurrently to stderr, including between fields of one diagnostic record.
    static const auto roiFile = []
    {
        using File = std::unique_ptr<std::FILE, decltype(&std::fclose)>;
#ifdef _WIN32
        const auto *path = _wgetenv(L"MOSAICRAFT_BENCH_CROP_ROI_FILE");
        return File(path && *path ? _wfopen(path, L"wb") : nullptr, std::fclose);
#else
        const auto *path = std::getenv("MOSAICRAFT_BENCH_CROP_ROI_FILE");
        return File(path && *path ? std::fopen(path, "wb") : nullptr, std::fclose);
#endif
    }();
    std::fprintf(roiFile ? roiFile.get() : stderr, "smart-crop-roi %d %d %d %d %d %d\n",
                 covered.width, covered.height, roi.x, roi.y, roi.width, roi.height);
#if MOSAICRAFT_SMART_CROP_CUTLASS
    if (!outputPath.empty() && !foreground.empty())
    {
        // These samples are collected outside the timed benchmark, before any mask thresholding.
        const auto mask = foreground.isContinuous() ? foreground : foreground.clone();
        const auto *first = mask.data;
        const std::vector<std::uint8_t> bytes(first, first + mask.total() * mask.elemSize());
        if (!writeBytesUnicode(outputPath + ".mask-f32", bytes))
        {
            throw std::runtime_error("cannot save smart-crop saliency trace");
        }
        auto boxes = nlohmann::json::array();
        for (const auto &face : faces)
        {
            boxes.push_back({face.x, face.y, face.width, face.height});
        }
        const nlohmann::json sample{{"output", pathToUtf8(u8path(outputPath).filename())},
            {"source", {source.width, source.height}}, {"covered", {covered.width, covered.height}},
            {"roi", {roi.x, roi.y, roi.width, roi.height}}, {"faces", boxes}, {"mask", {mask.cols, mask.rows}}};
        std::fprintf(stderr, "smart-crop-sample %s\n", sample.dump().c_str());
    }
#endif
}

std::size_t ImageNormalizer::standaloneOutputPixelBytes() const
{
    return static_cast<std::size_t>(m_targetWidth) * m_targetHeight * 3;
}

ImageNormalizer::PreparedImage ImageNormalizer::prepareImage(const std::string& inputPath,
                                                             const std::string& outputPath, bool library)
{
    // 保存与解码共用同一份字节，源文件随后变化也不会使特征与图库副本错配。
    const auto inputFormat = imageFormat(inputPath);
    if (inputFormat == ".jxl" || inputFormat == ".avif")
    {
        const auto task = imageRead(m_runtime, m_threads);
        auto source = openImageSource(inputPath, task);
        const auto &meta = source->metadata();
        if (library && "." + meta.format != inputFormat)
        {
            throw std::runtime_error("input signature does not match the file extension");
        }
        PreparedImage result;
        if (meta.supportsEfficientRegionRead || meta.bytes() > task.budget() / 2)
        {
            if (requiresSmartCrop(meta.size()))
            {
                // 推理结果为归一化坐标。推理线程选定窗口后再向源图取最终像素。
                result.pixels = source->readThumbnail({1536, 1536}, task);
                result.source = std::move(source);
            }
            else
            {
                result.pixels = normalize({}, nullptr, {}, source.get());
            }
        }
        else
        {
            result.pixels = source->readRegion({{}, meta.size()}, task);
        }
        return result;
    }
    auto file = std::make_shared<ImageFile>(inputPath);
    const auto outputFormat = imageFormat(outputPath);
    const auto format = file->format();
    if (library && (format.empty() || format != inputFormat))
    {
        throw std::runtime_error("input signature does not match the file extension");
    }
    std::vector<uint8_t> encoded;
    if (!file->needsFileDecoder())
    {
        encoded = file->bytes(0, file->length);
        file.reset();
    }
    const bool requiresPngRewrite = format == ".png" && !file && stripOversizedPngText(encoded);
    auto src = file ? file->decode() : cv::imdecode(encoded, cv::IMREAD_COLOR);
    if (src.empty())
    {
        throw std::runtime_error("cannot decode input");
    }
    const bool sameSizeAndFormat = src.cols == m_targetWidth && src.rows == m_targetHeight && inputFormat == outputFormat;
    std::error_code ec;
    const bool sameFile = (sameSizeAndFormat || requiresPngRewrite) &&
                          std::filesystem::equivalent(u8path(inputPath), u8path(outputPath), ec);
    if (sameFile && requiresPngRewrite)
    {
        throw std::runtime_error("PNG has oversized iTXt; use a separate output file");
    }
    PreparedImage result;
    result.pixels = std::move(src);
    result.copyOriginal = sameSizeAndFormat;
    result.sameFile = sameFile;
    if (sameSizeAndFormat && !sameFile)
    {
        // 仅原样复制需要把压缩字节或源文件保留到写出阶段。
        result.bytes = std::move(encoded);
        result.originalFile = std::move(file);
    }
    return result;
}

void ImageNormalizer::cropImage(PreparedImage& image)
{
    if (!image.copyOriginal)
    {
        image.pixels = normalize(image.pixels, &image.cropTrace, image.covered, image.source.get());
        image.source.reset();
        image.covered.release();
    }
}

void ImageNormalizer::precomputeCover(PreparedImage &image, std::size_t readLimit)
{
    const auto sourceBytes = image.bufferBytes();
    if (image.copyOriginal || image.source || sourceBytes >= readLimit)
    {
        return;
    }
    // 读槽同时持有原图和缩放图。大缩放图留给推理线程，避免扩大预读工作集。
    constexpr std::size_t maxCoverBytes = 4ull * 1024 * 1024;
    const auto size = coverDimensions(image.pixels.size());
    if (size.width * size.height * image.pixels.elemSize() > std::min(readLimit - sourceBytes, maxCoverBytes))
    {
        return;
    }
    try
    {
        image.covered = resizeToCover(image.pixels);
    }
    catch (const std::exception &)
    {
        // 提前缩放是可选的。让正常裁剪在原有位置报告缩放故障。
    }
}

// 大文件保留解码时的句柄，同尺寸原样复制不能重新按路径读取，也不必持有整份压缩字节。
static bool copyOriginalFile(ImageFile &source, const std::string &outputPath)
{
    std::ofstream output(u8path(outputPath), std::ios::binary);
    std::vector<char> block(1024 * 1024);
    for (uint64_t offset = 0; output && offset < source.length; )
    {
        const auto count = size_t(std::min<uint64_t>(block.size(), source.length - offset));
        source.read(offset, block.data(), count);
        output.write(block.data(), std::streamsize(count));
        offset += count;
    }
    output.close();
    return output.good();
}

void ImageNormalizer::saveImage(const std::string& outputPath, PreparedImage& image,
                                const std::vector<int>& writeParams, cv::Mat* storedPixels, bool compactPng,
                                LibraryTimings* timings)
{
    if (image.cropTrace)
    {
        image.cropTrace->emit(outputPath);
    }
    const auto write = [&]()
    {
        BenchmarkTimer timer(timings ? &timings->write : nullptr);
        const bool saved = image.originalFile ? copyOriginalFile(*image.originalFile, outputPath)
                                              : writeBytesUnicode(outputPath, image.bytes);
        // A service must not publish a partial library after an output disk or sharing failure.
        if (!saved && m_runtime)
        {
            throw WriteError("cannot write image: " + outputPath);
        }
        return saved;
    };
    if (image.copyOriginal)
    {
        if (!image.sameFile && !image.originalFile && compactPng)
        {
            compactLibraryPng(image.bytes, image.pixels.total());
        }
        if (!image.sameFile && !write())
        {
            throw std::runtime_error("cannot save original bytes");
        }
        if (storedPixels)
        {
            *storedPixels = std::move(image.pixels);
        }
        return;
    }
    const bool encodedOk = [&]()
    {
        BenchmarkTimer timer(timings ? &timings->encode : nullptr);
        return !image.bytes.empty() || encodeImage(outputPath, image, writeParams);
    }();
    if (!encodedOk || !write())
    {
        throw std::runtime_error("cannot save normalized image");
    }
    if (storedPixels)
    {
        // PNG 对三通道八位像素无损；其他格式解码实际写出的同一份字节。
        const auto format = imageFormat(outputPath);
        cv::Mat saved = format == ".png" ? image.pixels : cv::imdecode(image.bytes, cv::IMREAD_COLOR);
        if (saved.empty())
        {
            throw std::runtime_error("cannot decode saved image");
        }
        *storedPixels = std::move(saved);
    }
}

bool ImageNormalizer::processImpl(const std::string& inputPath, const std::string& outputPath,
                                  const std::vector<int>& writeParams, cv::Mat* storedPixels, bool compactPng,
                                  const LibraryEncodingOptions* encoding, LibraryTimings* timings,
                                  StandaloneTimings* standalone)
{
    if (storedPixels)
    {
        storedPixels->release();
    }
    return normalizeStage(m_runtime, inputPath, outputPath, [&]()
    {
        auto image = [&]()
        {
            BenchmarkTimer timer(standalone ? &standalone->readDecodeMs : nullptr);
            return prepareImage(inputPath, outputPath, encoding != nullptr);
        }();
        {
            BenchmarkTimer timer(standalone ? &standalone->cropMs : nullptr);
            cropImage(image);
        }
        BenchmarkTimer timer(standalone ? &standalone->encodeWriteMs : nullptr);
        saveImage(outputPath, image, !image.copyOriginal && encoding ? libraryWriteParams(imageFormat(outputPath), *encoding)
                                                                    : writeParams,
                  storedPixels, compactPng, timings);
    });
}

bool ImageNormalizer::processLibraryImage(const std::string& inputPath, const std::string& outputPath,
                                          const LibraryEncodingOptions& encoding, cv::Mat* storedPixels,
                                          LibraryTimings* timings)
{
    BenchmarkTimer timer(timings ? &timings->normalize : nullptr);
    return processImpl(inputPath, outputPath, {}, storedPixels, false, &encoding, timings);
}

bool ImageNormalizer::processStandaloneImage(const std::string& inputPath, const std::string& outputPath,
                                             cv::Mat* storedPixels, StandaloneTimings* timings)
{
    const auto format = imageFormat(outputPath);
    return processImpl(inputPath, outputPath, standaloneWriteParams(format), storedPixels,
                       format == ".png", nullptr, nullptr, timings);
}

bool ImageNormalizer::prepareStandaloneImage(const std::string& inputPath, const std::string& outputPath,
                                             PreparedImage& image, StandaloneTimings& timings)
{
    BenchmarkTimer timer(&timings.readDecodeMs);
    return normalizeStage(m_runtime, inputPath, outputPath, [&]()
    {
        image = prepareImage(inputPath, outputPath, false);
    });
}

bool ImageNormalizer::cropStandaloneImage(const std::string& inputPath, const std::string& outputPath,
                                          PreparedImage& image, StandaloneTimings& timings)
{
    BenchmarkTimer timer(&timings.cropMs);
    return normalizeStage(m_runtime, inputPath, outputPath, [&]()
    {
        cropImage(image);
    });
}

bool ImageNormalizer::saveStandaloneImage(const std::string& inputPath, const std::string& outputPath,
                                          PreparedImage& image, StandaloneTimings& timings)
{
    BenchmarkTimer timer(&timings.encodeWriteMs);
    return normalizeStage(m_runtime, inputPath, outputPath, [&]()
    {
        const auto format = imageFormat(outputPath);
        saveImage(outputPath, image, standaloneWriteParams(format), nullptr, format == ".png", nullptr);
    });
}

bool ImageNormalizer::prepareLibraryImage(const std::string &inputPath, const std::string &outputPath,
                                          PreparedImage &image, StandaloneTimings &timings, std::size_t readLimit)
{
    const bool prepared = [&]()
    {
        BenchmarkTimer timer(&timings.readDecodeMs);
        return normalizeStage(m_runtime, inputPath, outputPath, [&]()
        {
            image = prepareImage(inputPath, outputPath, true);
        });
    }();
    if (prepared && readLimit)
    {
        BenchmarkTimer timer(&timings.cropMs);
        precomputeCover(image, readLimit);
    }
    return prepared;
}

bool ImageNormalizer::saveLibraryImage(const std::string &inputPath, const std::string &outputPath, PreparedImage &image,
                                       const LibraryEncodingOptions &encoding, cv::Mat &storedPixels, StandaloneTimings &timings)
{
    BenchmarkTimer timer(&timings.encodeWriteMs);
    return normalizeStage(m_runtime, inputPath, outputPath, [&]()
    {
        const auto params = image.copyOriginal ? std::vector<int>{} : libraryWriteParams(imageFormat(outputPath), encoding);
        saveImage(outputPath, image, params, &storedPixels, false, nullptr);
    });
}

void ImageNormalizer::preencodeLibraryImage(const std::string &outputPath, PreparedImage &image,
                                            const LibraryEncodingOptions &encoding)
{
    if (!encodeImage(outputPath, image, libraryWriteParams(imageFormat(outputPath), encoding)))
    {
        std::vector<std::uint8_t>().swap(image.bytes);
    }
}

cv::Mat ImageNormalizer::processToMat(const std::string& inputPath)
{
    const auto ext = imageFormat(inputPath);
    if (ext == ".jxl" || ext == ".avif")
    {
        auto image = prepareImage(inputPath, {}, false);
        cropImage(image);
        return image.pixels;
    }
    cv::Mat src = imreadUnicode(inputPath, cv::IMREAD_COLOR);
    if (src.empty())
    {
        return {};
    }
    return normalize(src);
}

cv::Mat ImageNormalizer::normalize(const cv::Mat& src, [[maybe_unused]] std::optional<CropTrace> *deferredTrace,
                                   const cv::Mat &precomputedCover, ImageSource *source)
{
    if (!source && src.cols == m_targetWidth && src.rows == m_targetHeight)
    {
        return src;
    }
    const cv::Size target(m_targetWidth, m_targetHeight);
    const auto dimensions = coverDimensions(source ? source->metadata().size() : src.size());
    if (dimensions.width > 1'000'000 || dimensions.height > 1'000'000)
    {
        throw std::runtime_error("normalized cover dimension exceeds 1 million pixels");
    }
    const cv::Size size = dimensions;
    const cv::Mat covered = source ? cv::Mat{} : precomputedCover.empty() ? resizeToCover(src) : precomputedCover;
    const auto crop = [&](cv::Rect roi)
    {
        return source ? source->scaledWindow(size, roi, imageRead(m_runtime, m_threads))
                      : covered(roi).clone();
    };
#if MOSAICRAFT_SMART_CROP
    if (m_smartCrop && size != target)
    {
        const auto start = std::chrono::steady_clock::now();
        auto analysis = m_smartCrop(src);
        if (m_smartStats)
        {
            m_smartStats->saliencyMs += analysis.saliencyMs;
            m_smartStats->faceMs += analysis.faceMs;
            m_smartStats->optimizedCudaInputs += analysis.optimizedCudaInputs;
            m_smartStats->cudaTiming.merge(analysis.cudaTiming);
            m_smartStats->inferenceMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        }
        const auto decision = chooseSmartCrop(size, target, analysis);
        // Benchmark the actual selected ROI without adding fields to the public response.
        static const bool trace = []
        {
            const char *setting = std::getenv("MOSAICRAFT_SMART_CROP_TRACE_ROI");
            return setting && std::string_view(setting) == "1";
        }();
        bool precisionTrace = false;
#if MOSAICRAFT_SMART_CROP_CUTLASS
        precisionTrace = crop::precisionTraceEnabled();
#endif
        if (trace || precisionTrace)
        {
            CropTrace entry{size, decision.roi};
            if (precisionTrace)
            {
                entry.source = src.size();
                entry.foreground = std::move(analysis.foreground);
                entry.faces = std::move(analysis.faces);
            }
            if (deferredTrace)
            {
                // Report only the ordered writer's output, not speculative successors.
                *deferredTrace = std::move(entry);
            }
            else
            {
                entry.emit();
            }
        }
        if (m_smartStats)
        {
            const bool moved = decision.roi.x != (size.width - target.width) / 2 ||
                               decision.roi.y != (size.height - target.height) / 2;
            m_smartStats->facesFound += decision.faceFound;
            m_smartStats->mainFaceClipped += decision.mainFaceClipped;
            m_smartStats->moved += moved;
            m_smartStats->centered += !moved;
        }
        return crop(decision.roi);
    }
#endif
    return source ? crop({(size.width - target.width) / 2, (size.height - target.height) / 2,
                          target.width, target.height}) : centerCrop(covered);
}

bool ImageNormalizer::requiresSmartCrop(cv::Size input) const noexcept
{
    if (!m_smartCrop || input.empty())
    {
        return false;
    }
    const auto size = coverDimensions(input);
    return size.width > m_targetWidth || size.height > m_targetHeight;
}

cv::Size2d ImageNormalizer::coverDimensions(cv::Size input) const noexcept
{
    // 计算缩放因子：取两轴中较大的那个，确保缩放后两个方向都 ≥ 目标尺寸
    const double scale = std::max(static_cast<double>(m_targetWidth) / input.width,
                                  static_cast<double>(m_targetHeight) / input.height);
    return {std::ceil(input.width * scale), std::ceil(input.height * scale)};
}

cv::Mat ImageNormalizer::resizeToCover(const cv::Mat& src)
{
    const auto [width, height] = coverDimensions(src.size());
    if (width > 1000000 || height > 1000000 || !validImageSize(static_cast<int64_t>(width), static_cast<int64_t>(height)))
    {
        throw std::runtime_error("normalized cover image exceeds 100 million pixels");
    }
    int newW = static_cast<int>(width);
    int newH = static_cast<int>(height);

    // 保证像素精度：缩放后尺寸可能因取整略小，向上补 1
    if (newW < m_targetWidth)
    {
        newW = m_targetWidth;
    }
    if (newH < m_targetHeight)
    {
        newH = m_targetHeight;
    }

    cv::Mat result;
    // INTER_AREA 对缩小图像质量最好；对放大退化为 INTER_NEAREST（一般不应放大）
    cv::resize(src, result, cv::Size(newW, newH), 0, 0, cv::INTER_AREA);

    return result;
}

cv::Mat ImageNormalizer::centerCrop(const cv::Mat& src)
{
    // 计算裁剪起点：居中偏移
    int x = (src.cols - m_targetWidth) / 2;
    int y = (src.rows - m_targetHeight) / 2;

    // 防止因取整误差导致越界
    if (x < 0)
    {
        x = 0;
    }
    if (y < 0)
    {
        y = 0;
    }

    cv::Rect roi(x, y, m_targetWidth, m_targetHeight);

    // clone() 确保返回连续内存的图像，与原始 Mat 解耦
    return src(roi).clone();
}

} // namespace mosaicraft
