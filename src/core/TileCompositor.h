#pragma once
#include "TargetImage.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <opencv2/core.hpp>
#include <stdexcept>
#include <vector>

namespace mosaicraft
{

// 只读参考图由输出任务持有；每次采样只分配一个输出小块，可供工作线程并行调用。
class TileCompositor
{
  public:
    TileCompositor(const TargetImage &target, int tilesX, int tilesY, cv::Size tileSize)
        : m_target(target), m_tilesX(tilesX), m_tilesY(tilesY), m_tileSize(tileSize)
    {
        if (target.empty() || (!target.resident().empty() && target.resident().type() != CV_8UC3) || tilesX <= 0 || tilesY <= 0 ||
            tileSize.width <= 0 || tileSize.height <= 0 || target.cols % tilesX != 0 || target.rows % tilesY != 0)
        {
            throw std::invalid_argument("overlay requires a padded BGR target matching the tile grid");
        }
        m_scaleX = target.cols / (static_cast<double>(tilesX) * tileSize.width);
        m_scaleY = target.rows / (static_cast<double>(tilesY) * tileSize.height);
    }

    static uint64_t workingBytes(cv::Size tileSize)
    {
        // 一份素材副本、一份参考小块、水平插值表和两行浮点采样，均按块计。
        return static_cast<uint64_t>(tileSize.width) * tileSize.height * 6 +
               static_cast<uint64_t>(tileSize.width) * (sizeof(Sample) + 2 * sizeof(cv::Vec3d));
    }

    void sample(size_t index, cv::Mat &reference) const
    {
        const auto column = index % m_tilesX;
        const auto row = index / m_tilesX;
        if (row >= static_cast<size_t>(m_tilesY))
        {
            throw std::out_of_range("overlay tile index exceeds grid");
        }
        if (m_scaleX == 1 && m_scaleY == 1)
        {
            // 输入与输出同尺寸时，采样点恰好落在原像素上。
            m_target(cv::Rect(static_cast<int>(column) * m_tileSize.width,
                              static_cast<int>(row) * m_tileSize.height,
                              m_tileSize.width, m_tileSize.height)).copyTo(reference);
            return;
        }
        reference.create(m_tileSize, CV_8UC3);
        std::vector<Sample> horizontal(m_tileSize.width);
        const double left = static_cast<double>(column) * m_tileSize.width;
        const double top = static_cast<double>(row) * m_tileSize.height;
        for (int x = 0; x < m_tileSize.width; ++x)
        {
            horizontal[x] = axis((left + x + 0.5) * m_scaleX - 0.5, m_target.cols);
        }
        // 使用全局插值坐标确定窗口，两侧邻居一并读取，不在网格边界截断。
        const int x0 = horizontal.front().first;
        const int y0 = axis((top + 0.5) * m_scaleY - 0.5, m_target.rows).first;
        const int y1 = axis((top + m_tileSize.height - 0.5) * m_scaleY - 0.5, m_target.rows).second;
        const auto pixels = m_target({x0, y0, horizontal.back().second - x0 + 1, y1 - y0 + 1});
        for (auto &h : horizontal)
        {
            h.first -= x0;
            h.second -= x0;
        }
        if (m_scaleY <= 0.5 && m_tileSize.height > 1)
        {
            sampleEnlargedRows(top, horizontal, reference, pixels, y0);
            return;
        }
        for (int y = 0; y < m_tileSize.height; ++y)
        {
            const auto vertical = axis((top + y + 0.5) * m_scaleY - 0.5, m_target.rows);
            const auto *upper = pixels.ptr<cv::Vec3b>(vertical.first - y0);
            const auto *lower = pixels.ptr<cv::Vec3b>(vertical.second - y0);
            auto *output = reference.ptr<cv::Vec3b>(y);
            for (int x = 0; x < m_tileSize.width; ++x)
            {
                const auto &h = horizontal[x];
                for (int c = 0; c < 3; ++c)
                {
                    const double a = upper[h.first][c] * (1.0 - h.weight) + upper[h.second][c] * h.weight;
                    const double b = lower[h.first][c] * (1.0 - h.weight) + lower[h.second][c] * h.weight;
                    output[x][c] = cv::saturate_cast<uchar>(a * (1.0 - vertical.weight) + b * vertical.weight);
                }
            }
        }
    }

  private:
    struct Sample
    {
        int first, second;
        double weight;
    };

    void sampleEnlargedRows(double top, const std::vector<Sample> &horizontal, cv::Mat &reference,
                            const cv::Mat &window, int y0) const
    {
        std::array<std::vector<cv::Vec3d>, 2> rows;
        std::array<int, 2> sourceRows{-1, -1};
        for (auto &row : rows)
        {
            row.resize(horizontal.size());
        }
        const auto fill = [&](int slot, int sourceRow)
        {
            if (sourceRows[slot] == sourceRow)
            {
                return;
            }
            const auto *pixels = window.ptr<cv::Vec3b>(sourceRow - y0);
            auto &values = rows[slot];
            for (int x = 0; x < m_tileSize.width; ++x)
            {
                const auto &h = horizontal[x];
                for (int c = 0; c < 3; ++c)
                {
                    values[x][c] = pixels[h.first][c] * (1.0 - h.weight) + pixels[h.second][c] * h.weight;
                }
            }
            sourceRows[slot] = sourceRow;
        };
        for (int y = 0; y < m_tileSize.height; ++y)
        {
            const auto vertical = axis((top + y + 0.5) * m_scaleY - 0.5, m_target.rows);
            // 相邻源行用不同槽位。保留双精度中间值，只在纵向插值后舍入。
            const int upperSlot = vertical.first % 2;
            const int lowerSlot = vertical.second % 2;
            fill(upperSlot, vertical.first);
            fill(lowerSlot, vertical.second);
            const auto &upper = rows[upperSlot];
            const auto &lower = rows[lowerSlot];
            auto *output = reference.ptr<cv::Vec3b>(y);
            for (int x = 0; x < m_tileSize.width; ++x)
            {
                for (int c = 0; c < 3; ++c)
                {
                    output[x][c] = cv::saturate_cast<uchar>(upper[x][c] * (1.0 - vertical.weight) +
                                                         lower[x][c] * vertical.weight);
                }
            }
        }
    }

    static Sample axis(double coordinate, int size)
    {
        // 按全图像素中心映射，跨小块读取邻居；只有参考图外边界夹紧，避免块间接缝。
        const double clipped = std::clamp(coordinate, 0.0, static_cast<double>(size - 1));
        const int first = static_cast<int>(std::floor(clipped));
        return {first, std::min(first + 1, size - 1), clipped - first};
    }

    TargetImage m_target;
    int m_tilesX, m_tilesY;
    cv::Size m_tileSize;
    double m_scaleX, m_scaleY;
};

} // namespace mosaicraft
