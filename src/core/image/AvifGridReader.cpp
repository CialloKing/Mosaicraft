#include "AvifInput.h"
#include "core/runtime/HostMemory.h"
#include <algorithm>
#include <set>
#include <tuple>

namespace mosaicraft
{
namespace
{
using namespace bmff;
using Range = std::pair<uint64_t, uint64_t>;

struct FileBox
{
    std::string type;
    uint64_t offset, length;
};

FileBox next(ImageFile &file, uint64_t &pos, uint64_t end)
{
    require(end - pos >= 8);
    uint8_t header[16];
    file.read(pos, header, 8);
    Reader r{{header, 8}};
    auto size = r.number(4);
    const auto type = r.take(4);
    const bool large = size == 1;
    if (large)
    {
        require(end - pos >= 16);
        file.read(pos + 8, header + 8, 8);
        size = Reader{{header + 8, 8}}.number(8);
    }
    else if (!size)
    {
        size = end - pos;
    }
    const auto start = pos + (large ? 16 : 8);
    require(size <= end - pos && size >= start - pos);
    pos += size;
    return {{reinterpret_cast<const char *>(type.data()), 4}, start, pos - start};
}

unsigned version(Reader &r, unsigned maximum)
{
    const auto v = unsigned(r.number(1));
    require(v <= maximum);
    r.take(3);
    return v;
}

void locations(AvifGrid &grid, Reader r, Range idat, const std::map<uint64_t, uint64_t> &media)
{
    const auto v = version(r, 2);
    const unsigned a = unsigned(r.number(1)), b = unsigned(r.number(1)), width = v == 2 ? 4 : 2;
    const auto count = r.number(width);
    require(count <= grid.items.size());
    size_t total = 0;
    for (size_t i = 0; i < count; ++i)
    {
        auto &item = grid.items.at(unsigned(r.number(width)));
        const auto method = v ? r.number(2) : 0;
        require(method <= 1 && r.number(2) == 0 && item.extents.empty());
        const auto base = r.number(b >> 4);
        const auto n = r.number(2);
        total += size_t(n);
        require(total <= 1'000'000);
        for (size_t e = 0; e < n; ++e)
        {
            r.number(v ? b & 15 : 0);
            const auto delta = r.number(a >> 4);
            auto length = r.number(a & 15);
            const auto limit = method ? idat.second : grid.file->length;
            require(base <= limit && delta <= limit - base);
            const auto offset = base + delta;
            if (!length)
            {
                length = limit - offset;
            }
            require(length && length <= limit - offset);
            if (!method)
            {
                auto it = media.upper_bound(offset);
                require(it != media.begin());
                --it;
                require(offset + length <= it->second);
            }
            item.extents.emplace_back(offset + (method ? idat.first : 0), length);
        }
    }
}

void references(AvifGrid &grid, Reader r)
{
    const unsigned width = version(r, 1) ? 4 : 2;
    while (!r.bytes.empty())
    {
        const auto box = readBox(r);
        Reader ref{box.payload};
        const auto id = unsigned(ref.number(width));
        auto &item = grid.items.at(id);
        const auto count = ref.number(2);
        if (box.type == "dimg")
        {
            require(item.children.empty() && item.type == "grid" && count > 0);
        }
        for (size_t i = 0; i < count; ++i)
        {
            const auto child = unsigned(ref.number(width));
            require(child != id && grid.items.count(child));
            if (box.type == "dimg")
            {
                // 只接受独立编码叶子，排除循环、嵌套派生及错误的关联。
                require(grid.items.at(child).type == "av01");
                item.children.push_back(child);
            }
            else if (box.type == "prem")
            {
                require(count == 1 && !item.premultipliedBy);
                item.premultipliedBy = child;
            }
            else if (box.type == "auxl")
            {
                const auto alpha = std::any_of(item.properties.begin(), item.properties.end(), [&](unsigned p)
                {
                    const auto prop = grid.properties.at(p);
                    return prop.type == "auxC" && prop.payload.size() > 4 &&
                        std::string_view(reinterpret_cast<const char *>(prop.payload.data() + 4),
                                         prop.payload.size() - 4).find("auxiliary:alpha") != std::string_view::npos;
                });
                if (alpha)
                {
                    auto &parent = grid.items.at(child);
                    require(!parent.alpha && !item.alpha && item.type == parent.type);
                    parent.alpha = id;
                }
            }
        }
        require(ref.bytes.empty());
    }
}

void associations(AvifGrid &grid)
{
    Reader boxes{grid.propertyData};
    Reader props{findBox(boxes.bytes, "ipco")};
    while (!props.bytes.empty())
    {
        require(grid.properties.size() < 32767);
        grid.properties.push_back(readBox(props));
    }
    while (!boxes.bytes.empty())
    {
        const auto box = readBox(boxes);
        if (box.type != "ipma")
        {
            continue;
        }
        Reader r{box.payload};
        const auto v = r.number(1), flags = r.number(3);
        require(v <= 1 && flags <= 1);
        const unsigned mask = flags ? 32768 : 128;
        const auto count = r.number(4);
        require(count <= grid.items.size());
        for (size_t i = 0; i < count; ++i)
        {
            auto &item = grid.items.at(unsigned(r.number(v ? 4 : 2)));
            const auto n = r.number(1);
            require(item.properties.size() + n <= 255);
            for (size_t j = 0; j < n; ++j)
            {
                const auto raw = unsigned(r.number(flags ? 2 : 1));
                if (!raw)
                {
                    continue;
                }
                const unsigned index = raw & (mask - 1);
                require(index && index <= grid.properties.size());
                const auto type = grid.properties[index - 1].type;
                if ((raw & mask) && type != "av1C" && type != "ispe" && type != "pixi" && type != "colr" &&
                    type != "clap" && type != "irot" && type != "imir" && type != "auxC" && type != "pasp")
                {
                    throw std::runtime_error("unknown essential AVIF property: " + std::string(type));
                }
                item.properties.push_back(index - 1);
            }
        }
    }
}

cv::Size inspectItem(const AvifGrid &grid, const AvifItem &item, ImageMetadata *info, AvifView *view)
{
    cv::Size size;
    bool config = false;
    for (auto p : item.properties)
    {
        const auto &box = grid.properties.at(p);
        Reader r{box.payload};
        if (box.type == "ispe")
        {
            require(size.empty());
            version(r, 0);
            const auto width = r.number(4), height = r.number(4);
            require(width && height && width <= 1'000'000 && height <= 1'000'000);
            size = {int(width), int(height)};
            if (view)
            {
                view->crop = {{}, size};
            }
        }
        else if (box.type == "av1C")
        {
            require(!config && r.bytes.size() >= 4);
            config = true;
            if (info)
            {
                const auto bits = r.bytes.data()[2];
                info->bitDepth = bits & 64 ? (bits & 32 ? 12 : 10) : 8;
                info->channels = bits & 16 ? 1 : 3;
            }
        }
        else if (box.type == "pixi")
        {
            version(r, 0);
            const auto n = r.number(1);
            require(n > 0 && n <= 4 && n == r.bytes.size());
            if (info)
            {
                info->channels = uint32_t(n);
                info->bitDepth = uint32_t(r.number(1));
            }
        }
        else if (box.type == "colr" && info)
        {
            const auto type = r.take(4);
            const std::string_view name(reinterpret_cast<const char *>(type.data()), 4);
            if (name == "prof" || name == "rICC")
            {
                info->icc.assign(r.bytes.begin(), r.bytes.end());
                info->colorSpace = "ICC";
            }
            else if (name == "nclx" && info->icc.empty())
            {
                const auto primaries = r.number(2), transfer = r.number(2), matrix = r.number(2);
                info->colorSpace = "nclx " + std::to_string(primaries) + "/" + std::to_string(transfer) +
                                   "/" + std::to_string(matrix);
            }
        }
        else if (box.type == "irot" || box.type == "imir" || box.type == "clap")
        {
            if (!view)
            {
                // libavif 也会把主图的变换属性关联到每个叶子。应在组合裁剪后只应用一次。
                const auto &root = grid.items.at(grid.primary).properties;
                require(std::find(root.begin(), root.end(), p) != root.end());
                continue;
            }
            require(!size.empty());
            if (box.type == "irot")
            {
                view->rotation = unsigned(r.number(1));
                require(view->rotation < 4 && view->mirror == -1);
            }
            else if (box.type == "imir")
            {
                view->mirror = int(r.number(1));
                require(view->mirror < 2);
            }
            else
            {
                require(!view->rotation && view->mirror == -1);
                const auto value = [&]
                {
                    return uint32_t(r.number(4));
                };
                view->aperture({value(), value(), value(), value(), value(), value(), value(), value()});
            }
        }
    }
    require(!size.empty() && !item.extents.empty() && (item.type == "grid" || config));
    return size;
}

void payload(ImageFile &file, const AvifItem &item, Boxes &out, uint64_t limit)
{
    for (auto [offset, length] : item.extents)
    {
        require(length <= limit && out.size() <= SIZE_MAX - length);
        const auto start = out.size();
        out.resize(start + size_t(length));
        file.read(offset, out.data() + start, size_t(length));
        limit -= length;
    }
}
} // namespace

bool AvifGrid::parse(ImageMetadata &info, const ImageRead &task)
{
    using namespace bmff;
    std::map<std::string, FileBox> fields;
    std::map<uint64_t, uint64_t> media;
    Range idat{};
    unsigned boxes = 0;
    bool meta = false, brand = false;
    uint64_t metadata = 0;
    for (uint64_t pos = 0; pos < file->length;)
    {
        const auto box = next(*file, pos, file->length);
        require(++boxes < 100000);
        if (box.type == "ftyp")
        {
            require(!brand && box.length >= 8 && box.length <= 65536);
            const auto types = file->bytes(box.offset, box.length);
            for (size_t n = 0; n + 4 <= types.size(); n += 4)
            {
                const std::string_view type(reinterpret_cast<const char *>(&types[n]), 4);
                brand |= n != 4 && (type == "avif" || type == "avis");
            }
            require(brand);
        }
        if (box.type == "mdat")
        {
            media.emplace(box.offset, pos);
        }
        if (box.type == "meta")
        {
            require(!meta && box.length >= 4);
            meta = true;
            for (uint64_t start = box.offset + 4; start < pos;)
            {
                auto field = next(*file, start, pos);
                require(++boxes < 100000);
                if (field.type == "idat")
                {
                    require(!idat.first);
                    idat = {field.offset, field.length};
                }
                if (field.type == "pitm" || field.type == "iloc" || field.type == "iinf" ||
                    field.type == "iprp" || field.type == "iref")
                {
                    metadata += field.length;
                    require(metadata <= 64 * hostMiB && fields.emplace(field.type, field).second);
                }
            }
        }
    }
    require(brand);
    if (!fields.count("pitm") || !fields.count("iinf"))
    {
        return false;
    }
    const auto load = [&](const char *name)
    {
        const auto &field = fields.at(name);
        return file->bytes(field.offset, field.length);
    };
    const auto pitm = load("pitm");
    Reader p{pitm};
    const auto wide = version(p, 1);
    primary = unsigned(p.number(wide ? 4 : 2));
    const auto data = load("iinf");
    Reader r{data};
    const auto v = version(r, 1);
    const auto count = r.number(v ? 4 : 2);
    require(count && count <= 200000);
    for (size_t i = 0; i < count; ++i)
    {
        const auto box = readBox(r);
        require(box.type == "infe");
        Reader entry{box.payload};
        const auto ver = version(entry, 3);
        require(ver >= 2);
        const unsigned id = unsigned(entry.number(ver == 3 ? 4 : 2));
        require(id && !items.count(id) && entry.number(2) == 0);
        const auto name = entry.take(4);
        items[id].type.assign(reinterpret_cast<const char *>(name.data()), 4);
    }
    auto &root = items.at(primary);
    if (root.type != "grid")
    {
        return false;
    }
    propertyData = load("iprp");
    associations(*this);
    references(*this, {load("iref")});
    locations(*this, {load("iloc")}, idat, media);
    require(!root.children.empty());
    tile = inspectItem(*this, items.at(root.children.front()), &info, nullptr);
    require(tile.width <= AVIF_DEFAULT_IMAGE_DIMENSION_LIMIT && tile.height <= AVIF_DEFAULT_IMAGE_DIMENSION_LIMIT &&
            int64_t(tile.width) * tile.height <= AVIF_DEFAULT_IMAGE_SIZE_LIMIT);
    const auto canvas = inspectItem(*this, root, &info, &view);
    const auto layout = [&](const AvifItem &item)
    {
        Boxes bytes;
        payload(*file, item, bytes, 12);
        Reader header{bytes};
        require(header.number(1) == 0);
        const auto flags = header.number(1);
        require(flags <= 1);
        const auto rows = header.number(1) + 1, cols = header.number(1) + 1;
        const unsigned width = flags ? 4 : 2;
        require(rows * cols == item.children.size() && header.number(width) == unsigned(canvas.width) &&
                header.number(width) == unsigned(canvas.height) && header.bytes.empty());
        require((cols - 1) * tile.width < unsigned(canvas.width) && cols * tile.width >= unsigned(canvas.width) &&
                (rows - 1) * tile.height < unsigned(canvas.height) && rows * tile.height >= unsigned(canvas.height));
        return int(cols);
    };
    columns = layout(root);
    if (root.alpha)
    {
        const auto &alpha = items.at(root.alpha);
        AvifView alphaView;
        require(inspectItem(*this, alpha, nullptr, &alphaView) == canvas && layout(alpha) == columns);
    }
    for (const auto &[id, item] : items)
    {
        require(!item.premultipliedBy || item.premultipliedBy == item.alpha);
        require(!item.alpha || !items.at(item.alpha).alpha);
    }
    std::map<std::tuple<std::vector<Range>, std::vector<unsigned>, unsigned, bool>, size_t> keys;
    for (size_t i = 0; i < root.children.size(); ++i)
    {
        if (task.check && i % 256 == 0)
        {
            task.check();
        }
        const auto &leaf = items.at(root.children[i]);
        require(!root.alpha || !leaf.alpha);
        require(inspectItem(*this, leaf, nullptr, nullptr) == tile);
        const auto alpha = root.alpha ? items.at(root.alpha).children.at(i) : leaf.alpha;
        if (alpha)
        {
            require(inspectItem(*this, items.at(alpha), nullptr, nullptr) == tile);
        }
        // 透明度可以按位置关联。即使多个位置引用同一彩色叶子，也要区分相应的透明平面。
        const bool prem = root.premultipliedBy || leaf.premultipliedBy;
        const auto key = keys.emplace(std::make_tuple(leaf.extents, leaf.properties, alpha, prem), keys.size());
        cells.push_back({root.children[i], alpha, prem, key.first->second});
    }
    info.format = "avif";
    info.width = view.size().width;
    info.height = view.size().height;
    info.hasAlpha = std::any_of(cells.begin(), cells.end(), [](const AvifCell &cell)
    {
        return cell.alpha != 0;
    });
    info.channels += info.hasAlpha;
    info.supportsEfficientRegionRead = true;
    return true;
}

bmff::Boxes AvifGrid::single(const AvifCell &cell) const
{
    using namespace bmff;
    Boxes data;
    data.box("ftyp", [&]
    {
        data.name("avif");
        data.number(0, 4);
        data.name("avifmif1miaf");
    });
    const unsigned count = cell.alpha ? 2 : 1;
    const AvifItem *planes[] = {&items.at(cell.color), cell.alpha ? &items.at(cell.alpha) : nullptr};
    size_t offsets[3] = {};
    data.box("mdat", [&]
    {
        const auto limit = std::max<uint64_t>(hostBufferBudget(4), hostMiB);
        for (unsigned i = 0; i < count; ++i)
        {
            offsets[i] = data.size();
            payload(*file, *planes[i], data, limit);
        }
        offsets[count] = data.size();
        require(data.size() <= UINT32_MAX);
    });
    data.box("meta", [&]
    {
        data.number(0, 4);
        data.box("hdlr", [&]
        {
            data.number(0, 8);
            data.name("pict");
            data.number(0, 8);
            data.number(0, 5);
        });
        data.box("pitm", [&]
        {
            data.number(0, 4);
            data.number(1, 2);
        });
        data.box("iloc", [&]
        {
            data.number(0, 4);
            data.number(0x4400, 2);
            data.number(count, 2);
            for (unsigned i = 0; i < count; ++i)
            {
                data.number(i + 1, 2);
                data.number(0, 2);
                data.number(1, 2);
                data.number(offsets[i], 4);
                data.number(offsets[i + 1] - offsets[i], 4);
            }
        });
        data.box("iinf", [&]
        {
            data.number(0, 4);
            data.number(count, 2);
            for (unsigned i = 0; i < count; ++i)
            {
                data.box("infe", [&]
                {
                    data.number(2, 1);
                    data.number(i, 3);
                    data.number(i + 1, 2);
                    data.number(0, 2);
                    data.name("av01");
                    data.number(0, 1);
                });
            }
        });
        if (cell.alpha)
        {
            // 交给 libavif 处理预乘透明度，避免把隐藏像素合成到黑色背景。
            data.box("iref", [&]
            {
                data.number(0, 4);
                const auto link = [&](unsigned from)
                {
                    data.number(from, 2);
                    data.number(1, 2);
                    data.number(3 - from, 2);
                };
                data.box("auxl", [&]
                {
                    link(2);
                });
                if (cell.premultiplied)
                {
                    data.box("prem", [&]
                    {
                        link(1);
                    });
                }
            });
        }
        data.box("iprp", [&]
        {
            std::vector<unsigned> selected;
            size_t first[3] = {};
            for (unsigned i = 0; i < count; ++i)
            {
                first[i] = selected.size();
                const auto owner = i ? items.at(primary).alpha : primary;
                const auto inherited = i ? "auxC" : "colr";
                if (owner)
                {
                    for (auto p : items.at(owner).properties)
                    {
                        if (properties[p].type == inherited)
                        {
                            selected.push_back(p);
                        }
                    }
                }
                const bool inherit = selected.size() != first[i];
                for (auto p : planes[i]->properties)
                {
                    const auto type = properties[p].type;
                    if (type == "ispe" || type == "av1C" || type == "pixi" || (!inherit && type == inherited))
                    {
                        selected.push_back(p);
                    }
                }
            }
            first[count] = selected.size();
            require(selected.size() < 128);
            data.box("ipco", [&]
            {
                for (auto p : selected)
                {
                    data.append(properties[p].full);
                }
            });
            data.box("ipma", [&]
            {
                data.number(0, 4);
                data.number(count, 4);
                for (unsigned i = 0; i < count; ++i)
                {
                    data.number(i + 1, 2);
                    data.number(first[i + 1] - first[i], 1);
                    for (size_t j = first[i]; j < first[i + 1]; ++j)
                    {
                        data.number((properties[selected[j]].type == "av1C" ? 128 : 0) + j + 1, 1);
                    }
                }
            });
        });
    });
    return data;
}
} // namespace mosaicraft
