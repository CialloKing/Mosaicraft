#pragma once
#include "core/preview/EditorSession.h"
#include "core/output/MosaicOutput.h"
#include "core/mosaic/MosaicService.h"
#include "json.hpp"

namespace mosaicraft
{
struct ProjectRequest
{
    std::string projectPath, outputPath;
    MosaicEngine::Config config;
    bool deep = false, overwrite = false, resourceMonitor = false;
    bool outputTileExplicit = false, blendExplicit = false;
    int zipCompressionLevel = 0;
};

class ProjectService
{
  public:
    nlohmann::json info(const std::string &input) const;
    ServiceResult check(const ProjectRequest &request, RuntimeContext &runtime) const;
    EditorPreviewResult preview(const ProjectRequest &request, RuntimeContext &runtime, int memoryPercent,
                                cv::Size viewportPixels, const EditorPreviewSnapshot *saved = nullptr) const;
    ServiceResult pack(const ProjectRequest &request, RuntimeContext &runtime,
                       const std::function<void()> &beforeFinalize = {}) const;
    ServiceResult render(const ProjectRequest &request, RuntimeContext &runtime) const;
};

bool writeHtmlProject(const MosaicEngine::Config &config, const std::string &directory, const std::string &targetPath,
                      int columns, int rows, const std::vector<ImageRecord> &library,
                      const std::vector<int> &selection, OutputStats &stats, RuntimeContext &runtime);
std::string sha256File(const std::filesystem::path &path);
void finalizeHtmlProject(const std::string &directory, RuntimeContext &runtime);
} // namespace mosaicraft
