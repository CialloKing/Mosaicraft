#include "doctest.h"
#include "core/api/ApiJson.h"
#include "core/api/ApiRequestParser.h"
#include "core/app/RequestValidation.h"
#include "core/output/OutputPlan.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <string>

TEST_CASE("output format priority retains request intent and filenames")
{
    using namespace mosaicraft;
    struct Case
    {
        const char *input, *output, *explicitFormat, *format, *source, *path;
    };
    const Case cases[] = {
        {"target.jpg", "result.png", "", "png", "output_extension", "result.png"},
        {"target.jpg", "result.JXL", "", "jxl", "output_extension", "result.JXL"},
        {"target.jpg", "result.png", "AVIF", "avif", "explicit", "result.avif"},
        {"target.png", "result.webp", "JPEG", "jpg", "explicit", "result.jpg"},
        {"target.JPG", "output/output", "", "jpg", "input_extension", "output/output.jpg"},
        {"target.TIF", "result", "", "tiff", "input_extension", "result.tiff"},
        {"target.bmp", "result", "", "png", "fallback", "result.png"},
        {"target", "result", "", "png", "fallback", "result.png"},
        {"target.png", "result.JPEG", "", "jpg", "output_extension", "result.JPEG"},
        {"target.jpg", "result.TiF", "tiff", "tiff", "explicit", "result.TiF"},
        {"target.jpg", "result.bmp", "PNG", "png", "explicit", "result.png"},
    };
    for (const auto &item : cases)
    {
        INFO(item.input, " -> ", item.output);
        MosaicRequest request;
        request.inputPath = item.input;
        request.outputPath = item.output;
        request.config.formatExplicit = item.explicitFormat[0] != '\0';
        if (request.config.formatExplicit)
        {
            request.config.outputFormat = item.explicitFormat;
        }
        detail::OutputFormat format;
        std::string error, field;
        REQUIRE(detail::resolveOutputFormat(item.input, item.output, request.config.outputFormat,
                                           request.config.formatExplicit, true, format, error, &field));
        CHECK(format.format == item.format);
        CHECK(format.source == item.source);
        CHECK(detail::outputPathForFormat(item.output, format.format) == item.path);
        REQUIRE(validateMosaicRequest(request, error, &field));
        REQUIRE(validateMosaicRequest(request, error, &field));
        CHECK(request.outputPath == item.output);
        CHECK(request.config.outputFormat == item.format);
        const auto serialized = mosaicRequestToJson(request);
        CHECK(serialized.contains("format") == request.config.formatExplicit);
        MosaicRequest restored;
        REQUIRE(parseMosaicRequestJson(serialized.dump(), restored, error));
        CHECK(restored.outputPath == request.outputPath);
        CHECK(restored.config.outputFormat == request.config.outputFormat);
        const auto &formatName = restored.config.outputFormat;
        CHECK(restored.config.qualityFor(formatName) == ((formatName == "jxl" || formatName == "avif") ? 70 : 100));
        CHECK(restored.config.formatExplicit == request.config.formatExplicit);
    }
    MosaicRequest invalid;
    invalid.inputPath = "target.png";
    invalid.outputPath = "result.bmp";
    std::string error, field;
    CHECK_FALSE(validateMosaicRequest(invalid, error, &field));
    CHECK(field == "outputPath");
    invalid.config.formatExplicit = true;
    invalid.config.outputFormat = "bmp";
    CHECK_FALSE(validateMosaicRequest(invalid, error, &field));
    CHECK(field == "format");
    invalid.config.outputFormat = "jpg";
    invalid.config.formatExplicit = false;
    invalid.config.outputMode = OutputMode::Tiles;
    REQUIRE(validateMosaicRequest(invalid, error, &field));
    CHECK(invalid.config.outputFormat == "jpg");
    CHECK(MosaicRequest{}.outputPath == "output/output");
}

TEST_CASE("output plans preserve inferred dimensions and fit explicit encoders")
{
    using namespace mosaicraft::detail;
    for (const auto &format : {std::string("jpg"), std::string("webp")})
    {
        const int limit = format == "jpg" ? 65500 : 16383;
        for (bool explicitFormat : {false, true})
        {
            for (int delta : {-1, 0, 1})
            {
                for (bool vertical : {false, true})
                {
                    const int width = vertical ? 1 : limit + delta;
                    const int height = vertical ? limit + delta : 1;
                    OutputPlan plan;
                    std::string error;
                    REQUIRE(makeOutputPlan({format, explicitFormat ? "explicit" : "input_extension"},
                                           "result." + format, 1, 1, width, height, true, plan, error));
                    CHECK(plan.originalWidth == width);
                    CHECK(plan.originalHeight == height);
                    CHECK(plan.scaled == (explicitFormat && delta > 0));
                    CHECK(plan.formatChanged == (!explicitFormat && delta > 0));
                    CHECK(plan.format == (plan.formatChanged ? "png" : format));
                    CHECK(plan.width == (plan.scaled ? std::min(width, limit) : width));
                    CHECK(plan.height == (plan.scaled ? std::min(height, limit) : height));
                    CHECK(plan.path == "result." + plan.format);
                }
            }
        }
        OutputPlan plan;
        std::string error;
        REQUIRE(makeOutputPlan({format, "explicit"}, "result.png", 500, 500, 180, 320, true, plan, error));
        CHECK(plan.width <= limit);
        CHECK(plan.height <= limit);
        CHECK(plan.tileWidth == std::max<int64_t>(1, 180LL * limit / 160000));
        CHECK(plan.tileHeight == std::max<int64_t>(1, 320LL * limit / 160000));
        CHECK_FALSE(makeOutputPlan({format, "explicit"}, "result", limit + 1, 1, 1, 1, true, plan, error));
        CHECK(error.find("one pixel") != std::string::npos);
        REQUIRE(makeOutputPlan({format, "output_extension"}, "result", limit + 1, 1, 1, 1, true, plan, error));
        CHECK(plan.width == limit + 1);
        CHECK(plan.format == "png");
        REQUIRE(makeOutputPlan({format, "explicit"}, "prefix.bmp", limit + 1, 1, 1, 1, false, plan, error));
        CHECK(plan.path == "prefix.bmp");
        CHECK_FALSE(plan.scaled);
        CHECK_FALSE(plan.formatChanged);
    }
    OutputPlan plan;
    std::string error;
    REQUIRE(makeOutputPlan({"jpg", "explicit"}, "result", 2, 1, INT_MAX, 1, true, plan, error));
    CHECK(plan.originalWidth == 2LL * INT_MAX);
    CHECK(plan.width <= 65500);
    CHECK_FALSE(makeOutputPlan({"png", "explicit"}, "result", 2, 1, INT_MAX, 1, true, plan, error));
    CHECK_FALSE(makeOutputPlan({"jpg", "explicit"}, "result", 0, 1, 1, 1, true, plan, error));
}

TEST_CASE("output plans do not claim saved artifacts and retain 64 bit dimensions")
{
    using namespace mosaicraft;
    detail::OutputPlan plan;
    std::string error;
    REQUIRE(detail::makeOutputPlan({"jpg", "explicit"}, "result.png", 2, 1, INT_MAX, 1, true, plan, error));
    RuntimeContext runtime(false);
    runtime.planOutput(plan, "result.png");
    const auto json = runtimeSnapshotToJson(runtime.snapshot());
    CHECK(json["runtime"]["format"] == "");
    CHECK(json["runtime"]["width"] == 0);
    CHECK(json["artifacts"].empty());
    CHECK(json["runtime"]["outputPlan"]["originalWidth"].get<int64_t>() == 2LL * INT_MAX);
    CHECK(json["runtime"]["outputPlan"]["scaled"] == true);
    CHECK(json["runtime"]["outputPlan"]["path"] == "result.jpg");
    CHECK(json["warnings"][0]["code"] == "output_scaled");
    CHECK(json["warnings"][0]["count"] == 1);
    CHECK_FALSE(mosaicRequestToJson(MosaicRequest{}).contains("format"));
}
