#pragma once
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace mosaicraft
{
struct AvifBytes
{
    const uint8_t *pointer = nullptr;
    size_t length = 0;
    AvifBytes() = default;
    AvifBytes(const uint8_t *data, size_t size) : pointer(data), length(size)
    {
    }
    template<class Buffer>
    AvifBytes(const Buffer &buffer) : AvifBytes(buffer.data(), buffer.size())
    {
    }
    const uint8_t *data() const
    {
        return pointer;
    }
    size_t size() const
    {
        return length;
    }
    bool empty() const
    {
        return length == 0;
    }
    const uint8_t *begin() const
    {
        return pointer;
    }
    const uint8_t *end() const
    {
        return pointer + length;
    }
    AvifBytes first(size_t size) const
    {
        return {pointer, size};
    }
    AvifBytes subspan(size_t offset) const
    {
        return {pointer + offset, length - offset};
    }
    AvifBytes subspan(size_t offset, size_t size) const
    {
        return {pointer + offset, size};
    }
};

namespace bmff
{
inline void require(bool condition)
{
    if (!condition)
    {
        throw std::runtime_error("invalid or truncated AVIF item structure");
    }
}

using Bytes = AvifBytes;
struct Reader
{
    Bytes bytes;

    Bytes take(size_t count)
    {
        require(count <= bytes.size());
        const auto result = bytes.first(count);
        bytes = bytes.subspan(count);
        return result;
    }

    uint64_t number(unsigned count)
    {
        require(count <= 8);
        uint64_t value = 0;
        for (const auto byte : take(count))
        {
            value = (value << 8) | byte;
        }
        return value;
    }
};

inline uint16_t av1DecoderConfig(Bytes record)
{
    // AV1-ISOBMFF §2.3.3：marker=1、version=1；第 4 字节未声明延迟时低四位也必须为零。
    if (record.size() < 4 || record.data()[0] != 0x81)
    {
        throw std::runtime_error("invalid AVIF av1C record length, marker or version");
    }
    const auto delay = record.data()[3];
    if ((delay & 0xe0) || (!(delay & 0x10) && (delay & 0x0f)))
    {
        throw std::runtime_error("invalid AVIF av1C reserved bits");
    }
    // libavif 比较的九个字段恰好连续占满这 16 位：profile、level、tier、两位位深标志、
    // monochrome、色度子采样 X/Y 和采样位置。延迟和可选 configOBUs 不属于这个比较键。
    return uint16_t(Reader{record.subspan(1)}.number(2));
}

struct Box
{
    std::string_view type;
    Bytes full, payload;
};

inline Box readBox(Reader &reader)
{
    const auto full = reader.bytes;
    auto size = reader.number(4);
    const auto name = reader.take(4);
    size = size == 1 ? reader.number(8) : size == 0 ? full.size() : size;
    const auto header = full.size() - reader.bytes.size();
    require(size >= header && size <= full.size());
    return {{reinterpret_cast<const char *>(name.data()), name.size()}, full.first(size_t(size)),
            reader.take(size_t(size - header))};
}

inline Bytes findBox(Bytes input, std::string_view name)
{
    Reader reader{input};
    while (!reader.bytes.empty())
    {
        const auto box = readBox(reader);
        if (box.type == name)
        {
            return box.payload;
        }
    }
    throw std::runtime_error("missing AVIF box: " + std::string(name));
}

struct Boxes : std::vector<uint8_t>
{
    void number(uint64_t value, unsigned width)
    {
        // 自适应字段选窄时应停止写出，不能静默截断偏移、长度或索引。
        if (width > 8 || (width < 8 && (value >> (width * 8)) != 0))
        {
            throw std::overflow_error("AVIF value exceeds its BMFF field width");
        }
        for (unsigned n = width; n > 0; --n)
        {
            push_back(uint8_t(value >> ((n - 1) * 8)));
        }
    }

    void name(std::string_view value)
    {
        insert(end(), value.begin(), value.end());
    }
    void append(Bytes bytes)
    {
        insert(end(), bytes.begin(), bytes.end());
    }

    template<class Write>
    void box(std::string_view type, Write write)
    {
        const auto start = size();
        number(0, 4);
        name(type);
        write();
        const auto length = size() - start;
        require(length <= UINT32_MAX);
        for (unsigned n = 0; n < 4; ++n)
        {
            (*this)[start + n] = uint8_t(length >> ((3 - n) * 8));
        }
    }
};

} // namespace bmff
} // namespace mosaicraft
