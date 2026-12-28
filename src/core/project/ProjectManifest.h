#pragma once

#include "core/ProjectService.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace mosaicraft::project_detail
{
namespace fs = std::filesystem;
using json = nlohmann::json;

inline constexpr uint64_t manifestLimit = 128ULL * 1024 * 1024;

// 旧版读取器要求工程清单及浏览快照中的此字段为零。
inline constexpr char legacyBrightnessJitter[] = "brightnessJitter";

struct Project
{
    fs::path root;
    json manifest;
};

struct ResourceCheck
{
    const json *resource;
    cv::Mat *pixels = nullptr;
    cv::Mat *tile = nullptr;
};

fs::path resourcePath(const fs::path &root, const std::string &name);
MosaicEngine::Config targetConfig(const json &manifest);
Project loadProject(const std::string &input, RuntimeContext *runtime = nullptr);
json browseSnapshot(const json &manifest);

unsigned verificationWorkers(size_t total, int requestedThreads);
void verifyResources(const Project &project, const std::vector<ResourceCheck> &resources, bool deep,
                     int requestedThreads, RuntimeContext &runtime, cv::Size tileSize = {});
void verifySnapshot(const Project &project);
void verifyProject(const Project &project, const ProjectRequest &request, RuntimeContext &runtime);
} // namespace mosaicraft::project_detail
