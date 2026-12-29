#pragma once

#include "core/runtime/BenchmarkTimer.h"
#include "core/image/ImageSource.h"
#include "core/library/LibraryEncodingOptions.h"
#include <functional>
#include <opencv2/core.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace mosaicraft
{
class RuntimeContext;
class ImageFile;
struct SmartCropAnalysis;
struct SmartCropStats;

// ImageNormalizer — 将任意尺寸/格式的图片归一化为统一规格（默认 180×320）。
// 算法：等比缩放至覆盖目标尺寸 → 中心裁剪，保证无拉伸、无黑边。
class ImageNormalizer
{
public:
    struct WriteError : std::runtime_error
    {
        using std::runtime_error::runtime_error;
    };
    using SmartAnalysis = std::function<SmartCropAnalysis(const cv::Mat &)>;

    // 默认目标尺寸与 Mosaicraft 图库规格一致
    explicit ImageNormalizer(int targetWidth = 180, int targetHeight = 320,
                             SmartAnalysis smartCrop = {}, SmartCropStats *stats = nullptr, RuntimeContext *runtime = nullptr,
                             int threads = 0);

    // 同尺寸、同格式时原字节保存；否则缩放、裁剪后编码。
    // storedPixels 按需返回实际保存内容的解码像素，供特征流水线使用。
    // 成功返回 true，失败返回 false（并输出错误信息到 stderr）
    bool process(const std::string& inputPath, const std::string& outputPath,
                 const std::vector<int>& writeParams = {}, cv::Mat* storedPixels = nullptr);

    // 建库和追加共用输出格式与签名校验。
    struct LibraryTimings
    {
        BenchmarkSample normalize, encode, write;

        void merge(const LibraryTimings &other)
        {
            normalize.merge(other.normalize);
            encode.merge(other.encode);
            write.merge(other.write);
        }
    };
    static std::string standaloneOutputPath(const std::string &path);
    static std::string libraryOutputExtension(const std::string& inputPath);
    // 原地入库预检可检测是否必须写出修复后的 PNG，常规读取仍要求文件本身可解码。
    static cv::Mat readLibrarySource(const std::string& inputPath, bool* requiresPngRewrite = nullptr);
    bool processLibraryImage(const std::string& inputPath, const std::string& outputPath,
                             const LibraryEncodingOptions& encoding, cv::Mat* storedPixels, LibraryTimings* timings);
    struct StandaloneTimings
    {
        double readDecodeMs = 0, cropMs = 0, encodeWriteMs = 0, waitInputMs = 0, waitOutputMs = 0;
        double decodeWaitMs = 0;
        double dualOverlapMs = 0;
        std::size_t dualPendingPeak = 0, dualQueuePeakBytes = 0;
    };
    struct CropTrace
    {
        cv::Size covered;
        cv::Rect roi;
        cv::Size source;
        cv::Mat foreground;
        std::vector<cv::Rect2d> faces;
        void emit(const std::string &outputPath = {}) const;
    };
    struct PreparedImage
    {
        cv::Mat pixels;
        std::vector<uint8_t> bytes;
        bool copyOriginal = false;
        bool sameFile = false;
        std::optional<CropTrace> cropTrace;
        cv::Mat covered;
        std::shared_ptr<ImageSource> source;
        std::shared_ptr<ImageFile> originalFile;

        std::size_t bufferBytes() const;
    };
    bool processStandaloneImage(const std::string& inputPath, const std::string& outputPath,
                                cv::Mat* storedPixels = nullptr, StandaloneTimings* timings = nullptr);
    bool prepareStandaloneImage(const std::string& inputPath, const std::string& outputPath,
                                PreparedImage& image, StandaloneTimings& timings);
    bool cropStandaloneImage(const std::string& inputPath, const std::string& outputPath,
                             PreparedImage& image, StandaloneTimings& timings);
    bool saveStandaloneImage(const std::string& inputPath, const std::string& outputPath,
                             PreparedImage& image, StandaloneTimings& timings);
    bool prepareLibraryImage(const std::string &inputPath, const std::string &outputPath,
                             PreparedImage &image, StandaloneTimings &timings, std::size_t readLimit = 0);
    bool saveLibraryImage(const std::string &inputPath, const std::string &outputPath, PreparedImage &image,
                          const LibraryEncodingOptions &encoding, cv::Mat &storedPixels, StandaloneTimings &timings);
    static void preencodeLibraryImage(const std::string &outputPath, PreparedImage &image,
                                      const LibraryEncodingOptions &encoding);
    std::size_t standaloneOutputPixelBytes() const;
    bool requiresSmartCrop(cv::Size input) const noexcept;

    // 返回归一化后的 cv::Mat（不写磁盘），供流水线使用
    cv::Mat processToMat(const std::string& inputPath);

    // 等比缩放：使图像刚好覆盖目标尺寸
    cv::Mat resizeToCover(const cv::Mat& src);
    // 中心裁剪到精确的目标尺寸
    cv::Mat centerCrop(const cv::Mat& src);

private:
    bool processImpl(const std::string& inputPath, const std::string& outputPath,
                     const std::vector<int>& writeParams, cv::Mat* storedPixels, bool compactPng,
                     const LibraryEncodingOptions* encoding = nullptr, LibraryTimings* timings = nullptr,
                     StandaloneTimings* standalone = nullptr);
    PreparedImage prepareImage(const std::string& inputPath, const std::string& outputPath, bool library);
    void precomputeCover(PreparedImage &image, std::size_t readLimit);
    void cropImage(PreparedImage& image);
    void saveImage(const std::string& outputPath, PreparedImage& image, const std::vector<int>& writeParams,
                   cv::Mat* storedPixels, bool compactPng, LibraryTimings* timings);
    cv::Mat normalize(const cv::Mat& src, std::optional<CropTrace> *deferredTrace = nullptr,
                      const cv::Mat &precomputedCover = {}, ImageSource *source = nullptr);
    cv::Size2d coverDimensions(cv::Size input) const noexcept;
    int m_targetWidth;
    int m_targetHeight;
    SmartAnalysis m_smartCrop;
    SmartCropStats *m_smartStats;
    RuntimeContext *m_runtime;
    int m_threads;
};

} // namespace mosaicraft
