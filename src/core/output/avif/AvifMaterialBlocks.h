#pragma once

#include <array>
#include <bitset>
#include <cstdint>
#include <cstddef>

namespace mosaicraft
{
// 同一批图块有相同的可见素材尺寸。坐标范围使用 Grid 行列号，右端和下端不含。
struct AvifMaterialBlocks
{
    unsigned left, top, right, bottom, width, height;

    template<class Visit>
    bool each(Visit visit) const
    {
        for (unsigned y = top; y < bottom; ++y)
        {
            for (unsigned x = left; x < right; ++x)
            {
                if (!visit(x, y))
                {
                    return false;
                }
            }
        }
        return true;
    }

    bool covers(const AvifMaterialBlocks &target) const
    {
        return width >= target.width && height >= target.height;
    }
};

template<class At, class Begin, class Visit>
void visitAvifMaterialBlocks(unsigned w, unsigned h, unsigned a, unsigned b,
                             const At &at, Begin begin, Visit visit)
{
    const unsigned x = w / a, y = h / b, dx = w % a, dy = h % b;
    // 大块先行。右边与底边不能相互替代，但两者都可能覆盖右下角。
    const std::array batches
    {
        AvifMaterialBlocks{0, 0, x, y, a, b},
        AvifMaterialBlocks{x, 0, x + 1, y, dx, b},
        AvifMaterialBlocks{0, y, x, y + 1, a, dy},
        AvifMaterialBlocks{x, y, x + 1, y + 1, dx, dy}
    };
    for (const auto &target : batches)
    {
        if (!target.width || !target.height || target.left == target.right || target.top == target.bottom)
        {
            continue;
        }
        // 左上角素材不同即可排除。短指纹命中后仍需核实整个可见矩形。
        const bool edge = &target != &batches.front();
        std::bitset<4096> starts;
        const auto anchor = [&](unsigned column, unsigned row)
        {
            return uint64_t(at(size_t(row) * b * w + column * a)) % starts.size();
        };
        begin();
        // 先登记同尺寸需求，右边和底边各最多 256 个，角落只有一个。
        if (!target.each([&](unsigned x, unsigned y)
        {
            if (edge)
            {
                starts.set(anchor(x, y));
            }
            return visit(x, y, target.width, target.height, true);
        }))
        {
            return;
        }
        // 覆盖全部需求即可停。搜索不能只看完整块哈希的代表，碰撞可能掩盖可用来源。
        for (const auto &source : batches)
        {
            if (&source == &target)
            {
                break;
            }
            if (source.covers(target) && !source.each([&](unsigned x, unsigned y)
            {
                return !starts.test(anchor(x, y)) || visit(x, y, target.width, target.height, false);
            }))
            {
                break;
            }
        }
    }
}
} // namespace mosaicraft
