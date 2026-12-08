#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <opencv2/imgproc.hpp>

#include <tiffio.h>

namespace mosaicraft
{

// ============================================================
// BigTiffWriter — libtiff 直写，支持超 65500px 尺寸
// ============================================================
class BigTiffWriter
{
public:
    BigTiffWriter(const BigTiffWriter&) = delete;
    BigTiffWriter& operator=(const BigTiffWriter&) = delete;

    BigTiffWriter(const std::string& path, int width, int height)
        : BigTiffWriter(path, width, height, false)
    {
    }

    // 仍逐行交给 libtiff；顺序流允许多行共用一个有界 strip。
    BigTiffWriter(const std::string& path, int width, int height, bool streaming, bool grouped = false)
        : m_w(width), m_h(height), m_grouped(grouped)
    {
        if (width <= 0 || height <= 0)
        {
            throw std::invalid_argument("invalid TIFF dimensions");
        }
        int64_t rawSize = static_cast<int64_t>(width) * height * 3;
        const char* mode = (rawSize > 3500LL * 1024 * 1024) ? "w8" : "w";
#ifdef _WIN32
        std::wstring wpath = std::filesystem::u8path(path).wstring();
        m_tif = TIFFOpenW(wpath.c_str(), mode);
#else
        m_tif = TIFFOpen(path.c_str(), mode);
#endif
        if (!m_tif)
        {
            throw std::runtime_error("BigTiffWriter: cannot open " + path);
        }
        TIFFSetField(m_tif, TIFFTAG_IMAGEWIDTH,      width);
        TIFFSetField(m_tif, TIFFTAG_IMAGELENGTH,     height);
        TIFFSetField(m_tif, TIFFTAG_BITSPERSAMPLE,   8);
        TIFFSetField(m_tif, TIFFTAG_SAMPLESPERPIXEL, 3);
        TIFFSetField(m_tif, TIFFTAG_ORIENTATION,     ORIENTATION_TOPLEFT);
        TIFFSetField(m_tif, TIFFTAG_PLANARCONFIG,    PLANARCONFIG_CONTIG);
        TIFFSetField(m_tif, TIFFTAG_PHOTOMETRIC,     PHOTOMETRIC_RGB);
        // 写入模式只改变 strip 布局，不改变 DPI 或压缩策略。
        TIFFSetField(m_tif, TIFFTAG_XRESOLUTION, 72.0f);
        TIFFSetField(m_tif, TIFFTAG_YRESOLUTION, 72.0f);
        TIFFSetField(m_tif, TIFFTAG_RESOLUTIONUNIT, RESUNIT_INCH);
        TIFFSetField(m_tif, TIFFTAG_COMPRESSION,
                     rawSize < 400LL * 1024 * 1024 ? COMPRESSION_LZW : COMPRESSION_NONE);
        const auto stripRows = std::clamp<uint64_t>((256 * 1024) / (uint64_t(width) * 3), 1, height);
        TIFFSetField(m_tif, TIFFTAG_ROWSPERSTRIP, streaming ? (grouped ? uint32_t(stripRows) : 1u) : uint32_t(height));
    }

    ~BigTiffWriter() { if (m_tif) TIFFClose(m_tif); }

    // 逐行写入（输入为 OpenCV BGR，逐行 cvtColor→RGB 后写 TIFF）
    bool writeMat(const uint8_t* data, int step, const std::function<void(int)> &progress = {})
    {
        if (!m_tif || !data) return false;
        const int batch = std::max(1, m_h / 200);
        for (int y = 0; y < m_h; ++y)
        {
            cv::Mat rowBGR(1, m_w, CV_8UC3,
                           const_cast<uint8_t*>(data + static_cast<size_t>(y) * step));
            cv::Mat rowRGB;
            cv::cvtColor(rowBGR, rowRGB, cv::COLOR_BGR2RGB);
            if (TIFFWriteScanline(m_tif, rowRGB.data, y, 0) < 0)
            {
                std::cerr << "  BigTiffWriter: row " << y << " failed" << std::endl;
                return false;
            }
            if (progress && ((y + 1) % batch == 0 || y + 1 == m_h))
            {
                progress(y + 1);
            }
        }
        return true;
    }

    // 逐行写入 BGR→RGB（流式用，无需完整 cv::Mat）
    bool writeRow(int y, const uint8_t* bgrRow)
    {
        if (!m_tif || !bgrRow || y < 0 || y >= m_h) return false;
        cv::Mat temporary;
        cv::Mat &rowRGB = m_grouped ? m_rgb : temporary;
        cv::Mat rowBGR(1, m_w, CV_8UC3, const_cast<uint8_t*>(bgrRow));
        cv::cvtColor(rowBGR, rowRGB, cv::COLOR_BGR2RGB);
        int rc = TIFFWriteScanline(m_tif, rowRGB.data, y, 0);
        if (rc < 0)
            std::cerr << "BigTiffWriter::writeRow failed at y=" << y << " (w=" << m_w << ")" << std::endl;
        return rc >= 0;
    }

    bool close()
    {
        if (!m_tif)
        {
            return true;
        }
        // 最后一个不完整 strip 和目录也可能写盘失败，不能等到无返回值的析构才刷新。
        const bool ok = TIFFFlush(m_tif) == 1;
        TIFFClose(m_tif);
        m_tif = nullptr;
        return ok;
    }

private:
    TIFF* m_tif = nullptr;
    cv::Mat m_rgb;
    int m_w = 0, m_h = 0;
    bool m_grouped = false;
};

} // namespace mosaicraft
