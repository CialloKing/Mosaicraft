#pragma once
#include "core/library/BuildService.h"
#include "ImageNormalizer.h"
#include <cstdint>
#include <filesystem>
#include <utility>
namespace mosaicraft
{
int normalizationWorkerCount(int requestedThreads);
ServiceResult normalizeImages(const BuildRequest &request, RuntimeContext &runtime);
// Keep environment-based experiment selection confined to the legacy CLI benchmark path.
std::optional<ServiceResult> runCliSmartCropExperiment(const BuildRequest &request, RuntimeContext &runtime);

namespace detail
{
// Returns false for an incomplete traversal. An unreadable root is never an empty source.
bool scanSourceImages(const std::filesystem::path &root, bool recursive, RuntimeContext &runtime,
                      const std::function<void(const std::filesystem::directory_entry &)> &collect);
using NormalizePaths = std::pair<std::string, std::string>;
inline constexpr std::size_t kDualVulkanMaxPixels = 4ull * 1024 * 1024;
struct DualCropLibraryOutput
{
    const LibraryEncodingOptions &encoding;
    std::function<void(std::size_t, cv::Mat)> accept;
};
void runSmartCropPipeline(ImageNormalizer &normalizer, std::size_t count,
                          const std::function<NormalizePaths(std::size_t)> &paths,
                          const std::function<void(bool)> &complete, ImageNormalizer::StandaloneTimings &timings,
                          std::size_t queueBytes = 0);
void runDualSmartCropPipeline(ImageNormalizer &cuda, ImageNormalizer &vulkan, std::size_t count,
                              const std::function<NormalizePaths(std::size_t)> &paths,
                              const std::function<void(bool)> &complete, ImageNormalizer::StandaloneTimings &timings,
                              std::size_t queueBytes = 0,
                              std::size_t vulkanMaxPixels = kDualVulkanMaxPixels,
                              const DualCropLibraryOutput *library = nullptr);
}
}
