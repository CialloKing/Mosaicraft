#pragma once

#include "core/library/BuildService.h"
#include "core/library/LibraryColorOrder.h"
#include "core/library/storage/Database.h"
#include "core/mosaic/MosaicService.h"

#include <chrono>
#include <filesystem>
#include <opencv2/core.hpp>
#include <string>
#include <system_error>

namespace mosaicraft::test
{
namespace fs = std::filesystem;

class TempWorkspace
{
public:
    TempWorkspace()
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        root = fs::temp_directory_path() / ("mosaicraft_regression_" + std::to_string(stamp));
        std::error_code ec;
        fs::create_directories(inputDir(), ec);
        fs::create_directories(outputDir(), ec);
        fs::create_directories(emptyInputDir(), ec);
    }

    ~TempWorkspace()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    fs::path inputDir() const { return root / "input"; }
    fs::path emptyInputDir() const { return root / "empty_input"; }
    fs::path libraryDir() const { return root / "library"; }
    fs::path outputDir() const { return root / "output"; }
    fs::path dbPath() const { return libraryDir() / "mosaicraft.db"; }
    fs::path targetPath() const { return root / "target.png"; }
    fs::path mosaicPath() const { return outputDir() / "mosaic.png"; }

    fs::path root;
};

inline constexpr auto ingestFixtureName = ".mosaicraft-new-999999.png";

std::string utf8(const fs::path& path);
void requireWriteImage(const fs::path& path, const cv::Mat& image);
void writeLibraryImages(const fs::path& inputDir);
void writeTargetImage(const fs::path& path);
BuildRequest makeBuildRequest(const TempWorkspace& workspace);
MosaicRequest makeMosaicRequest(const TempWorkspace& workspace);
bool publishIngestFixture(Database &db, LibraryIngest &ingest);
int fixtureSql(const fs::path &path, const std::string &sql);
} // namespace mosaicraft::test
