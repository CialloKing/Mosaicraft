#include "BatchProcessor.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/runtime/WorkerPool.h"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>
#include <atomic>
#include <vector>

namespace mosaicraft
{

namespace fs = std::filesystem;

BatchProcessor::BatchProcessor(ImageNormalizer& normalizer, int threadCount)
    : m_normalizer(normalizer)
    , m_threadCount(static_cast<int>(cpuLimit(threadCount)))
{
}

int BatchProcessor::process(const std::string& inputDir, const std::string& outputDir)
{
    // 1. 收集所有图片文件
    std::vector<std::string> files = collectFiles(inputDir);
    if (files.empty())
    {
        std::cerr << "No supported images found in: " << inputDir << std::endl;
        return 0;
    }

    std::cout << "Found " << files.size() << " image(s) in " << inputDir << std::endl;

    // 2. 确保输出目录存在
    std::error_code ec;
    fs::create_directories(u8path(outputDir), ec);
    if (ec)
    {
        std::cerr << "Cannot create output directory: " << outputDir << std::endl;
        return 0;
    }

    // 3. 多线程处理
    int total = processFiles(files, outputDir);

    std::cout << "Done: " << total << " / " << files.size() << " processed" << std::endl;
    return total;
}

std::vector<std::string> BatchProcessor::collectFiles(const std::string& dir)
{
    std::vector<std::string> files;
    const auto& exts = supportedExtensions();

    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(u8path(dir), ec))
    {
        if (!entry.is_regular_file())
        {
            continue;
        }

        std::string ext = entry.path().extension().string();
        // 转小写比较
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        if (std::find(exts.begin(), exts.end(), ext) != exts.end())
        {
            files.push_back(pathToUtf8(entry.path()));
        }
    }

    // 按路径排序，保证输出顺序可预期
    std::sort(files.begin(), files.end());
    return files;
}

int BatchProcessor::processFiles(const std::vector<std::string>& files,
                                  const std::string& outputDir)
{
    if (files.empty())
    {
        return 0;
    }
    // 由共享工作池领取下一张，避免大图拖住固定分组，并与同进程任务共用并发配额。
    WorkerPool workers(static_cast<unsigned>(std::min<size_t>(m_threadCount, files.size())));
    std::atomic<int> total{0};
    workers.run(files.size(), [&](size_t index)
    {
        const auto &input = files[index];
        const auto output = u8path(outputDir) / u8path(input).filename();
        if (m_normalizer.process(input, ImageNormalizer::standaloneOutputPath(pathToUtf8(output))))
        {
            total.fetch_add(1, std::memory_order_relaxed);
        }
    });
    return total.load(std::memory_order_relaxed);
}

const std::vector<std::string>& BatchProcessor::supportedExtensions()
{
    // 静态常量：程序生命周期内只初始化一次
    static const std::vector<std::string> exts = {
        ".jpg", ".jpeg", ".png", ".webp", ".bmp", ".tiff", ".tif", ".jxl", ".avif"
    };
    return exts;
}

} // namespace mosaicraft
