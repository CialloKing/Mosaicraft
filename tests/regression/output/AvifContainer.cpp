#include "doctest.h"
#include "core/image/Bmff.h"
#include "core/output/avif/AvifContainer.h"
#include "core/output/avif/AvifGridPlanner.h"

#include <array>
#include <cstdint>

using namespace mosaicraft;

TEST_CASE("AVIF Grid selects field widths at the exact BMFF boundaries")
{
    using namespace avifContainer;
    constexpr uint64_t limit = UINT32_MAX;
    for (const uint64_t offset : {limit, limit + 1})
    {
        for (const uint64_t length : {limit, limit + 1})
        {
            bmff::Boxes b;
            writeLocations(b, {{offset, length}}, 0, offset + length);
            bmff::Reader r{bmff::findBox(b, "iloc")};
            CHECK(r.number(4) == 0);
            const auto widths = unsigned(r.number(1));
            CHECK(widths == ((offset == limit ? 0x40 : 0x80) | (length == limit ? 4 : 8)));
            r.take(9);
            CHECK(r.number(widths >> 4) == offset);
            CHECK(r.number(widths & 15) == length);
            CHECK(r.bytes.empty());
        }
    }
    bmff::Boxes b;
    CHECK_THROWS(writeLocations(b, {{UINT64_MAX, 1}}, 0, UINT64_MAX));
    CHECK_THROWS(b.number(limit + 1, 4));
    const auto shortHeader = mediaHeader(limit - 8), extendedHeader = mediaHeader(limit - 7);
    CHECK(shortHeader.size() == 8);
    CHECK(bmff::Reader{shortHeader}.number(4) == limit);
    CHECK(extendedHeader.size() == 16);
    CHECK(bmff::Reader{AvifBytes(extendedHeader).subspan(8)}.number(8) == limit + 9);
    AvifGridPlan plan;
    plan.size = {65535, 65535};
    CHECK(gridPayload(plan).size() == 8);
    plan.size.height++;
    CHECK(gridPayload(plan).size() == 12);
    plan.columns = plan.rows = 256;
    CHECK_THROWS(gridPayload(plan));
}

TEST_CASE("AVIF Grid expands property indices independently of item IDs")
{
    using namespace avifContainer;
    for (const unsigned index : {127u, 128u, maxPropertyIndex})
    {
        bmff::Boxes b;
        writeAssociations(b, {{}, {0, 0, index}}, index);
        bmff::Reader r{bmff::findBox(b, "ipma")};
        const unsigned width = index == 127 ? 1 : 2;
        CHECK(r.number(4) == width - 1);
        CHECK(r.number(4) == 2);
        r.take(3 + 3 * width);
        CHECK(r.number(2) == 2);
        CHECK(r.number(1) == 4);
        CHECK(r.number(width) == 2);
        CHECK(r.number(width) == 3);
        CHECK(r.number(width) == 4);
        CHECK(r.number(width) == (index | (width == 1 ? 0x80 : 0x8000)));
        CHECK(r.bytes.empty());
    }
    bmff::Boxes b;
    CHECK_THROWS(writeAssociations(b, {}, maxPropertyIndex + 1));
}

TEST_CASE("AVIF compatible brands follow the coded item's profile and level")
{
    using avifContainer::profileBrand;
    CHECK(profileBrand(0x0d4c, {4096, 2160}) == "MA1B");
    CHECK(profileBrand(0x0e0c, {4096, 2160}).empty());
    CHECK(profileBrand(0x100c, {4096, 4608}).empty());
    CHECK(profileBrand(0x3040, {8192, 4320}) == "MA1A");
    CHECK(profileBrand(0x3100, {8192, 4320}).empty());
    CHECK(profileBrand(0x406c, {64, 64}).empty());
    CHECK(profileBrand(0x020c, {64, 64}).empty());
}

TEST_CASE("AVIF Grid compares all nine av1C fields, not the entire record")
{
    const std::array<uint8_t, 4> record{0x81, 0x08, 0x0c, 0};
    const auto key = bmff::av1DecoderConfig(record);
    for (unsigned bit = 0; bit < 16; ++bit)
    {
        auto changed = record;
        changed[1 + bit / 8] ^= uint8_t(1u << (bit % 8));
        CHECK(bmff::av1DecoderConfig(changed) != key);
    }
    const std::array<uint8_t, 7> extra{0x81, 0x08, 0x0c, 0x10, 0x7a, 1, 0x80};
    CHECK(bmff::av1DecoderConfig(extra) == key);
    CHECK_THROWS(bmff::av1DecoderConfig(AvifBytes(record).first(3)));
    auto invalid = record;
    for (const auto header : {0x01, 0x82})
    {
        invalid[0] = uint8_t(header);
        CHECK_THROWS(bmff::av1DecoderConfig(invalid));
    }
    invalid = record;
    for (const auto reserved : {0x01, 0x30})
    {
        invalid[3] = uint8_t(reserved);
        CHECK_THROWS(bmff::av1DecoderConfig(invalid));
    }
}
