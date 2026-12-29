#pragma once

#include "core/mosaic/MosaicPlanning.h"
#include "core/library/storage/Database.h"

namespace mosaicraft
{
struct LibraryStitchOptions
{
    std::string aspect;
    int columns = 0;
};

struct LibraryStitchLayout
{
    std::vector<ImageRecord> ordered;
    std::string version;
    int columns = 0, rows = 0;
    int tileWidth = 0, tileHeight = 0;
    int width() const { return columns * tileWidth; }
    int height() const { return rows * tileHeight; }
};

struct LibraryStitchRequest
{
    std::string dbPath, outputPath, version, format;
    LibraryStitchOptions layout;
    int quality = 100, pngLevel = 6, threads = 0;
    bool thumbnail = false, overwrite = false;
};

inline constexpr int kLibraryStitchBackground = 64;

ServiceResult planLibraryStitch(const std::string &dbPath, const LibraryStitchOptions &options,
                               LibraryStitchLayout &layout);
ServiceResult exportLibraryStitch(const LibraryStitchRequest &request, RuntimeContext &runtime,
                                 LibraryStitchLayout *completed = nullptr);
bool planLibraryStitchOutput(const LibraryStitchLayout &layout, const std::string &path,
                             const std::string &format, detail::OutputPlan &output, std::string &error);
cv::Mat renderLibraryStitchPreview(const LibraryStitchLayout &layout, const cv::Rect &cells, int maxEdge,
                                  RuntimeContext *runtime = nullptr);
} // namespace mosaicraft
