#include "doctest.h"
#include "third_party/miniz/miniz.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>

TEST_CASE("ZIP64 counts and large offsets use a bounded counting sink")
{
    struct Sink
    {
        uint64_t end = 0;
        bool zip64 = false;
    };
    for (const uint64_t initial : {uint64_t(0), uint64_t(1) << 32})
    {
        Sink sink;
        mz_zip_archive archive{};
        archive.m_pIO_opaque = &sink;
        archive.m_pWrite = [](void *opaque, mz_uint64 offset, const void *data, size_t size) -> size_t
        {
            auto &sink = *static_cast<Sink *>(opaque);
            sink.end = std::max(sink.end, offset + size);
            if (size >= 4)
            {
                const auto *bytes = static_cast<const unsigned char *>(data);
                sink.zip64 = sink.zip64 || (bytes[0] == 0x50 && bytes[1] == 0x4b && bytes[2] == 6 && bytes[3] == 6);
            }
            return size;
        };
        REQUIRE(mz_zip_writer_init_v2(&archive, initial, MZ_ZIP_FLAG_WRITE_ZIP64));
        const int entries = initial ? 1 : 65536;
        for (int index = 0; index < entries; ++index)
        {
            const auto name = "project/" + std::to_string(index);
            REQUIRE(mz_zip_writer_add_mem(&archive, name.c_str(), nullptr, 0, MZ_NO_COMPRESSION));
        }
        REQUIRE(mz_zip_writer_finalize_archive(&archive));
        CHECK(archive.m_total_files == entries);
        CHECK(sink.zip64);
        CHECK(sink.end > initial);
        CHECK(sink.end - initial < 16 * 1024 * 1024);
        REQUIRE(mz_zip_writer_end(&archive));
    }
}
