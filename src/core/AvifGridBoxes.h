#pragma once

#include "AvifGridPlanner.h"
#include "Bmff.h"
#include <algorithm>

namespace mosaicraft::avifGrid
{
struct Item
{
    uint64_t offset = 0, length = 0;
    unsigned config = 0;
};

inline bmff::Boxes gridPayload(const AvifGridPlan &plan)
{
    // 行列各用 8 位减一表示，但 dimg 的引用总数仍只有 16 位。
    if (plan.size.empty() || !plan.rows || plan.rows > 256 || !plan.columns || plan.columns > 256 ||
        plan.count() > UINT16_MAX)
    {
        throw std::invalid_argument("invalid AVIF Grid dimensions or reference count");
    }
    const bool wide = plan.size.width > UINT16_MAX || plan.size.height > UINT16_MAX;
    bmff::Boxes grid;
    grid.number(0, 1);
    grid.number(wide, 1);
    grid.number(plan.rows - 1, 1);
    grid.number(plan.columns - 1, 1);
    grid.number(plan.size.width, wide ? 4 : 2);
    grid.number(plan.size.height, wide ? 4 : 2);
    return grid;
}

inline void writeLocations(bmff::Boxes &b, const std::vector<Item> &items, uint64_t dataStart, uint64_t end)
{
    // 只看实际 extent，文件超过 4 GiB 并不意味着每块的长度都要写成 64 位。
    uint64_t maxOffset = 0, maxLength = 0;
    for (const auto &item : items)
    {
        if (!item.length || item.offset < dataStart || item.offset > end || item.length > end - item.offset)
        {
            throw std::runtime_error("missing AVIF Grid item or extent outside mdat");
        }
        maxOffset = std::max(maxOffset, item.offset);
        maxLength = std::max(maxLength, item.length);
    }
    const unsigned offsetWidth = maxOffset > UINT32_MAX ? 8 : 4;
    const unsigned lengthWidth = maxLength > UINT32_MAX ? 8 : 4;
    const bool wide = items.size() > UINT16_MAX;
    const unsigned idWidth = wide ? 4 : 2;
    b.box("iloc", [&]
    {
        b.number(wide ? 2 : 0, 1);
        b.number(0, 3);
        b.number((offsetWidth << 12) | (lengthWidth << 8), 2);
        b.number(items.size(), idWidth);
        for (size_t i = 0; i < items.size(); ++i)
        {
            const auto &item = items[i];
            b.number(i + 1, idWidth);
            b.number(0, wide ? 4 : 2); // v2 另含 construction_method；数据总在本文件的 mdat 中。
            b.number(1, 2);
            b.number(item.offset, offsetWidth);
            b.number(item.length, lengthWidth);
        }
    });
}

constexpr unsigned maxPropertyIndex = 0x7fff;

inline void writeAssociations(bmff::Boxes &b, const std::vector<Item> &items, size_t propertyCount)
{
    // ipco 只登记实际使用的属性，最后一项的索引就是最大值。索引宽度与 Item ID 互不依赖。
    bmff::require(propertyCount >= 5 && propertyCount <= maxPropertyIndex);
    const bool wideIds = items.size() > UINT16_MAX;
    const unsigned width = propertyCount > 127 ? 2 : 1;
    const unsigned essential = width == 2 ? 0x8000 : 0x80;
    b.box("ipma", [&]
    {
        b.number(wideIds, 1);
        b.number(width == 2, 3);
        b.number(items.size(), 4);
        for (size_t i = 0; i < items.size(); ++i)
        {
            b.number(i + 1, wideIds ? 4 : 2);
            b.number(i ? 4 : 3, 1);
            b.number(i ? 2 : 1, width); // ispe
            b.number(3, width); // pixi
            b.number(4, width); // colr
            if (i)
            {
                bmff::require(items[i].config >= 5 && items[i].config <= propertyCount);
                b.number(essential | items[i].config, width);
            }
        }
    });
}

inline bmff::Boxes mediaHeader(uint64_t payload)
{
    const bool extended = payload > UINT32_MAX - 8;
    if (payload > UINT64_MAX - 16)
    {
        throw std::overflow_error("AVIF mdat size overflow");
    }
    bmff::Boxes header;
    header.number(extended ? 1 : payload + 8, 4);
    header.name("mdat");
    if (extended)
    {
        header.number(payload + 16, 8);
    }
    return header;
}
} // namespace mosaicraft::avifGrid
