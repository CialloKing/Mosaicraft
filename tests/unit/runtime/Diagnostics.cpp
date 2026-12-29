#include "doctest.h"
#include "core/api/ApiJson.h"
#include "core/api/ApiRequestParser.h"
#include "core/runtime/RuntimeContext.h"
#include "json.hpp"

#include <chrono>
#include <string>
#include <thread>

TEST_CASE("runtime diagnostics bound UTF-8 history and retain terminal errors")
{
    using namespace mosaicraft;
    RuntimeContext context(false);
    context.stage("matching");
    context.advance("tiles", 3, 10, "tiles", true);
    context.fail("input_unreadable", "cannot read target", "inputPath", "target.png");
    for (int i = 0; i < 500; ++i)
    {
        context.emit("warning", "source_skipped", std::string(5000, 'x') + "中文", {}, "test.png");
    }
    const auto snapshot = context.snapshot();
    CHECK(snapshot.diagnostic.code == "input_unreadable");
    CHECK(snapshot.warningCount == 500);
    CHECK(snapshot.warnings.at("source_skipped").paths.size() == 1);
    const auto events = context.events(0);
    CHECK(events.truncated);
    CHECK(events.dropped > 0);
    CHECK(events.events.size() <= 100);
    const auto progress = progressToJson(context.snapshot().progress);
    CHECK(progress["stage"] == "matching");
    REQUIRE(progress["activities"].size() == 1);
    CHECK(progress["activities"][0]["id"] == "tiles");
    CHECK(progress["activities"][0]["completed"] == 3);
    CHECK(progress["activities"][0]["total"] == 10);
    CHECK(context.events(events.nextCursor).events.empty());
    CHECK(nlohmann::json(truncateUtf8("中文路径", 8)).dump().size() > 0);
    RequestError error;
    MosaicRequest request;
    CHECK_FALSE(parseMosaicRequestJson(R"({"tileW":"bad","inputPath":"target.png"})", request, error));
    CHECK(error.field == "tileW");
}

TEST_CASE("task throughput is measured independently for each activity")
{
    using namespace mosaicraft;
    RuntimeContext context(false);
    context.stage("preparing_images");
    context.advance("normalization", 0, 100, "images");
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    context.advance("features", 10, -1, "images");
    context.advance("normalization", 20, 100, "images", true);
    context.advance("normalization", 15, 50, "images", true);
    const auto progress = progressToJson(context.snapshot().progress);
    const auto activities = progress["activities"];
    CHECK(progress["stageIndex"] == 1);
    CHECK_FALSE(progress.contains("stagePercent"));
    CHECK(activities[0]["percent"] == 20);
    REQUIRE(activities[0]["ratePerSecond"].is_number());
    CHECK(activities[0]["ratePerSecond"].get<double>() > 0);
    CHECK(activities[0]["remainingSeconds"].get<double>() > 0);
    CHECK_FALSE(activities[1].contains("ratePerSecond"));
    context.advance("features", 10, 50, "images", true);
    CHECK(progressToJson(context.snapshot().progress)["stagePercent"] == 20);
    context.stage("checking_files");
    context.advance("normalization", 0, 100, "images");
    CHECK_FALSE(progressToJson(context.snapshot().progress)["activities"][0].contains("ratePerSecond"));
}
