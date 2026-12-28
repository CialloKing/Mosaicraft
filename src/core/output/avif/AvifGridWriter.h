#pragma once

#include "core/AvifWriter.h"
#include "core/AvifTileEncoder.h"

#include <cstdint>
#include <iosfwd>
#include <vector>

namespace mosaicraft::avifWriter
{
struct GridTasks
{
    std::vector<unsigned> encode, nextBlock;
};

uint64_t gridDataStart(size_t items);
GridTasks groupMaterials(const AvifGridPlan &plan, const AvifMaterialId &materialAt, RuntimeContext *runtime);
EncodedAvifTile encodeItem(const cv::Mat &rgb, const AvifGridPlan &plan,
                           const AvifEncodingOptions &options, int quality);
void encodeGrid(std::fstream &file, const AvifGridPlan &plan, const AvifEncodingOptions &options,
                int quality, const AvifRender &render, RuntimeContext *runtime, const AvifMaterialId &materialAt,
                const AvifReuseFailures &reuseFailures, AvifOutputStats &stats);
} // namespace mosaicraft::avifWriter
