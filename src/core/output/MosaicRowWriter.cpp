#include "MosaicRowWriter.h"
#include "core/output/writers/BigTiffWriter.h"
#include "core/output/writers/JpgStreamWriter.h"
#include "core/output/writers/PngStreamWriter.h"
#include "core/runtime/RuntimeContext.h"
#include "core/runtime/WorkerPool.h"

#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <iostream>
#include <stdexcept>

namespace mosaicraft::output_detail
{
MosaicRowWriter::MosaicRowWriter(const MosaicEngine::Config &config, const detail::OutputPlan &plan,
                                 const OutputBudget &budget, OutputStats &stats, RuntimeContext *runtime,
                                 WorkerPool *pool, int quality, bool rgbOutput)
    : config(config), plan(plan), budget(budget), stats(stats), runtime(runtime), pool(pool),
      quality(quality), rgbOutput(rgbOutput)
{
}

MosaicRowWriter::~MosaicRowWriter() = default;

void MosaicRowWriter::encodedRows(int rows) const
{
    const int height = plan.height;
    if (runtime)
    {
        runtime->advance("output_rows", rows, height, "rows", rows == height);
    }
}

void MosaicRowWriter::openWriter()
{
    const auto &format = plan.format;
    const int width = plan.width, height = plan.height;
    const bool stream = budget.stream;
    if (format == "png")
    {
        const bool fixedSub = stream && MOSAICRAFT_TRIAL_PNG_SUB && config.pngCompressionLevel == 1;
        if (budget.png.workers)
        {
            try
            {
                parallelPng = std::make_unique<ParallelPngWriter>(stats.path, width, height,
                                                                config.pngCompressionLevel, fixedSub, budget.png, *pool);
            }
            catch (const std::bad_alloc &)
            {
                // 并行写入器在打开文件前分配缓冲，失败可以安全回退。
            }
            if (parallelPng)
            {
                stats.pngWorkerSlots = budget.png.workers;
                stats.pngBufferBytes = budget.png.bufferBytes;
                std::cout << "  PNG compression workers: " << stats.pngWorkerSlots << std::endl;
                return;
            }
        }
        stats.pngWorkerSlots = 1;
        // 显式提高压缩级别时保留自适应滤波以优先文件大小。
        png = std::make_unique<PngStreamWriter>(stats.path, width, height, config.pngCompressionLevel,
            fixedSub ? PNG_FILTER_SUB : PNG_ALL_FILTERS,
            stream && MOSAICRAFT_TRIAL_PNG_FINAL_FLUSH);
    }
    else if (format == "jpg")
    {
        jpg = std::make_unique<JpgStreamWriter>(stats.path, width, height, quality);
    }
    else
    {
        tiff = std::make_unique<BigTiffWriter>(stats.path, width, height, true, MOSAICRAFT_TRIAL_TIFF_STRIPS);
    }
}

void MosaicRowWriter::writeRows(const cv::Mat &rows, int offset)
{
    const int rgbRows = budget.rgbRows;
    const bool stream = budget.stream;
    if (parallelPng)
    {
        const auto codecStart = now();
        parallelPng->writeRows(rows.data, rows.step, rows.rows);
        stats.codecMs += elapsed(codecStart);
        return;
    }
    if (png)
    {
        const auto encodeRows = [&](const cv::Mat &pixels)
        {
            const auto codecStart = now();
            const bool ok = png->writeRows(pixels.data, pixels.step, pixels.rows);
            stats.codecMs += elapsed(codecStart);
            if (!ok)
            {
                throw std::runtime_error("PNG rows write failed");
            }
        };
        if (rgbOutput)
        {
            encodeRows(rows);
            if (!stream)
            {
                encodedRows(offset + rows.rows);
            }
        }
        else
        {
            for (int y = 0; y < rows.rows; y += rgbRows)
            {
                const int count = std::min(rgbRows, rows.rows - y);
                const auto colorStart = now();
                cv::cvtColor(rows.rowRange(y, y + count), rgb, cv::COLOR_BGR2RGB);
                stats.colorMs += elapsed(colorStart);
                encodeRows(rgb);
                if (!stream)
                {
                    encodedRows(offset + y + count);
                }
            }
        }
        return;
    }
    for (int y = 0; y < rows.rows; ++y)
    {
        // TIFF 行接口内部完成转换，避免在公共流程中再转换一次。
        const auto colorStart = now();
        if (!tiff)
        {
            cv::cvtColor(rows.row(y), rgb, cv::COLOR_BGR2RGB);
        }
        stats.colorMs += elapsed(colorStart);
        const auto codecStart = now();
        const bool ok = jpg ? jpg->writeRow(rgb.data) : tiff->writeRow(offset + y, rows.ptr<uint8_t>(y));
        stats.codecMs += elapsed(codecStart);
        if (!ok)
        {
            throw std::runtime_error("image row write failed");
        }
    }
}

void MosaicRowWriter::finish()
{
    stats.rowCodec = parallelPng || png || jpg || tiff;
    stats.rowColorConversion = (png && !rgbOutput) || jpg;
    if (runtime && stats.rowCodec)
    {
        runtime->stage("finishing_encoding");
    }
    const auto closeStart = now();
    if ((parallelPng && !parallelPng->close()) || (png && !png->close()) ||
        (jpg && !jpg->close()) || (tiff && !tiff->close()))
    {
        throw std::runtime_error("image close failed");
    }
    parallelPng.reset();
    tiff.reset();
    stats.encodingMs += elapsed(closeStart);
}
} // namespace mosaicraft::output_detail
