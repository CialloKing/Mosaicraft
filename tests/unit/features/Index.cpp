#include "doctest.h"
#include "compute/cpu/FastDistance.h"
#include "core/features/FeatureIndex.h"
#include "core/runtime/WorkerPool.h"
#include "core/runtime/platform/UnicodeIO.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <opencv2/core.hpp>
#include <random>
#include <string>
#include <vector>

using namespace mosaicraft;

TEST_CASE("ANN SIMD dispatch preserves the four-lane baseline result")
{
#if defined(_M_X64) || defined(__x86_64__)
    using namespace mosaicraft::compute;
    const auto accelerated = acceleratedAnnDistance();
    if (!cv::checkHardwareSupport(CV_CPU_AVX2))
    {
        CHECK(accelerated == nullptr);
        return;
    }
    const auto expected = cv::checkHardwareSupport(CV_CPU_AVX512_SKX) ? avx512AnnDistance : avx2AnnDistance;
    REQUIRE(accelerated == expected);
    constexpr size_t dim = mosaicraft::FeatureIndex::kDimension;
    hnswlib::L2Space baseline(dim);
    const auto distance = baseline.get_dist_func();
    std::array<float, dim> left{}, right{};
    std::mt19937 rng(42);
    std::uniform_real_distribution<float> feature(0.0f, 1.0f);
    for (int trial = 0; trial < 64; ++trial)
    {
        for (size_t i = 0; i < dim; ++i)
        {
            left[i] = feature(rng);
            right[i] = feature(rng);
        }
        CHECK(accelerated(left.data(), right.data(), &dim) == distance(left.data(), right.data(), &dim));
    }
#endif
}

TEST_CASE("ANN cache validates features and parallel queries preserve ordering")
{
    std::vector<ImageRecord> records(32);
    for (int i = 0; i < 32; ++i)
    {
        records[i].id = i * 3 + 1;
        records[i].avgL = i * 7;
        records[i].gridLab.assign(192, static_cast<float>(i));
    }
    FeatureIndex index;
    REQUIRE(index.build(records));
    CHECK(index.dimension() == 196);
    CHECK(index.visitedTableBytes() == records.size() * sizeof(hnswlib::vl_type));
    std::vector<float> query;
    buildTileVector(10, 0, 0, records[2].gridLab, {}, 0, {}, query);
    std::vector<float> queries;
    for (int i = 0; i < 20; ++i)
    {
        queries.insert(queries.end(), query.begin(), query.end());
    }
    CHECK(index.queryBatch(queries, 8, 1) == index.queryBatch(queries, 8, 4));
    WorkerPool pool(2);
    for (int k : {1, 8, 40})
    {
        std::vector<int> direct;
        index.queryBatch(queries, k, direct, pool, true);
        CHECK(direct == index.queryBatch(queries, k, 1));
    }
    const auto directory =
        std::filesystem::temp_directory_path() /
        std::filesystem::u8path("mosaicraft-ann-中文-" +
                                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory);
    const auto path = directory / "lib.ann196";
    const std::string cache = pathToUtf8(path);
    REQUIRE(index.save(cache));
    FeatureIndex loaded;
    REQUIRE(loaded.load(cache, 196, records));
    CHECK(loaded.visitedTableBytes() == index.visitedTableBytes());
    CHECK(loaded.queryBatch(queries, 8, 2) == index.queryBatch(queries, 8, 1));
    // 使用次数重排数据库行后，命中常驻图也必须翻译到本次任务的行号。
    bool hot = false;
    std::reverse(records.begin(), records.end());
    REQUIRE(loaded.load(cache, 196, records, &hot));
    CHECK(hot);
    FeatureIndex fresh;
    REQUIRE(fresh.load(cache, 196, records));
    CHECK(loaded.queryBatch(queries, 8, 1) == fresh.queryBatch(queries, 8, 1));
    CHECK_FALSE(loaded.load(cache, 708, records));
    records[0].avgL += 1;
    CHECK_FALSE(loaded.load(cache, 196, records, &hot));
    records[0].avgL -= 1;
    records[0].id += 1000;
    CHECK_FALSE(loaded.load(cache, 196, records, &hot));
    records[0].id -= 1000;
    {
        std::ofstream corrupt(path, std::ios::binary | std::ios::app);
        corrupt << 'x';
    }
    CHECK_FALSE(loaded.load(cache, 196, records, &hot));
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::u8path(cache + ".meta"));
    std::filesystem::remove(directory);
}

TEST_CASE("bruteforce removal preserves moved labels and removes the last label")
{
    hnswlib::L2Space space(2);
    hnswlib::BruteforceSearch<float> index(&space, 3);
    float point[2] = {};
    index.addPoint(point, 10);
    index.addPoint(point, 20);
    index.addPoint(point, 30);
    index.removePoint(10);
    CHECK(index.searchKnn(point, 3).size() == 2);
    index.removePoint(30);
    CHECK(index.searchKnn(point, 3).top().second == 20);
    index.removePoint(20);
    CHECK(index.searchKnn(point, 3).empty());
}
