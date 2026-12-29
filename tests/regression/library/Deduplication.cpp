#include "doctest.h"
#include "core/features/FeatureExtractor.h"
#include "core/library/storage/FeatureIO.h"
#include "core/normalize/ImageNormalizer.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "tests/support/RegressionFixtures.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <ios>
#include <iterator>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("same-size builds deduplicate saved pixels and preserve existing records")
{
    auto pixelHash = [](const cv::Mat& image)
    {
        uint64_t hash = 14695981039346656037ULL;
        for (size_t i = 0; i < image.total() * image.elemSize(); ++i)
        {
            hash = (hash ^ image.data[i]) * 1099511628211ULL;
        }
        return std::to_string(hash);
    };
    for (const cv::Size size : {cv::Size(180, 320), cv::Size(72, 128)})
    {
        TempWorkspace workspace;
        auto request = makeBuildRequest(workspace);
        request.normalizeWidth = size.width;
        request.normalizeHeight = size.height;
        request.threads = 2;
        request.encoding.jpgQuality = 84;
        request.encoding.webpQuality = 10;
        request.encoding.pngLevel = 9;
        cv::Mat exact(size, CV_8UC3), larger(size.height + 3, size.width + 2, CV_8UC3);
        cv::RNG(12).fill(exact, cv::RNG::UNIFORM, 0, 256);
        cv::RNG(34).fill(larger, cv::RNG::UNIFORM, 0, 256);
        const auto jpeg = utf8(workspace.inputDir() / u8path(u8"原图.jpg"));
        const auto png = utf8(workspace.inputDir() / u8path(u8"原图.png"));
        const auto resized = utf8(workspace.inputDir() / (size.width == 180 ? "resize.jpg" : "resize.JPEG"));
        REQUIRE(imwriteUnicode(jpeg, exact, {cv::IMWRITE_JPEG_QUALITY, 97}));
        const cv::Mat rgba(size, CV_16UC4, cv::Scalar(1234, 5678, 9012, 34567));
        REQUIRE(imwriteUnicode(png, rgba, {cv::IMWRITE_PNG_COMPRESSION, 0}));
        const auto originalPng = readBytesUnicode(png);
        const auto webp = utf8(workspace.inputDir() / "tile.WeBp");
        REQUIRE(imwriteUnicode(webp, cv::Mat(size, CV_8UC3, cv::Scalar(22, 150, 225)),
                               {cv::IMWRITE_WEBP_QUALITY, 93}));
        REQUIRE(imwriteUnicode(resized, larger, {cv::IMWRITE_JPEG_QUALITY, 97}));
        REQUIRE(writeBytesUnicode(utf8(workspace.inputDir() / "duplicate.jpeg"), readBytesUnicode(jpeg)));
        REQUIRE(writeBytesUnicode(utf8(workspace.inputDir() / "broken.jpg"), {1, 2, 3}));
        const auto mislabeled = workspace.inputDir() / "mislabeled.jpg";
        REQUIRE(writeBytesUnicode(utf8(mislabeled), originalPng));
        ImageNormalizer normalizer(size.width, size.height);
        const cv::Mat oldPixels = normalizer.centerCrop(normalizer.resizeToCover(imreadUnicode(resized)));
        std::vector<uint8_t> resizedBytes;
        REQUIRE(cv::imencode(".jpg", oldPixels, resizedBytes, {cv::IMWRITE_JPEG_QUALITY, request.encoding.jpgQuality}));
        std::unordered_map<std::string, std::vector<uint8_t>> expected;
        for (const auto& bytes : {readBytesUnicode(jpeg), originalPng, readBytesUnicode(webp), resizedBytes})
        {
            expected.emplace(pixelHash(cv::imdecode(bytes, cv::IMREAD_COLOR)), bytes);
        }
        REQUIRE(expected.size() == 4);
        const auto webpHash = pixelHash(imreadUnicode(webp));
        const auto resizedHash = pixelHash(cv::imdecode(resizedBytes, cv::IMREAD_COLOR));
        const auto build = BuildService().run(request);
        REQUIRE_MESSAGE(build.ok, build.message);
        std::vector<ImageRecord> before;
        std::unordered_map<int, TextureFeatures> originalTextures;
        {
            Database database(request.dbPath);
            before = database.allRecords();
            REQUIRE(before.size() == expected.size());
            for (const auto& record : before)
            {
                const auto pixels = imreadUnicode(record.filePath);
                CHECK(record.fileHash == pixelHash(pixels));
                CHECK(pixels.size() == size);
                CHECK(record.featureVersion == FeatureExtractor::featureVersion());
                REQUIRE(expected.count(record.fileHash) == 1);
                CHECK(readBytesUnicode(record.filePath) == expected.at(record.fileHash));
                if (record.fileHash == webpHash)
                {
                    CHECK(u8path(record.filePath).extension() == ".WeBp");
                }
                if (record.fileHash == resizedHash)
                {
                    CHECK(u8path(record.filePath).extension() == u8path(resized).extension());
                }
                if (u8path(record.filePath).extension() == ".png")
                {
                    const auto full = imreadUnicode(record.filePath, cv::IMREAD_UNCHANGED);
                    REQUIRE(full.type() == rgba.type());
                    CHECK(cv::norm(full, rgba, cv::NORM_INF) == 0);
                    CHECK(readBytesUnicode(png) == originalPng);
                }
                REQUIRE(database.readTextures({record.id}, originalTextures));
            }
            REQUIRE(database.recordRunUsage({{before[0].id, 3}}, "target", "target.png"));
        }
        request.appendMode = true;
        REQUIRE(BuildService().run(request).ok);
        auto inPlace = request;
        inPlace.inputDir = inPlace.outputDir;
        REQUIRE(writeBytesUnicode(utf8(u8path(inPlace.inputDir) / "broken.jpg"), {1, 2, 3}));
        REQUIRE(BuildService().run(inPlace).ok);
        const auto rejectedPath = u8path(inPlace.inputDir) / "new.bmp";
        for (const auto& extension : {".bmp", ".png"})
        {
            auto unindexed = rejectedPath;
            unindexed.replace_extension(extension);
            if (unindexed == rejectedPath)
            {
                requireWriteImage(unindexed, exact);
            }
            else
            {
                requireWriteImage(unindexed, larger);
            }
            const auto result = BuildService().run(inPlace);
            CHECK_FALSE(result.ok);
            CHECK(result.message.find("use a separate output directory") != std::string::npos);
            CHECK(fs::exists(unindexed));
            CHECK(fs::remove(unindexed));
        }
        {
            Database database(request.dbPath);
            const auto records = database.allRecords();
            REQUIRE(records.size() == before.size());
            const auto usage = database.topUsedImages();
            REQUIRE(usage.size() == 1);
            CHECK(std::get<0>(usage[0]) == before[0].id);
            CHECK(std::get<2>(usage[0]) == 3);
            for (const auto& record : records)
            {
                const auto old = std::find_if(before.begin(), before.end(),
                                             [&](const auto& previous)
                                             {
                                                 return previous.id == record.id;
                                             });
                REQUIRE(old != before.end());
                CHECK(record.filePath == old->filePath);
                CHECK(record.fileHash == old->fileHash);
                CHECK(record.gridLab == old->gridLab);
                std::unordered_map<int, TextureFeatures> currentTextures;
                REQUIRE(database.readTextures({record.id}, currentTextures));
                CHECK(originalTextures.at(record.id).tiny == currentTextures.at(record.id).tiny);
                CHECK(originalTextures.at(record.id).lbp == currentTextures.at(record.id).lbp);
                CHECK(readBytesUnicode(record.filePath) == expected.at(record.fileHash));
            }
        }
        REQUIRE(fs::remove(mislabeled));
        auto normalizeOnly = request;
        normalizeOnly.outputDir = utf8(workspace.root / "normalize-only");
        normalizeOnly.dbPath = utf8(u8path(normalizeOnly.outputDir) / "mosaicraft.db");
        normalizeOnly.normalizeOnly = true;
        REQUIRE(BuildService().run(normalizeOnly).ok);
        std::vector<uint8_t> normalizedJpeg;
        REQUIRE(cv::imencode(".jpg", oldPixels, normalizedJpeg, {cv::IMWRITE_JPEG_QUALITY, 100}));
        const auto normalizedJpegHash = pixelHash(cv::imdecode(normalizedJpeg, cv::IMREAD_COLOR));
        int outputs = 0;
        for (const auto& entry : fs::directory_iterator(u8path(normalizeOnly.outputDir)))
        {
            const auto path = utf8(entry.path());
            const auto pixels = imreadUnicode(path);
            REQUIRE_FALSE(pixels.empty());
            const auto bytes = readBytesUnicode(path);
            const auto hash = pixelHash(pixels);
            if (entry.path().extension() == ".png")
            {
                CHECK(bytes.size() < originalPng.size());
                const auto full = imreadUnicode(path, cv::IMREAD_UNCHANGED);
                REQUIRE(full.type() == rgba.type());
                CHECK(cv::norm(full, rgba, cv::NORM_INF) == 0);
            }
            else if (hash == normalizedJpegHash)
            {
                CHECK(bytes == normalizedJpeg);
            }
            else
            {
                CHECK(bytes == expected.at(hash));
            }
            ++outputs;
        }
        CHECK(outputs == 5);
        CHECK_FALSE(fs::exists(u8path(normalizeOnly.dbPath)));
    }
}

TEST_CASE("default color build and append keep bytes IDs usage and feature references")
{
    TempWorkspace workspace;
    auto request = makeBuildRequest(workspace);
    const auto input = workspace.inputDir() / u8path("颜色子目录");
    fs::create_directory(input);
    request.outputDir = utf8(workspace.root / u8path("渐变图库"));
    request.dbPath = utf8(u8path(request.outputDir) / "mosaicraft.db");
    request.recursive = true;
    request.threads = 4;
    // 使用 GPU 支持的尺寸，两种构建都实际覆盖各自的特征提取路径。
    request.normalizeWidth = 180;
    request.normalizeHeight = 320;
    requireWriteImage(input / "a_blue.png", cv::Mat(64, 36, CV_8UC3, cv::Scalar(255, 0, 0)));
    requireWriteImage(input / "b_green.bmp", cv::Mat(320, 180, CV_8UC3, cv::Scalar(0, 255, 0)));
    requireWriteImage(input / "z_red.jpg", cv::Mat(64, 36, CV_8UC3, cv::Scalar(0, 0, 255)));
    REQUIRE(BuildService().run(request).ok);
    auto bytes = [](const std::string& path)
    {
        std::ifstream input(u8path(path), std::ios::binary);
        return std::vector<char>(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    };
    std::vector<ImageRecord> original;
    std::unordered_map<int, std::vector<char>> originalBytes;
    {
        Database database(request.dbPath);
        original = database.allRecords();
        REQUIRE(original.size() == 3);
        CHECK(fs::exists(u8path(request.outputDir) / "000000.jpg"));
        CHECK(fs::exists(u8path(request.outputDir) / "000001.png"));
        CHECK(fs::exists(u8path(request.outputDir) / "000002.png"));
        REQUIRE(database.recordRunUsage({{original[0].id, 5}}, "target", "target.png"));
        for (const auto& record : original)
        {
            originalBytes[record.id] = bytes(record.filePath);
        }
    }
    requireWriteImage(input / "new_black.png", cv::Mat(64, 36, CV_8UC3, cv::Scalar(0, 0, 0)));
    requireWriteImage(input / "new_black_duplicate.png", cv::Mat(64, 36, CV_8UC3, cv::Scalar(0, 0, 0)));
    request.appendMode = true;
    request.benchmark = true;
    const auto appended = BuildService().run(request);
    REQUIRE_MESSAGE(appended.ok, appended.message);
    const auto &metrics = appended.runtime.metrics;
    CHECK(metrics.at("sqlLookupCount") == 5);
    CHECK(metrics.at("sqlDuplicateCount") == 3);
    CHECK(metrics.at("batchDuplicateCount") == 1);
    CHECK(metrics.at("committedBatchCount") == 1);
    CHECK(metrics.at("batchTransactionMs") >= metrics.at("batchCommitMs"));
    CHECK(metrics.at("normalizeWorkerMs") >= metrics.at("assetEncodeWorkerMs"));
    CHECK(metrics.count("pngCompactWorkerMs") == 0);
    request.benchmark = false;
    const auto repeated = BuildService().run(request);
    REQUIRE(repeated.ok);
    CHECK(repeated.runtime.metrics.count("sqlLookupCount") == 0);
    auto emptyAppend = request;
    emptyAppend.inputDir = utf8(workspace.emptyInputDir());
    REQUIRE(BuildService().run(emptyAppend).ok);
    {
        Database database(request.dbPath);
        const auto records = database.allRecords();
        REQUIRE(records.size() == 4);
        CHECK(fs::exists(u8path(request.outputDir) / "000000.png"));
        CHECK(fs::exists(u8path(request.outputDir) / "000001.jpg"));
        CHECK(fs::exists(u8path(request.outputDir) / "000002.png"));
        CHECK(fs::exists(u8path(request.outputDir) / "000003.png"));
        CHECK(database.imageColorOrders().size() == 4);
        const auto usage = database.topUsedImages();
        REQUIRE(usage.size() == 1);
        CHECK(std::get<0>(usage[0]) == original[0].id);
        CHECK(std::get<1>(usage[0]) == 1);
        CHECK(std::get<2>(usage[0]) == 5);
        for (const auto& before : original)
        {
            const auto found = std::find_if(records.begin(), records.end(),
                [&](const auto& record)
                {
                    return record.id == before.id;
                });
            REQUIRE(found != records.end());
            CHECK(bytes(found->filePath) == originalBytes.at(before.id));
            CHECK(found->fileHash == before.fileHash);
            CHECK(found->gridLab == before.gridLab);
            CHECK(found->useCount == before.useCount);
        }
    }
    CHECK(fs::exists(input / "z_red.jpg"));
    writeTargetImage(workspace.targetPath());
    auto mosaic = makeMosaicRequest(workspace);
    mosaic.dbPath = request.dbPath;
    REQUIRE(MosaicService().run(mosaic).ok);
    REQUIRE_FALSE(imreadUnicode(utf8(workspace.mosaicPath())).empty());
    auto normalized = request;
    normalized.outputDir = utf8(workspace.root / "normalized");
    fs::create_directory(u8path(normalized.outputDir));
    normalized.dbPath = utf8(u8path(normalized.outputDir) / "mosaicraft.db");
    normalized.normalizeOnly = true;
    const auto sameName = u8path("同名 素材.PNG");
    requireWriteImage(workspace.inputDir() / sameName, cv::Mat(64, 36, CV_8UC3, cv::Scalar(1, 2, 3)));
    requireWriteImage(input / sameName, cv::Mat(64, 36, CV_8UC3, cv::Scalar(4, 5, 6)));
    REQUIRE(BuildService().run(normalized).ok);
    const auto output = u8path(normalized.outputDir);
    CHECK(fs::is_regular_file(output / sameName));
    CHECK(fs::is_regular_file(output / input.filename() / sameName));
    CHECK(fs::is_regular_file(output / input.filename() / "b_green.bmp"));
    CHECK_FALSE(fs::exists(u8path(normalized.dbPath)));
}
