#include "doctest.h"
#include "core/api/ApiJson.h"
#include "core/api/ApiMetadata.h"
#include "core/api/ApiRequestParser.h"
#include "core/normalize/crop/SmartCrop.h"
#include "json.hpp"

#include <algorithm>

using namespace mosaicraft;

TEST_CASE("smart crop requests round-trip for build and normalize")
{
    using namespace mosaicraft;
    BuildRequest request;
    RequestError error;
    REQUIRE(parseBuildRequestJson(R"({"inputDir":"photos","normalizeOnly":true})", request, error));
    CHECK(request.cropMode == CropMode::Center);
    for (const bool normalizeOnly : {false, true})
    {
        for (const auto *mode : {"smart-real", "smart-anime"})
        {
            for (const auto *device : {"auto", "cpu", "cuda", "vulkan", "cuda+vulkan"})
            {
                BuildRequest parsed;
                RequestError detail;
                const nlohmann::json body = {{"inputDir", "photos"}, {"normalizeOnly", normalizeOnly},
                                             {"cropMode", mode}, {"cropDevice", device}};
                REQUIRE(parseBuildRequestJson(body.dump(), parsed, detail));
                const auto saved = buildRequestToJson(parsed);
                CHECK(saved.at("cropMode") == mode);
                CHECK(saved.at("cropDevice") == device);
            }
        }
    }
    CHECK(buildRequestToJson(request).at("cropMode") == "center");
    {
        BuildRequest parsed;
        RequestError detail;
        REQUIRE(parseBuildRequestJson(R"({"inputDir":"photos","cropMode":"center"})", parsed, detail));
        CHECK(parsed.cropMode == CropMode::Center);
        CHECK_FALSE(buildRequestToJson(parsed).contains("cropMode"));
    }
    {
        BuildRequest parsed;
        RequestError detail;
        CHECK_FALSE(parseBuildRequestJson(R"({"inputDir":"photos","cropMode":"auto"})", parsed, detail));
        CHECK(detail.field == "cropMode");
    }
    {
        BuildRequest parsed;
        RequestError detail;
        REQUIRE(parseBuildRequestJson(R"({"inputDir":"photos","appendMode":true,"cropMode":"smart-anime"})",
                                      parsed, detail));
        CHECK(parsed.cropMode == CropMode::SmartAnime);
        CHECK(buildRequestToJson(parsed).at("cropMode") == "smart-anime");
    }
    for (const auto *body : {R"({"inputDir":"photos","normalizeOnly":true,"cropDevice":"cpu"})",
                             R"({"inputDir":"photos","cropDevice":"cuda"})",
                             R"({"inputDir":"photos","cropDevice":"vulkan"})",
                             R"({"inputDir":"photos","cropDevice":"cuda+vulkan"})",
                             R"({"inputDir":"photos","normalizeOnly":true,"cropMode":"smart-real","cropDevice":"dual"})"})
    {
        BuildRequest parsed;
        RequestError detail;
        CHECK_FALSE(parseBuildRequestJson(body, parsed, detail));
        CHECK(detail.field == "cropDevice");
    }
    const auto features = apiFeatureList();
    const bool modelsInstalled = smartCropModelsInstalled();
    CHECK((std::find(features.begin(), features.end(), "smart-crop") != features.end()) == modelsInstalled);
    CHECK((std::find(features.begin(), features.end(), "smart-crop-build") != features.end()) == modelsInstalled);
    CHECK((std::find(features.begin(), features.end(), "smart-crop-device-auto") != features.end()) == modelsInstalled);
    CHECK((std::find(features.begin(), features.end(), "smart-crop-cuda") != features.end()) ==
          (modelsInstalled && smartCropCudaAvailable()));
    CHECK((std::find(features.begin(), features.end(), "smart-crop-cuda-sessions") != features.end()) ==
          (modelsInstalled && smartCropCudaSessionsAvailable()));
    constexpr bool vulkan = MOSAICRAFT_SMART_CROP_VULKAN;
    CHECK((std::find(features.begin(), features.end(), "smart-crop-vulkan") != features.end()) ==
          (modelsInstalled && vulkan));
    CHECK((std::find(features.begin(), features.end(), "smart-crop-cuda-vulkan") != features.end()) ==
          (modelsInstalled && vulkan && smartCropCudaAvailable()));
}

TEST_CASE("CUDA crop session options validate and round trip without changing old requests")
{
    using namespace mosaicraft;
    using nlohmann::json;
    const json base{{"inputDir", "photos"}, {"normalizeOnly", true}, {"cropMode", "smart-anime"}};
    BuildRequest old;
    RequestError error;
    REQUIRE(parseBuildRequestJson(base.dump(), old, error));
    CHECK_FALSE(buildRequestToJson(old).contains("cudaSessions"));
    for (const char *mode : {"smart-real", "smart-anime"})
    {
        for (bool normalizeOnly : {false, true})
        {
            for (const json &value : {json("auto"), json(1), json(8)})
            {
                BuildRequest parsed;
                RequestError detail;
                auto request = base;
                request["cropMode"] = mode;
                request["normalizeOnly"] = normalizeOnly;
                request["cudaSessions"] = value;
                if (value == "auto")
                {
                    request["cudaRetune"] = true;
                }
                CHECK(parseBuildRequestJson(request.dump(), parsed, detail) == smartCropCudaSessionsAvailable());
                if (smartCropCudaSessionsAvailable())
                {
                    const auto restored = buildRequestToJson(parsed);
                    CHECK(restored.at("cudaSessions") == value);
                    CHECK(restored.value("cudaRetune", false) == (value == "auto"));
                    BuildRequest replay;
                    REQUIRE(parseBuildRequestJson(restored.dump(), replay, detail));
                    CHECK(replay.cudaSessions == parsed.cudaSessions);
                    CHECK(replay.cropMode == parsed.cropMode);
                    CHECK(replay.normalizeOnly == normalizeOnly);
                }
            }
        }
    }
    for (const json &value : {json(0), json(-1), json(9), json("2"), json(2.5), json(true), json(nullptr)})
    {
        auto request = base;
        request["cudaSessions"] = value;
        BuildRequest parsed;
        RequestError detail;
        CHECK_FALSE(parseBuildRequestJson(request.dump(), parsed, detail));
        CHECK(detail.field == "cudaSessions");
    }
    auto request = base;
    request["cudaSessions"] = 2;
    request["cudaRetune"] = true;
    CHECK_FALSE(parseBuildRequestJson(request.dump(), old, error));
    CHECK(error.field == "cudaRetune");

    request = base;
    request["cropMode"] = "smart-real";
    request["cudaSessions"] = "auto";
    const auto checkInvalidSessions = [](const json &input)
    {
        BuildRequest parsed;
        RequestError detail;
        CHECK_FALSE(parseBuildRequestJson(input.dump(), parsed, detail));
        CHECK(detail.field == "cudaSessions");
    };
    for (const char *device : {"cpu", "vulkan", "cuda+vulkan"})
    {
        request["cropDevice"] = device;
        checkInvalidSessions(request);
    }
    request["cropDevice"] = "cuda";
    BuildRequest strict;
    RequestError strictError;
    CHECK(parseBuildRequestJson(request.dump(), strict, strictError) == smartCropCudaSessionsAvailable());
    request.erase("cropDevice");
    request["cropMode"] = "center";
    checkInvalidSessions(request);
}
