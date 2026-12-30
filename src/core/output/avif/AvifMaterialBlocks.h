#pragma once

#include <array>

namespace mosaicraft
{
// 同一批图块有相同的可见素材尺寸。坐标范围使用 Grid 行列号，右端和下端不含。
struct AvifMaterialBlocks
{
    unsigned left, top, right, bottom, width, height;

    bool covers(const AvifMaterialBlocks &target) const
    {
        return width >= target.width && height >= target.height;
    }
};

template<class Begin, class Visit>
void visitAvifMaterialBlocks(unsigned w, unsigned h, unsigned a, unsigned b, Begin begin, Visit visit)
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
        begin();
        // 先登记所有较大块的左上可见区域，再统计仍需编码的同尺寸块。
        // 搜索要访问所有来源，避免完整块哈希碰撞时丢失某个前缀。
        for (const auto &source : batches)
        {
            if (!source.covers(target))
            {
                continue;
            }
            for (unsigned y = source.top; y < source.bottom; ++y)
            {
                for (unsigned x = source.left; x < source.right; ++x)
                {
                    if (!visit(x, y, target.width, target.height, &source == &target))
                    {
                        return;
                    }
                }
            }
        }
    }
}
} // namespace mosaicraft
