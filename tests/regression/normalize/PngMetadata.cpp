#include "doctest.h"
#include "core/normalize/ImageNormalizer.h"
#include "core/normalize/NormalizeService.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "tests/support/RegressionFixtures.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <png.h>
#include <vector>
#include <zlib.h>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("same-size PNG normalization preserves indexed pixels and ancillary chunks")
{
    TempWorkspace workspace;
    using Bytes = std::vector<uint8_t>;
    auto append32 = [](Bytes &out, uint32_t value)
    {
        for (int shift = 24; shift >= 0; shift -= 8)
        {
            out.push_back(static_cast<uint8_t>(value >> shift));
        }
    };
    auto chunk = [&](Bytes &out, const char (&type)[5], const Bytes &data)
    {
        append32(out, static_cast<uint32_t>(data.size()));
        const size_t start = out.size();
        out.insert(out.end(), type, type + 4);
        out.insert(out.end(), data.begin(), data.end());
        append32(out, crc32(0, out.data() + start, static_cast<uInt>(4 + data.size())));
    };
    Bytes head{137, 80, 78, 71, 13, 10, 26, 10}, tail;
    chunk(head, "IHDR", {0, 0, 0, 32, 0, 0, 0, 32, 8, 3, 0, 0, 0});
    chunk(head, "PLTE", {0, 1, 2, 3, 4, 5});
    chunk(head, "tRNS", {0, 255});
    chunk(tail, "tEXt", {'A', 'u', 't', 'h', 'o', 'r', 0, 'M'});
    chunk(tail, "IEND", {});
    Bytes scanlines(33 * 32, 0);
    for (size_t row = 0; row < 32; ++row)
    {
        for (size_t x = 1; x < 33; x += 2)
        {
            scanlines[row * 33 + x] = 1;
        }
    }
    uLongf length = compressBound(static_cast<uLongf>(scanlines.size()));
    Bytes data(length);
    REQUIRE(compress2(data.data(), &length, scanlines.data(), static_cast<uLong>(scanlines.size()), 0) == Z_OK);
    auto original = head;
    chunk(original, "IDAT", {data.front()});
    chunk(original, "IDAT", Bytes(data.begin() + 1, data.begin() + length));
    original.insert(original.end(), tail.begin(), tail.end());
    const auto source = utf8(workspace.inputDir() / "input.PNG");
    REQUIRE(writeBytesUnicode(source, original));
    auto request = makeBuildRequest(workspace);
    request.outputDir = utf8(workspace.outputDir());
    request.normalizeWidth = request.normalizeHeight = 32;
    RuntimeContext runtime(false);
    REQUIRE(normalizeImages(request, runtime).ok);
    const auto output = fs::directory_iterator(workspace.outputDir())->path();
    CHECK(utf8(output.filename()) == "input.PNG");
    const auto packed = readBytesUnicode(utf8(output));
    REQUIRE(packed.size() >= head.size() + tail.size() + 12);
    CHECK(packed.size() < original.size());
    CHECK(std::equal(head.begin(), head.end(), packed.begin()));
    CHECK(std::equal(tail.rbegin(), tail.rend(), packed.rbegin()));
    const auto *idat = packed.data() + head.size();
    const auto compressed = packed.size() - head.size() - tail.size() - 12;
    REQUIRE(png_get_uint_32(idat) == compressed);
    Bytes restored(scanlines.size());
    length = static_cast<uLongf>(restored.size());
    REQUIRE(uncompress(restored.data(), &length, idat + 8, static_cast<uLong>(compressed)) == Z_OK);
    CHECK(length == scanlines.size());
    CHECK(restored == scanlines);
    CHECK(readBytesUnicode(source) == original);

    ImageNormalizer normalizer(32, 32);
    ImageNormalizer::StandaloneTimings timings;
    const auto pipelineOutput = utf8(workspace.outputDir() / "pipeline.PNG");
    bool saved = false;
    detail::runSmartCropPipeline(normalizer, 1, [&](size_t) { return detail::NormalizePaths{source, pipelineOutput}; },
                                 [&](bool ok) { saved = ok; }, timings);
    REQUIRE(saved);
    CHECK(readBytesUnicode(pipelineOutput) == packed);
}

TEST_CASE("library add drops only oversized PNG iTXt from the saved copy")
{
    TempWorkspace workspace;
    auto request = makeBuildRequest(workspace);
    request.backend = BackendPolicy::Cpu;
    const cv::Size size(request.normalizeWidth, request.normalizeHeight);
    requireWriteImage(workspace.inputDir() / "seed.png", cv::Mat::zeros(size, CV_8UC3));
    REQUIRE(BuildService().run(request).ok);

    const auto insertText = [](std::vector<uint8_t>& png, size_t textSize)
    {
        constexpr size_t dataSize = 6;
        const auto length = static_cast<png_uint_32>(dataSize + textSize);
        // 合法的未压缩 iTXt：一个字符的关键字，以及空语言和翻译字段。
        std::vector<uint8_t> chunk(length + 12, 'x');
        png_save_uint_32(chunk.data(), length);
        std::copy_n("iTXtK", 5, chunk.data() + 4);
        std::fill_n(chunk.data() + 9, 5, 0);
        png_save_uint_32(chunk.data() + 8 + length, crc32(0, chunk.data() + 4, length + 4));
        png.insert(png.begin() + 33, chunk.begin(), chunk.end());
    };
    std::vector<uint8_t> expected;
    REQUIRE(cv::imencode(".png", cv::Mat(size, CV_8UC3, cv::Scalar(20, 90, 170)), expected));
    insertText(expected, 12);
    auto original = expected;
    insertText(original, 8'000'000);
    const auto input = utf8(workspace.emptyInputDir() / "oversized.PNG");
    REQUIRE(writeBytesUnicode(input, original));
    request.appendMode = true;
    request.inputDir = utf8(workspace.emptyInputDir());
    const auto result = BuildService().run(request);
    REQUIRE_MESSAGE(result.ok, result.message);

    Database database(request.dbPath);
    const auto records = database.metadataRecords(false);
    REQUIRE(records.size() == 2);
    const auto repaired = std::find_if(records.begin(), records.end(), [](const auto& record)
    {
        return u8path(record.filePath).extension() == ".PNG";
    });
    REQUIRE(repaired != records.end());
    CHECK(readBytesUnicode(repaired->filePath) == expected);
    CHECK(readBytesUnicode(input) == original);
}
