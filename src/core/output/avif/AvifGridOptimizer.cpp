#include "AvifGridOptimizer.h"
#include "AvifGridWriter.h"
#include "AvifMaterialBlocks.h"
#include "core/runtime/RuntimeContext.h"

#include <algorithm>
#include <chrono>
#include <queue>
#include <tuple>
#include <vector>

namespace mosaicraft
{
namespace
{
using Clock = std::chrono::steady_clock;

uint64_t mix(uint64_t x)
{
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

struct Hash
{
    uint64_t lo, hi;

    bool operator==(Hash b) const
    {
        return lo == b.lo && hi == b.hi;
    }
    Hash operator+(Hash b) const
    {
        return {lo + b.lo, hi + b.hi};
    }
    Hash operator-(Hash b) const
    {
        return {lo - b.lo, hi - b.hi};
    }
    Hash operator*(Hash b) const
    {
        return {lo * b.lo, hi * b.hi};
    }
};

struct Prefix
{
    size_t stride;
    std::vector<Hash> table, px, py;
    // 缓存左上角预筛用的短指纹，候选搜索无需再次回查图库记录。
    std::vector<uint16_t> anchors;

    Prefix(const AvifMergeRange &r, const AvifMaterialLayout &ids)
        : stride(r.width + 1), table(stride * (r.height + 1)), px(r.lastX + 1), py(r.lastY + 1),
          anchors(size_t(r.width) * r.height)
    {
        // 两路无符号运算按模 2^64 溢出。先在行内累积，再沿列方向累积。
        constexpr Hash p{0x9e3779b97f4a7c15ULL, 0xd6e8feb86659fd93ULL};
        constexpr Hash q{0xa0761d6478bd642fULL, 0xe7037ed1a0b428dbULL};
        px[0] = py[0] = {1, 1};
        for (size_t x = 1; x < px.size(); ++x)
        {
            px[x] = px[x - 1] * p;
        }
        for (size_t y = 1; y < py.size(); ++y)
        {
            py[y] = py[y - 1] * q;
        }
        size_t index = 0;
        for (size_t y = 1; y <= r.height; ++y)
        {
            Hash row{};
            auto *out = table.data() + y * stride;
            const auto *above = out - stride;
            for (unsigned x = 1; x <= r.width; ++x)
            {
                if (ids.runtime && index % 16384 == 0)
                {
                    ids.runtime->checkCanceled();
                }
                const auto v = uint64_t(ids.at(index));
                const Hash value{mix(v + p.hi), mix(v + q.lo)};
                anchors[index++] = uint16_t(value.lo);
                row = row * p + value;
                out[x] = row + above[x] * q;
            }
        }
    }

    Hash rect(unsigned x, unsigned y, unsigned w, unsigned h) const
    {
        const size_t top = y * stride + x, bottom = top + h * stride;
        const auto a = table[bottom + w] - table[bottom] * px[w];
        const auto b = table[top + w] - table[top] * px[w];
        // 只查询目标块真正显示的矩形，右侧和下方的补齐像素不参与匹配。
        return a - b * py[h] + Hash{(uint64_t(w) << 32) | h, (uint64_t(h) << 32) | w};
    }
};

struct BlockSet
{
    // 最大候选不超过 65280 格，小图按实际几何上界分配，每轮只更新代号。
    static unsigned capacity(const AvifMergeRange &r)
    {
        const auto columns = 1 + (r.width - 1) / r.firstX;
        const auto rows = 1 + (r.height - 1) / r.firstY;
        unsigned size = 2;
        while (size < 2 * std::min(r.maxBlocks, columns * rows))
        {
            size *= 2;
        }
        return size;
    }

    std::vector<unsigned> stamps;
    std::vector<Hash> keys;

    explicit BlockSet(const AvifMergeRange &r) : stamps(capacity(r)), keys(stamps.size())
    {
    }

    unsigned generation = 0;
    void clear()
    {
        // 每轮使用两个代号。移除已覆盖的边缘后，仍要保留探测链。
        generation += 2;
    }

    bool update(Hash key, bool insert)
    {
        const auto mask = unsigned(stamps.size() - 1);
        unsigned slot = unsigned(mix(key.lo + 0x9e3779b97f4a7c15ULL * key.hi)) & mask;
        while (stamps[slot] >= generation)
        {
            if (keys[slot] == key)
            {
                if (insert || stamps[slot] != generation)
                {
                    return false;
                }
                ++stamps[slot];
                return true;
            }
            slot = (slot + 1) & mask;
        }
        if (!insert)
        {
            return false;
        }
        stamps[slot] = generation;
        keys[slot] = key;
        return true;
    }
};

struct Shape
{
    unsigned x, y;

    unsigned area() const
    {
        return x * y;
    }

    bool operator<(Shape other) const
    {
        return std::make_pair(area(), x) > std::make_pair(other.area(), other.x);
    }
};

unsigned divideUp(uint64_t n, unsigned d)
{
    return unsigned((n + d - 1) / d);
}

auto rank(const AvifGridPlan &plan, unsigned unique)
{
    const uint64_t area = plan.materialsPerBlockX * plan.materialsPerBlockY;
    // 总格数固定，含补边的面积排序等价于只比较补边。最后两项固定同分结果。
    return std::make_tuple(area * unique, -int(std::min(plan.workers, unique)), plan.count(),
                           area * plan.count(), plan.materialsPerBlockX, plan.materialsPerBlockY);
}

AvifGridPlan search(const AvifMergeRange &r, const AvifGridCandidate &candidate, const AvifMaterialLayout &ids,
                    const Prefix *prefix, uint64_t &scratch)
{
    // 每个横向倍率只保留下一个纵向候选，按面积归并，避免存储整个笛卡尔积。
    std::priority_queue<Shape> pending;
    uint64_t total = 0;
    for (unsigned x = r.firstX; x <= r.lastX; x += r.stepX)
    {
        const auto rows = r.maxBlocks / divideUp(r.width, x);
        if (!rows)
        {
            continue;
        }
        const auto y = divideUp(std::max(r.firstY, divideUp(r.height, rows)), r.stepY) * r.stepY;
        const auto end = std::min(r.lastY, r.maxArea / x);
        if (y <= end)
        {
            pending.push({x, y});
            total += 1 + (end - y) / r.stepY;
        }
    }
    std::optional<BlockSet> blocks;
    if (prefix)
    {
        blocks.emplace(r);
    }
    // 仅在尺寸表较小时缓存支配下界，跳过这项优化不会缩小搜索范围。
    const size_t stride = r.lastX + 1, cells = stride * (r.lastY + 1);
    std::vector<uint64_t> bounds;
    if (prefix && cells <= 131072)
    {
        bounds.resize(cells);
        scratch += cells * sizeof(uint64_t);
    }
    AvifGridPlan best;
    uint64_t bestCost = UINT64_MAX, visited = 0;
    unsigned bestUnique = 0, candidates = 0, pruned = 0, dominated = 0;
    while (!pending.empty())
    {
        auto shape = pending.top();
        pending.pop();
        const auto [a, b] = shape;
        const auto area = shape.area();
        if (area > bestCost)
        {
            break;
        }
        if (ids.runtime && visited % 64 == 0)
        {
            ids.runtime->checkCanceled();
            ids.runtime->advance("avif_candidates", visited, total, "candidates");
        }
        ++visited;
        shape.y += r.stepY;
        if (shape.y <= r.lastY && shape.area() <= r.maxArea)
        {
            pending.push(shape);
        }
        auto plan = candidate(a, b);
        if (!plan.grid)
        {
            continue;
        }
        ++candidates;
        if ((ids.distinct + area - 1) / area * area > bestCost)
        {
            ++pruned;
            continue;
        }
        if (!bounds.empty() && bounds[b * stride + a] > bestCost)
        {
            ++dominated;
            continue;
        }
        unsigned unique = plan.count();
        if (prefix)
        {
            const uint64_t limit = bestCost / area;
            unique = 0;
            unsigned pendingEdges = 0;
            const auto anchor = [&](size_t i)
            {
                return prefix->anchors[i];
            };
            visitAvifMaterialBlocks(r.width, r.height, a, b, anchor, [&]()
            {
                blocks->clear();
                pendingEdges = 0;
            }, [&](unsigned x, unsigned y, unsigned width, unsigned height, bool target)
            {
                if (ids.runtime && !x && y % 32 == 0)
                {
                    ids.runtime->checkCanceled();
                }
                if (blocks->update(prefix->rect(x * a, y * b, width, height), target))
                {
                    if (!target)
                    {
                        --unique;
                        return --pendingEdges != 0;
                    }
                    ++unique;
                    ++pendingEdges;
                }
                // 边缘计数在检查完较大块前可能下降，只有完整块能在登记时剪枝。
                return width != a || height != b || unique <= limit;
            });
            // 每个大块代表可拆出至多对应倍数的小块，左上可见区域的覆盖关系在拆分后仍成立。
            if (!bounds.empty())
            {
                for (unsigned j = b; j <= r.lastY; j += b)
                {
                    for (unsigned i = a; i <= r.lastX; i += a)
                    {
                        auto &bound = bounds[j * stride + i];
                        bound = std::max(bound, uint64_t(unique) * area);
                    }
                }
            }
        }
        else if (plan.materialReuseEnabled)
        {
            plan.grouped = avifWriter::groupMaterials(plan, ids.at, ids.runtime);
            unique = unsigned(plan.grouped->encode.size());
        }
        if (uint64_t(unique) * area > bestCost)
        {
            ++pruned;
            continue;
        }
        if (!best.grid || rank(plan, unique) < rank(best, bestUnique))
        {
            best = std::move(plan);
            bestUnique = unique;
            bestCost = uint64_t(unique) * area;
        }
    }
    if (ids.runtime && total)
    {
        ids.runtime->advance("avif_candidates", total, total, "candidates", true);
    }
    if (best.grid)
    {
        best.equivalentMaterials = bestCost;
        best.candidates = candidates;
        best.pruned = pruned;
        best.dominated = dominated;
        best.exactSearch = !prefix && best.materialReuseEnabled;
    }
    return best;
}
} // namespace

AvifGridPlan optimizeAvifGrid(const AvifMergeRange &r, const AvifGridCandidate &candidate,
                              const AvifMaterialLayout &ids, uint64_t available)
{
    if (r.firstX > r.lastX || r.firstY > r.lastY || r.firstX * r.firstY > r.maxArea)
    {
        return {};
    }
    const auto start = Clock::now();
    if (ids.runtime)
    {
        ids.runtime->stage("optimizing_avif_grid");
        ids.runtime->checkCanceled();
    }
    const auto hashes = uint64_t(r.width + 1) * (r.height + 1) + r.lastX + r.lastY + 2;
    const auto bytes = hashes * sizeof(Hash) + uint64_t(r.width) * r.height * sizeof(uint16_t) +
        BlockSet::capacity(r) * (sizeof(Hash) + sizeof(unsigned));
    // 搜索和正式编码分阶段使用同一预算，给候选堆、下界表和分组预留空间。
    uint64_t scratch = 0;
    AvifGridPlan best;
    if (ids.at && bytes <= SIZE_MAX && bytes + 8 * 1024 * 1024 <= available)
    {
        try
        {
            const Prefix prefix(r, ids);
            scratch = bytes;
            best = search(r, candidate, ids, &prefix, scratch);
        }
        catch (const std::bad_alloc &)
        {
            // 不需要分配前缀表的精确路径仍可完成相同搜索。
        }
        if (best.grid)
        {
            best.grouped = avifWriter::groupMaterials(best, ids.at, ids.runtime);
            const auto cost = uint64_t(best.grouped->encode.size()) * best.materialsPerBlockX * best.materialsPerBlockY;
            if (cost != best.equivalentMaterials)
            {
                // 哈希可能低估成本。丢弃由此得到的所有剪枝结果，包括整数倍下界。
                best = {};
            }
        }
    }
    if (!best.grid)
    {
        best = search(r, candidate, ids, nullptr, scratch);
    }
    if (ids.runtime)
    {
        ids.runtime->checkCanceled();
    }
    best.searchBytes = scratch;
    best.optimizationMs = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    return best;
}
} // namespace mosaicraft
