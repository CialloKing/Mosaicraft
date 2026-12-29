#pragma once

#include "MosaicService.h"
#include "core/output/OutputPlan.h"
#include <optional>
#include <vector>

namespace mosaicraft
{
class Database;

struct TargetGeometry
{
    int width = 0, height = 0;
    int columns = 0, rows = 0;
};

bool resolveTargetGeometry(int width, int height, const MosaicEngine::Config &config,
                           TargetGeometry &geometry, std::string &error);
void resizeTarget(cv::Mat &target, const TargetGeometry &geometry);
void padTarget(cv::Mat &target, const MosaicEngine::Config &config, int columns, int rows);
bool readLibraryDimensions(Database &database, int &width, int &height);
bool orientOutputTile(MosaicEngine::Config &config, int libraryWidth, int libraryHeight);

struct ByteRange
{
    uint64_t low = 0, high = 0;
};

struct MosaicPlan
{
    TargetGeometry target;
    detail::OutputPlan output;
    int sourceWidth = 0, sourceHeight = 0;
    int libraryWidth = 0, libraryHeight = 0, libraryCount = 0;
    uint64_t rawBytes = 0, files = 0;
    std::string sourceFormat, mode, writeMode;
    ByteRange matchingRam, writingRam, fileBytes;
    std::optional<ByteRange> matchingVram;
    std::optional<AvifGridPlan> avif;
    std::vector<std::string> warnings;
};

ServiceResult planMosaic(MosaicRequest request, MosaicPlan &plan, const MosaicSelection *selection = nullptr,
                         RuntimeContext *runtime = nullptr);

struct FileSizeSample
{
    ByteRange bytes;
    uint64_t pixels = 0;
    int regions = 0;
};

ServiceResult sampleMosaicSize(const MosaicRequest &request, const MosaicSelection &selection,
                               FileSizeSample &sample, RuntimeContext *runtime = nullptr);
} // namespace mosaicraft
