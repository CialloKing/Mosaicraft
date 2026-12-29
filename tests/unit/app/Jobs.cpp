#include "doctest.h"
#include "core/api/ApiHandlers.h"
#include "core/api/ApiMetadata.h"
#include "core/app/JobManager.h"
#include "core/mosaic/MosaicSelection.h"

#include <chrono>
#include <memory>
#include <string>
#include <thread>

using namespace mosaicraft;

TEST_CASE("job session history is bounded without removing queued jobs")
{
    using namespace mosaicraft;
    JobManager jobs(false), another(false);
    CHECK(jobs.sessionId() != another.sessionId());
    const auto queued = jobs.submitMosaic(MosaicRequest{});
    CHECK(apiGetJob(queued, jobs).body["job"]["diagnostic"].is_null());
    std::string first;
    for (int i = 0; i < 53; ++i)
    {
        const auto id = jobs.submitMosaic(MosaicRequest{});
        if (i == 0)
        {
            first = id;
        }
        JobSnapshot canceled;
        REQUIRE(jobs.cancelQueuedJob(id, canceled));
    }
    JobSnapshot snapshot;
    CHECK(jobs.getJob(queued, snapshot));
    CHECK_FALSE(jobs.getJob(first, snapshot));
    CHECK(jobs.listJobs().size() == 51);
    auto request = apiJobRequest(ApiOperation::GetJobEvents, queued);
    request.query["limit"] = "-1";
    const auto response = handleApiRequest(request, jobs);
    CHECK(response.status == 400);
    CHECK(response.body["diagnostic"]["field"] == "limit");
}

TEST_CASE("preview snapshots expose queued progress")
{
    using namespace mosaicraft;
    JobManager jobs(false);
    const auto id = jobs.submitPreview(MosaicRequest{}, 42);
    PreviewSnapshot snapshot;
    REQUIRE(jobs.getPreview(id, snapshot));
    CHECK(snapshot.state == JobState::Queued);
    CHECK(snapshot.progress.stage == "queued");
    const auto response = handleApiRequest(apiJobRequest(ApiOperation::GetPreview, id), jobs);
    CHECK(response.status == 200);
    CHECK(response.body["preview"]["state"] == "queued");
    CHECK(response.body["preview"]["progress"]["stage"] == "queued");
    CHECK(response.body["preview"]["progress"]["activities"].is_array());
    CHECK(response.body["preview"]["runtime"]["featureBackend"] == "");
    CHECK(response.body["preview"]["runtime"]["scoreBackend"] == "");
    CHECK(response.body["preview"]["runtime"]["device"] == "");
    CHECK(response.body["preview"]["runtime"]["scoreMode"] == "");
}

TEST_CASE("preview polling preserves completed failure diagnostics")
{
    using namespace mosaicraft;
    JobManager jobs(true, false);
    MosaicRequest request;
    request.config.outputMode = OutputMode::Html;
    const auto id = jobs.submitPreview(request, 42, std::make_shared<MosaicSelection>());
    PreviewSnapshot snapshot;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do
    {
        REQUIRE(jobs.getPreview(id, snapshot));
        if (snapshot.state == JobState::Failed)
        {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (std::chrono::steady_clock::now() < deadline);
    REQUIRE(snapshot.state == JobState::Failed);
    CHECK(snapshot.result.runtime.diagnostic.code == "sample_unavailable");
    const auto response = handleApiRequest(apiJobRequest(ApiOperation::GetPreview, id), jobs);
    CHECK(response.body["preview"]["result"]["diagnostic"]["code"] == "sample_unavailable");
}

TEST_CASE("JobManager can cancel queued jobs and clear finished jobs")
{
    JobManager manager(false);

    BuildRequest request;
    request.inputDir = "__unused_input_for_job_test__";
    request.outputDir = "__unused_output_for_job_test__";
    request.allowPrompt = false;

    const std::string jobId = manager.submitBuild(request);

    JobSnapshot canceled;
    CHECK(manager.cancelQueuedJob(jobId, canceled));
    CHECK(canceled.id == jobId);
    CHECK(canceled.state == JobState::Canceled);

    CHECK(manager.clearFinishedJobs() == 1);

    JobSnapshot afterClear;
    CHECK_FALSE(manager.getJob(jobId, afterClear));
}
