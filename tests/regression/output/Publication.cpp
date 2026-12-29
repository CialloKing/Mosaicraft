#include "doctest.h"
#include "core/api/ApiHandlers.h"
#include "core/api/ApiMetadata.h"
#include "core/app/JobManager.h"
#include "core/output/MosaicOutput.h"
#include "core/output/OutputPublication.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "tests/support/RegressionFixtures.h"

#include <atomic>
#include <fstream>
#include <ios>
#include <opencv2/core.hpp>
#include <string>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("job artifacts preserve requested paths and reject changed files")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    writeTargetImage(workspace.targetPath());
    REQUIRE(BuildService().run(makeBuildRequest(workspace)).ok);
    auto request = makeMosaicRequest(workspace);
    request.outputPath = utf8(workspace.outputDir() / "changed-extension.jpg");
    request.config.generatePreview = true;
    JobManager jobs;
    const auto id = jobs.submitMosaic(request);
    JobSnapshot job;
    REQUIRE(jobs.waitJob(id, job));
    REQUIRE(job.state == JobState::Succeeded);
    CHECK(job.outputPath == request.outputPath);
    CHECK(job.result.runtime.progress.stage == "finalizing");
    REQUIRE(job.result.runtime.artifacts.size() == 2);
    auto artifactRequest = apiJobRequest(ApiOperation::GetJobArtifact, id);
    artifactRequest.artifactId = "main";
    const auto response = handleApiRequest(artifactRequest, jobs);
    REQUIRE(response.status == 200);
    REQUIRE(response.file.has_value());
    CHECK(u8path(response.file->path).extension() == ".png");
    EventPage events;
    REQUIRE(jobs.getEvents(id, 0, 100, events));
    CHECK_FALSE(events.events.empty());
    std::ofstream(u8path(response.file->path), std::ios::app).put('x');
    CHECK(handleApiRequest(artifactRequest, jobs).status == 409);
    fs::remove(u8path(response.file->path));
    CHECK(handleApiRequest(artifactRequest, jobs).status == 404);
}

TEST_CASE("a canceled publication preserves an existing export")
{
    TempWorkspace workspace;
    const auto destination = workspace.mosaicPath();
    std::ofstream(destination, std::ios::binary) << "existing";
    std::atomic_bool canceled{false};
    RuntimeContext runtime(false, {}, {}, &canceled);
    fs::path staging;
    {
        OutputPublication publication(utf8(destination), false, true);
        const auto unpublished = u8path(publication.workPath());
        staging = unpublished.parent_path();
        std::ofstream(unpublished, std::ios::binary) << "replacement";
        canceled.store(true);
        CHECK_THROWS_WITH(publication.commit(runtime), "task canceled");
        CHECK(runtime.snapshot().diagnostic.code == "task_canceled");
    }
    CHECK_FALSE(fs::exists(staging));
    const auto data = readBytesUnicode(utf8(destination));
    CHECK(std::string(data.begin(), data.end()) == "existing");
}

#ifndef _WIN32
TEST_CASE("published artifacts remain accessible through directory aliases")
{
    TempWorkspace workspace;
    const auto alias = workspace.root / "output-alias";
    fs::create_directory_symlink(workspace.outputDir(), alias);
    const auto destination = alias / "project.zip";
    RuntimeContext runtime;
    {
        OutputPublication publication(utf8(destination), false, false);
        std::ofstream(u8path(publication.workPath()), std::ios::binary) << "archive";
        runtime.artifact("archive", "project-archive", publication.workPath(), "application/zip");
        publication.commit(runtime);
    }
    const auto artifacts = runtime.snapshot().artifacts;
    REQUIRE(artifacts.size() == 1);
    CHECK(artifacts[0].path == utf8(fs::canonical(destination)));
    REQUIRE(fs::is_regular_file(u8path(artifacts[0].path)));
    CHECK(fs::file_size(u8path(artifacts[0].path)) == artifacts[0].bytes);
    CHECK(fs::last_write_time(u8path(artifacts[0].path)) == artifacts[0].modified);
}
#endif

TEST_CASE("output reports incomplete PNG and DeepZoom while empty tiles remain load failures")
{
    TempWorkspace workspace;
    std::ofstream empty(workspace.inputDir() / "empty.jpg");
    empty.close();
    CHECK(imreadUnicode(utf8(workspace.inputDir() / "empty.jpg")).empty());
    cv::Mat image(32, 18, CV_8UC3, cv::Scalar(30, 100, 180));
    requireWriteImage(workspace.inputDir() / "tile.png", image);
    ImageRecord record;
    record.id = 1;
    record.filePath = utf8(workspace.inputDir() / "tile.png");
    auto prefix = utf8(workspace.outputDir() / "pyramid");
    fs::create_directories(u8path(prefix + ".dzi"));
    MosaicEngine::Config config;
    config.outputMode = OutputMode::DeepZoom;
    OutputStats stats;
    CHECK_FALSE(writeMosaicOutput(config, prefix, 1, 1, 18, 32, {record}, {0}, stats));
    CHECK(fs::exists(u8path(prefix + "_files/_source_tiles/0_0.jpg")));
}
