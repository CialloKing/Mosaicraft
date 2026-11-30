#include "json.hpp"
#include "miniz.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using Json = nlohmann::json;

namespace
{
struct ZipReader
{
    mz_zip_archive archive{};

    ~ZipReader()
    {
        mz_zip_reader_end(&archive);
    }
};

Json inventory(const fs::path &path)
{
#ifdef _WIN32
    std::unique_ptr<FILE, decltype(&std::fclose)> file(_wfopen(path.c_str(), L"rb"), std::fclose);
#else
    std::unique_ptr<FILE, decltype(&std::fclose)> file(std::fopen(path.c_str(), "rb"), std::fclose);
#endif
    ZipReader reader;
    if (!file || !mz_zip_reader_init_cfile(&reader.archive, file.get(), 0, MZ_ZIP_FLAG_DO_NOT_SORT_CENTRAL_DIRECTORY))
    {
        throw std::runtime_error("Cannot open ZIP: " + path.u8string());
    }

    unsigned long long uncompressedBytes = 0;
    std::vector<Json> files;
    const auto count = mz_zip_reader_get_num_files(&reader.archive);
    for (mz_uint i = 0; i < count; ++i)
    {
        mz_zip_archive_file_stat entry{};
        if (!mz_zip_reader_file_stat(&reader.archive, i, &entry))
        {
            throw std::runtime_error("Cannot read a ZIP directory entry in " + path.u8string());
        }
        if (entry.m_is_directory)
        {
            continue;
        }

        // The fixed-size filename in the stat structure can truncate long archive paths.
        const auto length = mz_zip_reader_get_filename(&reader.archive, i, nullptr, 0);
        if (length <= 1)
        {
            throw std::runtime_error("Missing ZIP entry name in " + path.u8string());
        }
        std::string name(length, '\0');
        mz_zip_reader_get_filename(&reader.archive, i, name.data(), length);
        name.pop_back();
        if (name.compare(0, 2, "./") == 0)
        {
            name.erase(0, 2);
        }
        files.push_back({{"file", name}, {"bytes", entry.m_uncomp_size}, {"compressedBytes", entry.m_comp_size}});
        uncompressedBytes += entry.m_uncomp_size;
    }
    std::sort(files.begin(), files.end(), [](const Json &a, const Json &b)
    {
        return a.at("file") < b.at("file");
    });
    return {{"files", files}, {"uncompressedBytes", uncompressedBytes}};
}
}

#ifdef _WIN32
int wmain(int argc, wchar_t **argv)
#else
int main(int argc, char **argv)
#endif
{
    try
    {
        if (argc != 2)
        {
            throw std::runtime_error("Usage: mosaicraft_zip_info <archive.zip>");
        }
        std::cout << inventory(argv[1]).dump() << '\n';
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
