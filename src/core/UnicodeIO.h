#pragma once

#include <opencv2/core.hpp>
#include <string_view>
#include <opencv2/imgcodecs.hpp>

#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifdef _WIN32
#define NOMINMAX    // 避免 windows.h 的 min/max 宏污染 OpenCV
#include <windows.h>
#endif

namespace mosaicraft
{

// ============================================================
// pathToUtf8: std::filesystem::path → UTF-8 std::string
// ============================================================
inline std::string pathToUtf8(const std::filesystem::path& p)
{
#ifdef _WIN32
    std::wstring wstr = p.wstring();
    if (wstr.empty())
    {
        return {};
    }
    int len = WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), -1,
                                   nullptr, 0, nullptr, nullptr);
    if (len <= 0)
    {
        return p.string();  // fallback
    }
    std::string result(static_cast<std::size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), -1,
                        &result[0], len, nullptr, nullptr);
    // drop trailing null
    while (!result.empty() && result.back() == '\0')
    {
        result.pop_back();
    }
    return result;
#else
    return p.string();
#endif
}

// ============================================================
// u8path: UTF-8 std::string → std::filesystem::path
// fs::path(string) on Windows uses ACP (e.g. GBK), corrupting
// non-ASCII. This converts via wide chars first.
// ============================================================

// ============================================================
// localToUtf8: 系统本地编码(std::string from argv) → UTF-8
// ============================================================
#ifdef _WIN32
inline std::string localToUtf8(const std::string& local)
{
    if (local.empty()) return {};
    int wlen = MultiByteToWideChar(CP_ACP, 0, local.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return local;
    std::wstring wstr(wlen, L'\0');
    MultiByteToWideChar(CP_ACP, 0, local.c_str(), -1, &wstr[0], wlen);
    int ulen = WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (ulen <= 0) return local;
    std::string result(ulen, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), -1, &result[0], ulen, nullptr, nullptr);
    while (!result.empty() && result.back() == '\0') result.pop_back();
    return result;
}
#else
inline std::string localToUtf8(const std::string& local) { return local; }
#endif

// ============================================================
// u8path: UTF-8 std::string → std::filesystem::path
inline std::filesystem::path u8path(const std::string& utf8)
{
#ifdef _WIN32
    if (utf8.empty())
    {
        return {};
    }
    int len = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (len <= 0)
    {
        return std::filesystem::path(utf8);  // fallback
    }
    std::wstring wstr(static_cast<std::size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &wstr[0], len);
    while (!wstr.empty() && wstr.back() == L'\0')
    {
        wstr.pop_back();
    }
    return std::filesystem::path(wstr);
#else
    return std::filesystem::path(utf8);
#endif
}

// ============================================================
// Unicode-safe imread / imwrite
// Paths are UTF-8 encoded std::string.
// ============================================================
std::string_view signedImageFormat(std::string_view header);

inline std::vector<uint8_t> readBytesUnicode(const std::string& utf8Path, bool *nativeImage = nullptr)
{
    std::ifstream ifs(u8path(utf8Path), std::ios::binary);
    if (!ifs.is_open())
    {
        return {};
    }

    // 将压缩素材成块读入，避免为每个字节推进流迭代器与扩展向量。
    std::vector<uint8_t> data;
    std::array<uint8_t, 64 * 1024> chunk;
    while (ifs)
    {
        ifs.read(reinterpret_cast<char *>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
        // 普通素材一次打开即可交给 OpenCV，遇到原生格式则在首块停止，避免整文件驻留。
        if (nativeImage && data.empty())
        {
            const auto format = signedImageFormat({reinterpret_cast<const char *>(chunk.data()), size_t(ifs.gcount())});
            *nativeImage = format == ".jxl" || format == ".avif";
            if (*nativeImage)
            {
                return {};
            }
        }
        data.insert(data.end(), chunk.data(), chunk.data() + ifs.gcount());
    }
    if (ifs.bad())
    {
        return {};
    }
    return data;
}

inline cv::Mat decodeImageBytes(const std::vector<uint8_t> &data, int flags = cv::IMREAD_COLOR)
{
    if (data.empty())
    {
        return {};
    }
    try
    {
        return cv::imdecode(data, flags);
    }
    catch (const cv::Exception&)
    {
        // 坏图作为加载失败交给调用方计数，不能让单个 tile 中止整轮输出。
        return {};
    }
}

cv::Mat imreadUnicode(const std::string &utf8Path, int flags = cv::IMREAD_COLOR);

inline bool writeBytesUnicode(const std::string& utf8Path, const std::vector<uint8_t>& data)
{
    std::ofstream ofs(u8path(utf8Path), std::ios::binary);
    if (!ofs.is_open())
    {
        return false;
    }

    ofs.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
    ofs.close();
    return ofs.good();
}

inline bool imwriteUnicode(const std::string& utf8Path,
                            const cv::Mat& img,
                            const std::vector<int>& params = {})
{
    std::string ext = u8path(utf8Path).extension().string();
    std::vector<uint8_t> buf;
    return cv::imencode(ext, img, buf, params) && writeBytesUnicode(utf8Path, buf);
}

} // namespace mosaicraft
