#include "doctest.h"
#include "core/features/FeatureUtils.h"
#include "core/library/storage/Database.h"
#include "core/mosaic/analysis/AnalysisTiles.h"
#include "core/mosaic/matching/GridDuplicateCache.h"

#include <algorithm>
#include <array>
#include <deque>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

using namespace mosaicraft;

TEST_CASE("worst tile snapshots retain bounded details and original tie order")
{
    WorstTiles tiles;
    std::array<float, 192> grid{};
    for (int i = 0; i < 25; ++i)
    {
        grid.fill(static_cast<float>(i));
        tiles.remember(1.0, i, i * 10, i, 2, 3, 0.1, grid);
    }
    const auto ranks = tiles.ranks();
    REQUIRE(ranks.size() == 20);
    CHECK(ranks.front().second == 24);
    CHECK(ranks.back().second == 5);
    CHECK(tiles.at(24).tile == 240);
    CHECK(tiles.at(24).grid[191] == 24);
    CHECK_THROWS_AS(tiles.at(0), std::out_of_range);
}

TEST_CASE("bounded grid comparisons preserve thresholds and ordered selections")
{
    std::vector<ImageRecord> records(80);
    for (int i = 0; i < 80; ++i)
    {
        records[i].gridLab.assign(192, static_cast<float>(i / 2) * 0.1f);
    }
    records[77].gridLab.clear();
    records[78].gridLab[0] = std::numeric_limits<float>::infinity();
    records[78].gridLab[191] = std::numeric_limits<float>::quiet_NaN();
    records[79].gridLab[191] = std::numeric_limits<float>::quiet_NaN();
    GridDuplicateCache cache(records);
    const double boundary = gridDistance8x8(records[0].gridLab, records[2].gridLab);
    for (double threshold : {0.010, boundary, std::nextafter(boundary, 0.0),
                             std::nextafter(boundary, 1.0)})
    {
        for (int a = 0; a < 80; ++a)
        {
            for (int b = 0; b < 80; ++b)
            {
                CHECK(cache.similar(a, b, threshold) ==
                      (gridDistance8x8(records[a].gridLab, records[b].gridLab) < threshold));
            }
        }
    }
    for (int window : {1, 3, 50})
    {
        std::deque<int> recent;
        for (int tile = 0; tile < 90; ++tile)
        {
            std::vector<std::pair<double, int>> reference, actual;
            for (int i = 0; i < 77; ++i)
            {
                double oldScore = static_cast<double>(i % 7), newScore = oldScore;
                bool oldDuplicate = false, newDuplicate = false;
                for (int r : recent)
                {
                    oldDuplicate |= gridDistance8x8(records[i].gridLab, records[r].gridLab) < 0.010;
                    newDuplicate |= cache.similar(i, r, 0.010);
                }
                reference.emplace_back(oldScore + (oldDuplicate ? 200 : 0), i);
                actual.emplace_back(newScore + (newDuplicate ? 200 : 0), i);
            }
            std::sort(reference.begin(), reference.end());
            const int n = tile % 10 + 1;
            std::partial_sort(actual.begin(), actual.begin() + n, actual.end());
            CHECK(std::equal(actual.begin(), actual.begin() + n, reference.begin()));
            recent.push_back(actual[tile % n].second);
            if (static_cast<int>(recent.size()) > window)
            {
                recent.pop_front();
            }
        }
    }
}
