#include "InspectService.h"

#include "core/features/ColorDistribution.h"
#include "core/library/storage/Database.h"
#include "core/features/FeatureUtils.h"
#include "core/mosaic/MosaicService.h"
#include "core/image/ImageSource.h"

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <cmath>

namespace mosaicraft
{

InspectResult InspectService::inspect(const InspectRequest& request) const
{
    InspectResult out;
    out.imagePath = request.imagePath;
    if (request.imagePath.empty())
    {
        out.status = ServiceResult::failure(1, "imagePath is required");
        return out;
    }

    cv::Mat native;
    try
    {
        auto source = openImageSource(request.imagePath);
        const auto &meta = source->metadata();
        const auto size = meta.size();
        out.width = size.width;
        out.height = size.height;
        if (meta.supportsEfficientRegionRead || meta.bytes() > ImageRead{}.budget())
        {
            native = source->scaledWindow({180, 320}, {0, 0, 180, 320});
        }
        else
        {
            cv::resize(source->readRegion({{}, size}), native, {180, 320}, 0, 0, cv::INTER_LINEAR);
        }
    }
    catch (const std::exception &error)
    {
        out.status = ServiceResult::failure(1, "cannot read image: " + request.imagePath + " (" + error.what() + ")");
        return out;
    }

    cv::Mat lab;
    cv::cvtColor(native, lab, cv::COLOR_BGR2Lab);
    cv::Scalar m = cv::mean(lab);
    out.avgL = m[0];
    out.avgA = m[1];
    out.avgB = m[2];
    out.edgeDensity = computeEdgeDensity(native);

    auto lbp = computeLBPHistogram(native);
    for (float v : lbp)
    {
        if (v > 0) out.lbpEntropy -= v * std::log2(v);
    }

    Database db(resolveDbPathForService(request.dbPath), Database::OpenMode::Existing);
    if (db.isOpen())
    {
        out.databaseAvailable = true;
        out.databaseTotal = db.totalCount();
        out.candidateMinL = out.avgL - 20.0;
        out.candidateMaxL = out.avgL + 20.0;
        auto candidates = db.queryIdsByLRange(out.candidateMinL, out.candidateMaxL, 200, false);
        out.candidateCount = static_cast<int>(candidates.size());

        auto all = db.metadataRecords();
        if (!all.empty())
        {
            out.libraryMinL = 255.0;
            out.libraryMaxL = 0.0;
            double sumL = 0.0;
            for (const auto& r : all)
            {
                out.libraryMinL = std::min(out.libraryMinL, r.avgL);
                out.libraryMaxL = std::max(out.libraryMaxL, r.avgL);
                sumL += r.avgL;
                if (lightnessBand(r.avgL) == 0)
                {
                    out.libraryDark++;
                }
                else if (lightnessBand(r.avgL) == 1)
                {
                    out.libraryMid++;
                }
                else
                {
                    out.libraryBright++;
                }
            }
            out.libraryAvgL = sumL / all.size();
        }
    }

    out.status = ServiceResult::success("inspect completed");
    return out;
}

} // namespace mosaicraft
