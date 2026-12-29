#pragma once

#include "core/output/avif/AvifGridPlanner.h"
#include "core/mosaic/matching/MatchingBatch.h"
#include "core/output/OutputPlan.h"
#include "core/mosaic/matching/SelectionPolicy.h"
#include "core/runtime/ExecutionOptions.h"

#include <iostream>
#include <atomic>
#include <cstdint>
#include <optional>
#include <string>

namespace mosaicraft
{
class RuntimeContext;
struct MosaicSelection;
struct PreviewWorkspace;
class FeatureIndex;
struct LibraryIndexSession
{
    std::string database, device;
    std::shared_ptr<FeatureIndex> index;
    LibraryFeatureStore::Reader::Session features;
};

class MosaicEngine
{
public:
    struct Config
    {
        OutputMode outputMode = OutputMode::Image;
        BackendPolicy backend = BackendPolicy::Auto;
        std::string device = "auto";
        ScoreMode scoreMode = ScoreMode::Fast;
        std::optional<uint32_t> seed;
        int threads = 0;
        bool deferUsage = false; // 原子发布成功后才提交最终排列的使用统计。
        int tileW = 9;          // 默认 9×16（图库 180×320 的等比缩小），最大化 tile 数量
        int tileH = 16;
        int candidates = 150;  // 105K图库 sweep: 150≈200≈300, 最佳平衡点
        double lRange = 20.0;
        double usePenalty = 0.0;

        // 匹配前的目标像素尺寸，0 表示自动；百分比与显式像素尺寸互斥。
        int outW = 0;
        int outH = 0;
        int64_t targetPercentMilli = 0; // 0 不指定；50% 表示为 50000。

        // 原生 tile 尺寸（每个 tile 的输出像素尺寸，默认与图库归一化规格 180×320 一致）
        int nativeTileW = 180;   // 输出 tile 尺寸（与图库归一化尺寸匹配）
        int nativeTileH = 320;
        bool outputTileExplicit = false; // 即使显式值恰好等于默认值，也不按图库方向旋转。

        // 五特征权重（Grid4x4 最重，结构匹配核心；Edge 辅助过滤纹理）
        double labWeight  = 0.20;
        double gridWeight = 0.45;
        double tinyWeight = 0.25;
        double edgeWeight = 0.05;
        double lbpWeight  = 0.05;

        // 邻域去重：滑动窗口内频率分级惩罚（1次轻罚/2次中罚/3+次重罚）
        int neighborWindow = 0;    // 邻域窗口：0=自动（≥2×tilesX），覆盖垂直邻域
        double neighborPenalty = 100.0;  // 基础惩罚值

        // Top-N 随机：>1 从 Top-N 选最优打破纯色区规则图案
        int topNRandom = 10;        // 随机选取池大小：增加多样性

        bool useGpu = true;
        bool generatePreview = false; // 单图输出时同步生成面积平均 JPEG 预览，默认关闭。
        std::optional<int> jpegQuality; // 通用编码质量（1～100）；未指定时由最终输出格式决定。
        int  jxlEffort = 3;          // JPEG XL 编码力度（1-10）
        std::string outputFormat = "jpg";  // 输出格式：jpg / png / webp / tiff / jxl / avif
        bool   formatExplicit = false;    // 用户是否显式选格式；推导格式不能改变此标志。

        double overlayStrength = 0.0;      // 处理后的基础图透明叠加强度，0 关闭，1 完全显示基础图。

        // Benchmark：输出各阶段耗时与统计（用于性能分析）
        bool benchmark = false;

        // 自适应特征权重：根据 tile 内容动态调整五特征权重（实验选项）
        bool adaptiveWeights = false;

        // 质量分析：生成后输出匹配报告 + 热力图
        bool analyze = false;

        // 目标图上采样因子：>1 时先将原图放大 n×，再以 tileW×tileH 格分割
        // 2× = 4× tile 密度，输出分辨率不变（配合 nativeTile 等比缩小）
        int pngCompressionLevel = 6;  // 成品 PNG 默认兼顾压缩耗时和体积。
        AvifEncodingOptions avif;
        std::string writeMode = "auto";  // 写入模式：auto(内存自适应) / stream(低内存) / batch(缓冲)

        int qualityFor(const std::string &format) const
        {
            return jpegQuality.value_or(detail::defaultOutputQuality(format));
        }

        void print() const
        {
            std::cout << "  tile: " << tileW << "x" << tileH
                      << "  candidates: " << candidates
                      << "  L range: " << lRange
                      << "  quality: " << qualityFor(outputFormat)
                      << "  format: " << outputFormat;
            if (outputFormat == "png")
                std::cout << "(z" << pngCompressionLevel;
            if (writeMode != "auto")
                std::cout << "/" << writeMode;
            if (outputFormat == "png")
                std::cout << ")";
            std::cout << ("  output: " + outputModeName(outputMode)) << (generatePreview ? "  preview: on" : "")
                      << std::endl;
            std::cout << "  weights: LAB=" << labWeight
                      << " Grid=" << gridWeight
                      << " Tiny=" << tinyWeight
                      << " Edge=" << edgeWeight
                      << " LBP=" << lbpWeight
                      << "  penalty=" << usePenalty
                      << "  overlay=" << overlayStrength
                      << std::endl;
        }
    };

    explicit MosaicEngine(LibraryIndexSession *session = nullptr) : m_indexSession(session)
    {
    }

    bool generate(const std::string &targetPath, const std::string &dbPath, const std::string &outputPath,
                  const Config &config, RuntimeContext &runtime);

    bool generate(const std::string& targetPath,
                  const std::string& dbPath,
                  const std::string& outputPath,
                  const Config& config);
    bool generate(const std::string& targetPath,
                  const std::string& dbPath,
                  const std::string& outputPath);

    bool preview(const std::string &targetPath, const std::string &dbPath, const Config &config, uint32_t seed,
                 PreviewWorkspace &workspace, const std::atomic_bool &canceled, MosaicSelection &result,
                 RuntimeContext &runtime);
    bool renderSelection(const std::string &targetPath, const std::string &dbPath, const std::string &outputPath,
                         const Config &config, const MosaicSelection &selection, RuntimeContext &runtime);
    static std::string matchingKey(const Config &config);
    static bool selectionCurrent(const std::string &targetPath, const std::string &dbPath,
                                 const Config &config, const MosaicSelection &selection);

  private:
    struct Generation;
    bool generateAttempt(const std::string &targetPath, const std::string &dbPath, const std::string &outputPath,
                         const Config &config, RuntimeContext &runtime, const char *&vulkanFallback);
    friend struct MatchingAccess;
    std::optional<MatchingLimits> m_limits;
    bool m_fixedSeed = false;
    uint32_t m_seed = 0;
    bool m_matchOnly = false;
    SelectionOptions m_selectionOptions;
    std::vector<SelectionDiagnostic> *m_selectionObserver = nullptr;
    std::vector<int> *m_selectedObserver = nullptr;
    MosaicSelection *m_preview = nullptr;
    const MosaicSelection *m_renderSelection = nullptr;
    LibraryIndexSession *m_indexSession = nullptr;
    PreviewWorkspace *m_previewWorkspace = nullptr;
    const std::atomic_bool *m_cancelPreview = nullptr;
    size_t m_compatibleFeatureImages = 0;
    size_t m_compatibleScoreTiles = 0;
    size_t m_compatibleTemporaryBytes = 0;
};

} // namespace mosaicraft
