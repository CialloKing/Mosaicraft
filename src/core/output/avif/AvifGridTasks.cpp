#include "AvifGridWriter.h"
#include "AvifMaterialBlocks.h"
#include "AvifContainer.h"
#include "core/runtime/RuntimeContext.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace mosaicraft
{
namespace avifWriter
{
std::shared_ptr<const GridTasks> groupMaterials(const AvifGridPlan &plan, const AvifMaterialId &materialAt, RuntimeContext *runtime)
{
    auto result = std::make_shared<GridTasks>();
    auto &tasks = *result;
    const unsigned count = plan.count();
    tasks.nextBlock.assign(count, count);
    tasks.encode.reserve(count);
    if (!plan.materialReuseEnabled || !materialAt)
    {
        tasks.encode.resize(count);
        std::iota(tasks.encode.begin(), tasks.encode.end(), 0);
        return result;
    }
    const auto tileW = plan.tile.width / plan.materialsPerBlockX;
    const auto tileH = plan.tile.height / plan.materialsPerBlockY;
    const unsigned materialColumns = plan.size.width / tileW;
    const unsigned materialRows = plan.size.height / tileH;
    const auto start = [&](unsigned index)
    {
        return size_t(index / plan.columns) * plan.materialsPerBlockY * materialColumns +
               (index % plan.columns) * plan.materialsPerBlockX;
    };
    // 单个合并块也可能包含数百万格，不能只在块与块之间检查取消。
    const auto checkRow = [&](unsigned row)
    {
        if (runtime && row && row % 32 == 0)
        {
            runtime->checkCanceled();
        }
    };
    const auto sameMaterials = [&](size_t a, size_t b, unsigned width, unsigned height)
    {
        for (unsigned y = 0; y < height; ++y)
        {
            checkRow(y);
            for (unsigned x = 0; x < width; ++x)
            {
                const auto offset = size_t(y) * materialColumns + x;
                if (materialAt(a + offset) != materialAt(b + offset))
                {
                    return false;
                }
            }
        }
        return true;
    };
    // 哈希只用来找候选。用原布局逐项比较，既保留顺序也无需复制素材 ID 矩阵。
    std::unordered_multimap<uint64_t, unsigned> groups;
    groups.reserve(count);
    // 只有已逐格核对的代表块才需要为后续边缘提供匹配。整除时不分配标记。
    const bool cropped = plan.size.width % plan.tile.width || plan.size.height % plan.tile.height;
    std::vector<uint8_t> alias(cropped ? count : 0);
    visitAvifMaterialBlocks(materialColumns, materialRows, plan.materialsPerBlockX, plan.materialsPerBlockY, materialAt, [&]()
    {
        groups.clear();
    }, [&](unsigned column, unsigned row, unsigned width, unsigned height, bool target)
    {
        const auto index = row * plan.columns + column;
        if (runtime && index % 64 == 0)
        {
            runtime->checkCanceled();
        }
        if (!target && alias[index])
        {
            return true;
        }
        const auto first = start(index);
        uint64_t key = (uint64_t(width) << 32) | height;
        for (unsigned y = 0; y < height; ++y)
        {
            checkRow(y);
            for (unsigned x = 0; x < width; ++x)
            {
                key = (key ^ uint64_t(materialAt(first + size_t(y) * materialColumns + x))) * 1099511628211ULL;
            }
        }
        const auto [begin, end] = groups.equal_range(key);
        const auto match = std::find_if(begin, end, [&](const auto &entry)
        {
            return sameMaterials(first, start(entry.second), width, height);
        });
        if (match == end)
        {
            if (target)
            {
                groups.emplace(key, index);
                tasks.encode.push_back(index);
            }
            return true;
        }
        const auto source = target ? match->second : index;
        const auto destination = target ? index : match->second;
        if (cropped)
        {
            alias[destination] = 1;
        }
        // 较大块命中时，该边缘可能已代表多个同尺寸块。整条链一次转交，后续不再查它。
        auto tail = destination;
        while (tasks.nextBlock[tail] != count)
        {
            tail = tasks.nextBlock[tail];
        }
        tasks.nextBlock[tail] = tasks.nextBlock[source];
        tasks.nextBlock[source] = destination;
        if (!target)
        {
            groups.erase(match);
        }
        return !groups.empty();
    });
    if (cropped)
    {
        tasks.encode.erase(std::remove_if(tasks.encode.begin(), tasks.encode.end(), [&](unsigned index)
        {
            return alias[index] != 0;
        }), tasks.encode.end());
    }
    return result;
}
} // namespace avifWriter

using avifWriter::encodeItem;
using avifWriter::gridDataStart;
using avifWriter::groupMaterials;

AvifGridSample measureAvifGrid(const AvifGridPlan &plan, const AvifEncodingOptions &options, int quality,
                               const AvifRender &render, RuntimeContext *runtime, const AvifMaterialId &materialAt,
                               unsigned maxPixels)
{
    const auto tasks = plan.grouped ? plan.grouped : groupMaterials(plan, materialAt, runtime);
    const unsigned total = unsigned(tasks->encode.size());
    auto size = plan.tile;
    // 超大编码块只取局部纹理。局部相同不能证明整块相同，不能据此扣减码流。
    if (unsigned(size.area()) > maxPixels)
    {
        const int side = int(std::sqrt(maxPixels / 4)) & ~1;
        size = {std::min(side, size.width), std::min(side, size.height)};
    }
    if (size.empty() || !total)
    {
        throw std::invalid_argument("invalid AVIF Grid sample size");
    }
    const unsigned count = std::min({total, 16U, maxPixels / size.area()});
    if (runtime)
    {
        runtime->advance("sample_regions", 0, count, "regions", true);
    }
    std::vector<EncodedAvifTile> payloads;
    uint64_t bytes = 0, saved = 0;
    for (unsigned i = 0; i < count; ++i)
    {
        if (runtime)
        {
            runtime->checkCanceled();
        }
        // 在独立编码任务上分层抽样，边缘块按正式输出的方式补齐。
        const auto index = tasks->encode[(uint64_t(2 * i + 1) * total) / (2 * count)];
        auto region = plan.region(index);
        if (size != plan.tile)
        {
            region.x += std::max(0, region.width - size.width) / 2;
            region.y += std::max(0, region.height - size.height) / 2;
            region.width = std::min(region.width, size.width);
            region.height = std::min(region.height, size.height);
        }
        cv::Mat rgb;
        render(region, size, rgb);
        auto tile = size == plan.tile ? encodeItem(rgb, plan, options, quality)
                                      : extractAvifTile(encodeAvif(rgb, plan, options, quality));
        bytes += tile.payload.size();
        if (plan.payloadDedupEnabled && size == plan.tile)
        {
            const auto duplicate = std::any_of(payloads.begin(), payloads.end(), [&](const auto &prior)
            {
                return std::equal(tile.payload.begin(), tile.payload.end(), prior.payload.begin(), prior.payload.end());
            });
            if (duplicate)
            {
                saved += tile.payload.size();
            }
            else
            {
                payloads.push_back(std::move(tile));
            }
        }
        if (runtime)
        {
            runtime->advance("sample_regions", i + 1, count, "regions", i + 1 == count);
        }
    }
    const auto pixels = uint64_t(count) * size.area();
    const auto payload = uint64_t(static_cast<long double>(bytes) * total * plan.tile.area() / pixels);
    // 仅减去已按字节确认相同的 AV1 数据，不把偶然重复率外推给未抽中的块。
    const auto metadata = gridDataStart(plan.count() + 1) + avifContainer::gridPayload(plan).size();
    return {metadata + payload - saved, pixels, count, count == total && size == plan.tile};
}
} // namespace mosaicraft
