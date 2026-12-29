#include "doctest.h"
#include "core/api/ApiMetadata.h"
#include "core/api/ApiRequestParser.h"
#include "core/app/RequestValidation.h"

#include <algorithm>
#include <limits>
#include <string>

using namespace mosaicraft;

TEST_CASE("preview remains opt in and rejects tiled output before generation")
{
    MosaicRequest request;
    std::string error;
    REQUIRE(parseMosaicRequestJson(R"({"inputPath":"target.png"})", request, error));
    CHECK_FALSE(request.config.generatePreview);
    request.config.generatePreview = true;
    CHECK(validateMosaicRequest(request, error));
    for (bool deepZoom : {false, true})
    {
        request.config.outputMode = deepZoom ? OutputMode::DeepZoom : OutputMode::Tiles;

        CHECK_FALSE(validateMosaicRequest(request, error));
        CHECK(error.find("--thumbnail requires image mode") != std::string::npos);
    }
}

TEST_CASE("overlay API defaults bounds and nonfinite service options")
{
    MosaicRequest request;
    std::string error;
    REQUIRE(parseMosaicRequestJson(R"({"inputPath":"target.png"})", request, error));
    CHECK(request.config.overlayStrength == 0);
    for (double strength : {0.0, 0.25, 1.0, -0.01, 1.01})
    {
        const bool valid = strength >= 0 && strength <= 1;
        request = {};
        REQUIRE(parseMosaicRequestJson("{\"inputPath\":\"target.png\",\"overlayStrength\":" + std::to_string(strength) + "}", request, error) == valid);
        if (valid)
        {
            CHECK(request.config.overlayStrength == strength);
        }
    }
    for (const std::string body : {R"({"overlayStrength":"NaN","inputPath":"target.png"})", R"({"overlayStrength":"Infinity","inputPath":"target.png"})",
                                   R"({"overlayStrength":true,"inputPath":"target.png"})"})
    {
        CHECK_FALSE(parseMosaicRequestJson(body, request, error));
    }
    for (double strength : {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(),
                            -std::numeric_limits<double>::infinity()})
    {
        request = {};
        request.config.overlayStrength = strength;
        CHECK_FALSE(validateMosaicRequest(request, error));
    }
    for (const auto &endpoint : apiEndpointMetadata())
    {
        if (endpoint.operation == ApiOperation::Mosaic || endpoint.operation == ApiOperation::SubmitMosaicJob)
        {
            CHECK(std::find(endpoint.requestFields.begin(), endpoint.requestFields.end(), "overlayStrength") !=
                  endpoint.requestFields.end());
        }
    }
}
