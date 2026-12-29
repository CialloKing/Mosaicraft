#include "doctest.h"
#include "core/mosaic/matching/NeighborhoodState.h"
#include "core/mosaic/matching/SelectionPolicy.h"

#include <cstddef>
#include <limits>
#include <random>
#include <vector>

using namespace mosaicraft;

TEST_CASE("neighborhood penalties retain frequency and Grid windows and detect spatial repeats")
{
    using namespace mosaicraft;
    std::vector<ImageRecord> records(3);
    for (int i = 0; i < 3; ++i)
    {
        records[i].id = 100 + i;
        records[i].gridLab.assign(192, i == 1 ? 100.0f : 0.0f);
    }
    SUBCASE("frequency levels saturate without changing state during scoring")
    {
        detail::NeighborhoodState state(records, 1, 10, 100);
        const double expected[] = {210, 240, 300, 300};
        for (int i = 0; i < 4; ++i)
        {
            state.recordSelection(0);
            double score = 0;
            state.applyPenalty(score, 0);
            CHECK(score == expected[i]);
        }
        double similar = 0;
        state.applyPenalty(similar, 2);
        CHECK(similar == 200);
    }
    SUBCASE("spatial repeats use all prior positions in a clipped circle")
    {
        detail::NeighborhoodState state(records, 10, 10, 100);
        std::vector<int> selected(50, -1);
        selected[14] = 1; // 距中心正上方三格。
        selected[34] = selected[39] = 0; // 距离最近的一次选图在扫描顺序上更早。
        selected[17] = 2; // 分别相差三行三列，位于圆外。
        selected[45] = 2; // 后序位置不参与单格推荐。
        const auto penalty = [&](int index)
        {
            double score = 0;
            state.applyPenalty(score, index);
            return score;
        };
        state.prepareTile(selected, 44);
        CHECK(penalty(0) == 500);
        CHECK(penalty(1) == 500);
        CHECK(penalty(2) == 0);
        selected[34] = -1;
        state.prepareTile(selected, 40);
        CHECK(penalty(0) == 0); // 上一行最右端与下一行最左端不相邻。
        CHECK(penalty(1) == 0); // 上一格的标记已失效。
    }
    SUBCASE("replay finds vertical repeats beyond the frequency and Grid histories")
    {
        detail::NeighborhoodState state(records, 60, 2, 100);
        std::vector<int> selected(61, 1);
        selected[0] = 0;
        selected[1] = -1;
        state.replay(selected, 60);
        double score = 0;
        state.applyPenalty(score, 0);
        CHECK(score == 500);
    }
    SUBCASE("frequency and Grid windows expire independently")
    {
        detail::NeighborhoodState state(records, 1, 2, 100);
        state.recordSelection(0);
        state.recordSelection(1);
        state.recordSelection(1);
        double recentGrid = 0;
        state.applyPenalty(recentGrid, 0);
        CHECK(recentGrid == 200);
        for (int tile = 3; tile <= 50; ++tile)
        {
            state.recordSelection(1);
        }
        double expiredGrid = 0;
        state.applyPenalty(expiredGrid, 0);
        CHECK(expiredGrid == 0);
    }
}

TEST_CASE("bounded grid filter preserves full penalties through wraparound and replay")
{
    using namespace mosaicraft;
    std::vector<ImageRecord> records(18);
    for (size_t i = 0; i < records.size(); ++i)
    {
        // 包含跨桶仍相似、桶内不同、超出字节范围及非有限的 Grid。
        records[i].gridLab.assign(192, static_cast<float>(int(i / 2) * 32 - 16));
        records[i].gridLab[0] += i % 2 ? 0.125f : -0.125f;
    }
    // 只在开头选一次这条独特记录，确认转过一圈后旧槽位真的失效。
    records[14].gridLab[81] = 80.0f;
    records[15].gridLab[191] = std::numeric_limits<float>::infinity();
    records[16].gridLab[0] = std::numeric_limits<float>::quiet_NaN();
    records.back().gridLab.clear();
    detail::NeighborhoodState full(records, 7, 5, 100), filtered(records, 7, 5, 100, nullptr, 65536, 1, true);
    std::vector<int> history(140, -1);
    for (int i = 0; i < 140; ++i)
    {
        full.prepareTile(history, i);
        filtered.prepareTile(history, i);
        for (int id = 0; id < static_cast<int>(records.size()); ++id)
        {
            double a = 1.25, b = a;
            full.applyPenalty(a, id);
            filtered.applyPenalty(b, id);
            REQUIRE(a == b);
        }
        if (i % 7 != 0)
        {
            history[i] = static_cast<int>((i * 5) % records.size());
            if (i == 1 || history[i] == 14)
            {
                history[i] = i == 1 ? 14 : 0;
            }
            full.recordSelection(history[i]);
            filtered.recordSelection(history[i]);
        }
    }
    detail::NeighborhoodState replay(records, 7, 5, 100, nullptr, 65536, 1, true);
    full.prepareTile(history, 140);
    replay.replay(history, 140);
    for (int id = 0; id < static_cast<int>(records.size()); ++id)
    {
        double a = 0, b = 0;
        full.applyPenalty(a, id);
        replay.applyPenalty(b, id);
        CHECK(a == b);
    }
}

TEST_CASE("quality selection gates pure error and resolves ties by stable IDs")
{
    using namespace mosaicraft;
    std::vector<ImageRecord> records(3);
    records[0].id = 30;
    records[1].id = 10;
    records[2].id = 20;
    for (auto &record : records)
    {
        record.gridLab.assign(192, 0);
    }
    detail::NeighborhoodState legacy(records, 4, 10, 100);
    SelectionOptions options;
    options.quality = true;
    detail::SelectionPolicy policy(records, legacy, options, 0.01, 3);
    std::mt19937 rng(42);
    SelectionDiagnostic diagnostic;
    CHECK(policy.choose(0, 10, rng, diagnostic) == -1);
    policy.add(0, 0);
    policy.add(1, 0);
    policy.add(2, 0.001);
    CHECK(policy.choose(0, 1, rng, diagnostic) == 1);
    CHECK(diagnostic.qualityCandidates == 2);
    CHECK(diagnostic.limit == doctest::Approx(0.0001));
    policy.clear();
    records[0].useCount = 100000;
    policy.add(0, 1.0);
    policy.add(0, 1.0);
    policy.add(1, 1.051);
    policy.add(2, INFINITY);
    CHECK(policy.choose(1, 10, rng, diagnostic) == 0);
    CHECK(diagnostic.candidates == 2);
    CHECK(diagnostic.qualityCandidates == 1);
    CHECK(diagnostic.error <= diagnostic.limit);
}

TEST_CASE("spatial selection covers row edges and relaxes distance before quality")
{
    using namespace mosaicraft;
    std::vector<ImageRecord> records(3);
    for (int i = 0; i < 3; ++i)
    {
        records[i].id = i + 1;
        records[i].gridLab.assign(192, i == 2 ? 100.0f : 0.0f);
    }
    std::vector<int> selected(20, -1);
    SelectionOptions options;
    options.quality = options.spatial = true;
    detail::NeighborhoodState legacy(records, 5, 10, 100);
    detail::SelectionPolicy policy(records, legacy, options, 0, 3, &selected, 5);
    SelectionDiagnostic d;
    std::mt19937 rng(42);
    SUBCASE("vertical and upper-right neighbors are inspected")
    {
        selected[4] = 0;
        policy.add(0, 1);
        policy.add(2, 1.01);
        CHECK(policy.choose(8, 1, rng, d) == 2);
        CHECK(d.radius == 3);
        CHECK(d.radius3Candidates == 1);
    }
    SUBCASE("row seam is not a false spatial neighbor and old gap is absent")
    {
        selected[4] = 0;
        legacy.recordSelection(0);
        policy.add(0, 1);
        policy.add(2, 1.01);
        CHECK(policy.choose(5, 1, rng, d) == 0);
        CHECK(d.radius == 3);
    }
    SUBCASE("a sole quality candidate relaxes radius instead of error")
    {
        selected[0] = 0;
        policy.add(0, 1);
        policy.add(2, 1.5);
        CHECK(policy.choose(5, 10, rng, d) == 0);
        CHECK(d.radius == 0);
        CHECK(d.qualityCandidates == 1);
        CHECK(d.error <= d.limit);
    }
    SUBCASE("distinct similar images are avoided when an alternative exists")
    {
        selected[0] = 0;
        policy.add(1, 1);
        policy.add(2, 1.01);
        CHECK(policy.choose(1, 1, rng, d) == 2);
        CHECK_FALSE(d.similarFallback);
        policy.clear();
        policy.add(1, 1);
        CHECK(policy.choose(1, 1, rng, d) == 1);
        CHECK(d.similarFallback);
    }
}

TEST_CASE("expanded candidates merge by ID and recompute the quality boundary")
{
    using namespace mosaicraft;
    std::vector<ImageRecord> records(4);
    for (int i = 0; i < 4; ++i)
    {
        records[i].id = i + 1;
        records[i].gridLab.assign(192, i * 50.0f);
    }
    std::vector<int> selected(10, -1);
    selected[0] = 0;
    SelectionOptions options;
    options.quality = options.spatial = options.expand = true;
    detail::NeighborhoodState legacy(records, 5, 10, 100);
    detail::SelectionPolicy policy(records, legacy, options, 0, 4, &selected, 5);
    policy.add(0, 1.0);
    CHECK(policy.inspect(1).radius3Candidates == 0);
    CHECK(policy.contains(0));
    policy.add(0, 1.0);
    policy.add(1, 0.5);
    policy.add(2, 0.51);
    policy.add(3, 0.52);
    const auto d = policy.inspect(1);
    CHECK(d.candidates == 4);
    CHECK(d.qualityCandidates == 3);
    CHECK(d.radius3Candidates == 3);
    CHECK(d.limit == doctest::Approx(0.5251));
}
