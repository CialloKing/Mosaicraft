#include "doctest.h"
#include "core/api/ApiJson.h"
#include "core/api/ApiMetadata.h"
#include "core/api/ApiRequestParser.h"

#include <string>

using namespace mosaicraft;

TEST_CASE("API request parser builds mosaic requests")
{
    MosaicRequest request;
    std::string error;

    CHECK(parseMosaicRequestJson(
        R"({"inputPath":"in.jpg","dbPath":"db.sqlite","outputPath":"out.png","quality":95,"writeMode":"stream","deepZoom":true,"useGpu":false,"nativeTileW":90,"nativeTileH":160})",
        request,
        error));

    CHECK(request.inputPath == "in.jpg");
    CHECK(request.dbPath == "db.sqlite");
    CHECK(request.outputPath == "out.png");
    CHECK(request.config.jpegQuality == 95);
    CHECK(request.config.pngCompressionLevel == 6);
    CHECK(request.config.writeMode == "stream");
    CHECK(request.config.outputMode == OutputMode::DeepZoom);
    CHECK(request.config.outputMode != OutputMode::Image);
    CHECK_FALSE(request.config.useGpu);
    CHECK(request.config.nativeTileW == 90);
    CHECK(request.config.nativeTileH == 160);
}

TEST_CASE("API request parser rejects aliases unknown fields duplicates and incorrect types")
{
    for (const auto &body : {
        R"({"input":"x"})", R"({"inputPath":"x","db":"old.db"})",
        R"({"inputPath":"x","cpu":true})", R"({"inputPath":"x","topNrandom":3})",
        R"({"inputPath":"x","colorAdjust":false})", R"({"inputPath":"x","colorStrength":0})",
        R"({"inputPath":"x","brightnessJitter":0})",
        R"({"inputPath":"x","tileW":9.0})", R"({"inputPath":"x","useGpu":1})",
        R"({"inputPath":null})", R"({"inputPath":"x","inputPath":"y"})"})
    {
        MosaicRequest request;
        RequestError error;
        CHECK_FALSE(parseMosaicRequestJson(body, request, error));
        CHECK_FALSE(error.empty());
    }
}

TEST_CASE("library benchmark request requires append mode")
{
    std::string error;
    BuildRequest request;
    CHECK_FALSE(parseBuildRequestJson(R"({"inputDir":"photos","benchmark":true})", request, error));
    CHECK(error == "library benchmark is only available in append mode");
    error.clear();
    REQUIRE(parseBuildRequestJson(R"({"inputDir":"photos","appendMode":true,"benchmark":true})", request, error));
    CHECK(request.benchmark);
    CHECK_FALSE(request.resourceMonitor);
}

TEST_CASE("library encoding request keeps defaults and explicit zero compression")
{
    BuildRequest defaults;
    std::string error;
    REQUIRE(parseBuildRequestJson(R"({"inputDir":"photos"})", defaults, error));
    CHECK(defaults.encoding.jpgQuality == 100);
    CHECK_FALSE(defaults.encoding.webpQuality.has_value());
    CHECK(defaults.encoding.pngLevel == 9);
    CHECK_FALSE(buildRequestToJson(defaults).contains("webpQuality"));

    BuildRequest explicitOptions;
    REQUIRE(parseBuildRequestJson(R"({"inputDir":"photos","appendMode":true,"jpgQuality":1,"webpQuality":100,"pngLevel":0})",
                                  explicitOptions, error));
    const auto saved = buildRequestToJson(explicitOptions);
    CHECK(saved.at("jpgQuality") == 1);
    CHECK(saved.at("webpQuality") == 100);
    CHECK(saved.at("pngLevel") == 0);
    BuildRequest restored;
    REQUIRE(parseBuildRequestJson(saved.dump(), restored, error));
    CHECK(restored.encoding.pngLevel == 0);
    CHECK(restored.encoding.webpQuality == 100);

    for (const auto& body : {R"({"inputDir":"photos","jpgQuality":101})",
                              R"({"inputDir":"photos","webpQuality":0})",
                              R"({"inputDir":"photos","pngLevel":10})",
                              R"({"inputDir":"photos","normalizeOnly":true,"pngLevel":0})"})
    {
        RequestError invalid;
        BuildRequest request;
        CHECK_FALSE(parseBuildRequestJson(body, request, invalid));
        CHECK_FALSE(invalid.field.empty());
    }
}

TEST_CASE("AVIF options follow the resolved image format for create and render")
{
    for (const auto *body : {R"({"inputPath":"in.png","outputPath":"out.png","avifSpeed":6})",
                             R"({"inputPath":"in.avif","format":"png","avifSpeed":6})"})
    {
        MosaicRequest request;
        RequestError error;
        CHECK_FALSE(parseMosaicRequestJson(body, request, error));
        CHECK(error.field == "avifSpeed");
    }
    ProjectRequest project;
    RequestError error;
    CHECK_FALSE(parseProjectRequestJson(R"({"projectPath":"p","outputPath":"out.jpg","avifDedup":"on"})",
                                        ApiOperation::SubmitRenderJob, project, error));
    CHECK(error.field == "avifDedup");
    MosaicRequest request;
    RequestError valid;
    REQUIRE(parseMosaicRequestJson(R"({"inputPath":"in.png","outputPath":"out.AVIF","avifSpeed":7})", request, valid));
    CHECK_FALSE(request.config.formatExplicit);
    CHECK(request.config.avif.speed == 7);
}

TEST_CASE("API request parser reports invalid fields")
{
    MosaicRequest request;
    std::string error;

    CHECK_FALSE(parseMosaicRequestJson(R"({"writeMode":"invalid","inputPath":"target.png"})", request, error));
    CHECK(error == "writeMode must be auto, stream, or batch");

    error.clear();
    BuildRequest build;
    CHECK_FALSE(parseBuildRequestJson(R"({"threads":"many","inputDir":"photos"})", build, error));
    CHECK(error == "threads must be a number");

    error.clear();
    CHECK_FALSE(parseMosaicRequestJson(R"({"nativeTileW":"90x160bad","inputPath":"target.png"})", request, error));
    CHECK(error == "nativeTileW must be a number");

    error.clear();
    CHECK_FALSE(parseBuildRequestJson(R"({"normalizeWidth":"180xbad","inputDir":"photos"})", build, error));
    CHECK(error == "normalizeWidth must be a number");

    error.clear();
    CHECK_FALSE(parseMosaicRequestJson(R"({"tileW":9.5,"inputPath":"target.png"})", request, error));
    CHECK(error == "tileW must be a number");

    error.clear();
    CHECK_FALSE(parseMosaicRequestJson(R"({"tileW":3,"inputPath":"target.png"})", request, error));
    CHECK(error == "tileW must be at least 4");

    error.clear();
    CHECK_FALSE(parseMosaicRequestJson(R"({"quality":120,"inputPath":"target.png"})", request, error));
    CHECK(error == "quality must be between 1 and 100");

    error.clear();
    CHECK_FALSE(parseMosaicRequestJson(R"({"pngLevel":0,"inputPath":"target.png"})", request, error));
    CHECK(error == "pngLevel must be between 1 and 9");

    error.clear();
    CHECK_FALSE(parseBuildRequestJson(R"({"threads":-1,"inputDir":"photos"})", build, error));
    CHECK(error == "threads must be at least 0");
}

TEST_CASE("API request parser applies database and inspect requests")
{
    std::string error;

    DatabaseUsageRequest usage;
    CHECK(applyDatabaseUsageRequestJson(
        R"({"dbPath":"library.db","limit":5,"showUnused":true})",
        usage,
        error));
    CHECK(usage.dbPath == "library.db");
    CHECK(usage.limit == 5);
    CHECK(usage.showUnused);

    error.clear();
    CHECK_FALSE(applyDatabaseUsageRequestJson(R"({"limit":-1})", usage, error));
    CHECK(error == "limit must be at least 0");

    error.clear();
    InspectRequest inspect;
    CHECK(applyInspectRequestJson(
        R"({"imagePath":"target.jpg","dbPath":"library.db"})",
        inspect,
        error));
    CHECK(inspect.imagePath == "target.jpg");
    CHECK(inspect.dbPath == "library.db");
}

TEST_CASE("API request parser accepts disjoint query fields and rejects duplicate sources")
{
    std::string error;
    DatabaseUsageRequest usage;
    REQUIRE(parseDatabaseUsageRequestApi({{"dbPath", "query.db"}}, R"({"limit":12,"showUnused":false})", usage, error));
    CHECK(usage.dbPath == "query.db");
    CHECK(usage.limit == 12);
    CHECK_FALSE(usage.showUnused);
    error.clear();
    CHECK_FALSE(parseDatabaseUsageRequestApi({{"dbPath", "query.db"}}, R"({"dbPath":"body.db"})", usage, error));
}

TEST_CASE("API request parser accepts canonical query keys from metadata")
{
    std::string error;

    DatabaseUsageRequest usage;
    CHECK(parseDatabaseUsageRequestApi(
        {{"dbPath", "canonical.db"}, {"limit", "2"}, {"showUnused", "true"}},
        "",
        usage,
        error));
    CHECK(usage.dbPath == "canonical.db");
    CHECK(usage.limit == 2);
    CHECK(usage.showUnused);

    DatabaseUsageExportRequest exportRequest;
    CHECK(parseDatabaseUsageExportRequestApi(
        {{"dbPath", "export.db"}, {"outputDir", "used"}, {"confirm", "true"}},
        "",
        exportRequest,
        error));
    CHECK(exportRequest.dbPath == "export.db");
    CHECK(exportRequest.outputDir == "used");
    CHECK(exportRequest.confirm);

    InspectRequest inspect;
    CHECK(parseInspectRequestApi(
        {{"imagePath", "target.jpg"}, {"dbPath", "library.db"}},
        "",
        inspect,
        error));
    CHECK(inspect.imagePath == "target.jpg");
    CHECK(inspect.dbPath == "library.db");
}

TEST_CASE("API request parser rejects invalid query values")
{
    std::string error;

    DatabaseUsageRequest usage;
    CHECK_FALSE(parseDatabaseUsageRequestApi(
        {{"dbPath", "usage.db"}, {"limit", "bad"}},
        "",
        usage,
        error));
    CHECK(error == "limit must be a number");

    error.clear();
    CHECK_FALSE(parseDatabaseUsageRequestApi({{"dbPath", "usage.db"}, {"limit", "-1"}}, "", usage, error));
    CHECK(error == "limit must be at least 0");

    error.clear();
    CHECK_FALSE(parseDatabaseUsageRequestApi(
        {{"dbPath", "usage.db"}, {"showUnused", "maybe"}},
        "",
        usage,
        error));
    CHECK(error == "showUnused must be a boolean");

    DatabaseUsageExportRequest exportRequest;
    error.clear();
    CHECK_FALSE(parseDatabaseUsageExportRequestApi(
        {{"dbPath", "usage.db"}, {"outputDir", "used"}, {"confirm", "maybe"}},
        "",
        exportRequest,
        error));
    CHECK(error == "confirm must be a boolean");

    DatabasePurgeRequest purge;
    error.clear();
    CHECK_FALSE(parseDatabasePurgeRequestApi(
        {{"dbPath", "purge.db"}, {"dryRun", "sometimes"}},
        "",
        purge,
        error));
    CHECK(error == "dryRun must be a boolean");
}

TEST_CASE("portable render request preserves appearance overrides and rejects matching options")
{
    ProjectRequest request;
    RequestError error;
    REQUIRE(parseProjectRequestJson(R"({"projectPath":"artwork/index.html","outputPath":"result.PNG",
        "overlayStrength":0.2,"threads":1,"benchmark":true})",
                                    ApiOperation::SubmitRenderJob, request, error));
    CHECK(request.config.outputMode == OutputMode::Image);
    CHECK(request.blendExplicit);
    CHECK_FALSE(request.outputTileExplicit);
    request.config.seed = 42;
    const auto serialized = projectRequestToJson(request);
    CHECK(serialized.at("benchmark") == true);
    CHECK(serialized.at("overlayStrength") == 0.2);
    CHECK_FALSE(serialized.contains("seed"));
    RequestError seedError;
    CHECK_FALSE(parseProjectRequestJson(R"({"projectPath":"artwork","outputPath":"out.png","seed":0})",
                                        ApiOperation::SubmitRenderJob, request, seedError));
    CHECK(serialized.at("pngLevel") == 6);
    for (auto mode : {OutputMode::Image, OutputMode::Html, OutputMode::DeepZoom, OutputMode::Tiles})
    {
        ProjectRequest saved;
        saved.projectPath = "artwork";
        saved.outputPath = "result";
        saved.config.outputMode = mode;
        ProjectRequest restored;
        auto fields = projectRequestToJson(saved);
        fields.erase("deep");
        if (mode == OutputMode::Image)
        {
            fields["pngLevel"] = 1;
        }
        REQUIRE(parseProjectRequestJson(fields.dump(), ApiOperation::SubmitRenderJob, restored, error));
        CHECK(restored.config.pngCompressionLevel == (mode == OutputMode::Image ? 1 : 6));
    }
    for (const auto *body :
         {R"({"projectPath":"artwork","outputPath":"result.png","tileW":9})",
          R"({"projectPath":"artwork","outputPath":"result.png","backend":"cuda"})",
          R"({"projectPath":"artwork","outputPath":"result.png","nativeTileW":180})",
          R"({"projectPath":"artwork","outputPath":"folder"})",
          R"({"projectPath":"artwork","outputPath":"result.png","brightnessJitter":0})",
          R"({"projectPath":"artwork","outputPath":"folder","outputMode":"html","quality":90})"})
    {
        ProjectRequest invalid;
        CHECK_FALSE(parseProjectRequestJson(body, ApiOperation::SubmitRenderJob, invalid, error));
    }
}
