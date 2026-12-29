#include "compute/cuda/DeviceBuffer.cuh"
#include "core/library/storage/Database.h"
#include "core/features/FeatureIndex.h"
#include "core/features/FeatureUtils.h"
#include "core/runtime/platform/UnicodeIO.h"

#include <cub/device/device_segmented_radix_sort.cuh>
#include <cmath>
#include <iostream>
#include <numeric>

namespace
{
using mosaicraft::computeEdgeDensity;
using mosaicraft::computeGrid8x8FromLab;
using mosaicraft::Database;
using mosaicraft::FeatureIndex;
using mosaicraft::imreadUnicode;
using mosaicraft::WorkerPool;
using mosaicraft::writeTileVector;
using mosaicraft::cuda::DeviceBuffer;
using mosaicraft::cuda::PhaseTimer;
using mosaicraft::cuda::requireCuda;

constexpr int dimensions = FeatureIndex::kDimension;
constexpr int batchRows = 8;

__global__ void flatDistances(const float *library, const float *queries, int count, float *keys, int *indices)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= count)
    {
        return;
    }
    const auto *query = queries + blockIdx.y * dimensions;
    float sum = 0;
    for (int d = 0; d < dimensions; ++d)
    {
        const float difference = library[static_cast<size_t>(d) * count + i] - query[d];
        sum = fmaf(difference, difference, sum);
    }
    const int pos = blockIdx.y * count + i;
    keys[pos] = sum;
    indices[pos] = i;
}

__global__ void copyTop(const int *rows, int count, int k, int items, int *top)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < items)
    {
        top[i] = rows[i / k * count + i % k];
    }
}
}

int main(int argc, char **argv) try
{
    if (argc != 6)
    {
        std::cerr << "usage: mosaicraft_flat_ann_benchmark DB TARGET LIBRARY_ROWS QUERIES K\n";
        return 1;
    }
    const int count = std::stoi(argv[3]), queries = std::stoi(argv[4]), k = std::stoi(argv[5]);
    if (count < 1 || count > 100000 || queries < 1 || queries > 57600 || k < 1 || k > 600 || k > count)
    {
        throw std::invalid_argument("unsupported benchmark dimensions");
    }
    Database db(argv[1], Database::OpenMode::ReadOnly);
    auto records = db.allRecords(false);
    if (records.empty())
    {
        throw std::runtime_error("empty library");
    }
    std::sort(records.begin(), records.end(), [](const auto &a, const auto &b)
    {
        return a.id < b.id;
    });
    const int native = static_cast<int>(records.size());
    const int lastId = records.back().id;
    records.reserve(count);
    for (int i = native; i < count; ++i)
    {
        records.push_back(records[i % native]);
        records.back().id = lastId + i - native + 1;
    }
    records.resize(count);
    auto target = imreadUnicode(argv[2], cv::IMREAD_COLOR);
    if (target.empty())
    {
        throw std::runtime_error("target unavailable");
    }
    const int side = static_cast<int>(std::ceil(std::sqrt(queries)));
    cv::resize(target, target, cv::Size(side * 9, int((queries + side - 1) / side) * 16));
    std::vector<float> queryVectors(static_cast<size_t>(queries) * dimensions);
    WorkerPool workers;
    workers.run(queries, [&](size_t row)
    {
        cv::Mat resized, lab;
        cv::resize(target(cv::Rect(int(row % side) * 9, int(row / side) * 16, 9, 16)), resized,
                   cv::Size(180, 320), 0, 0, cv::INTER_LINEAR);
        cv::cvtColor(resized, lab, cv::COLOR_BGR2Lab);
        const auto mean = cv::mean(lab);
        writeTileVector(mean[0], mean[1], mean[2], computeGrid8x8FromLab(lab), computeEdgeDensity(resized),
                        queryVectors.data() + row * dimensions);
    });
    std::vector<float> columnMajor(static_cast<size_t>(count) * dimensions), rowMajor(columnMajor.size());
    FeatureIndex hnsw;
    double indexMs = 0, cpuMs = 0;
    {
        PhaseTimer timer(&indexMs);
        if (!hnsw.build(records))
        {
            throw std::runtime_error("HNSW build failed");
        }
    }
    std::vector<int> approximate;
    {
        PhaseTimer timer(&cpuMs);
        approximate = hnsw.queryBatch(queryVectors, k);
    }
    for (int i = 0; i < count; ++i)
    {
        const auto &r = records[i];
        auto *row = rowMajor.data() + static_cast<size_t>(i) * dimensions;
        writeTileVector(r.avgL, r.avgA, r.avgB, r.gridLab, r.edgeDensity, row);
        for (int d = 0; d < dimensions; ++d)
        {
            columnMajor[static_cast<size_t>(d) * count + i] = row[d];
        }
    }
    DeviceBuffer<float> library, input, keys, sortedKeys;
    DeviceBuffer<int> indices, sortedIndices, offsets, top;
    DeviceBuffer<uint8_t> scratch;
    std::array<int, batchRows + 1> boundaries{};
    for (int i = 0; i <= batchRows; ++i)
    {
        boundaries[i] = i * count;
    }
    double uploadMs = 0, prepMs = 0;
    size_t scratchBytes = 0;
    {
        PhaseTimer timer(&prepMs);
        requireCuda(library.allocate(columnMajor.size() * sizeof(float)));
        requireCuda(input.allocate(batchRows * dimensions * sizeof(float)));
        requireCuda(keys.allocate(batchRows * count * sizeof(float)));
        requireCuda(sortedKeys.allocate(keys.capacityBytes()));
        requireCuda(indices.allocate(batchRows * count * sizeof(int)));
        requireCuda(sortedIndices.allocate(indices.capacityBytes()));
        requireCuda(offsets.allocate(sizeof(boundaries)));
        requireCuda(top.allocate(batchRows * k * sizeof(int)));
        requireCuda(cudaMemcpy(offsets.get(), boundaries.data(), sizeof(boundaries), cudaMemcpyHostToDevice));
        requireCuda(cub::DeviceSegmentedRadixSort::SortPairs(nullptr, scratchBytes, keys.get(), sortedKeys.get(),
            indices.get(), sortedIndices.get(), batchRows * count, batchRows, offsets.get(), offsets.get() + 1));
        requireCuda(scratch.allocate(scratchBytes));
    }
    {
        PhaseTimer timer(&uploadMs);
        requireCuda(cudaMemcpy(library.get(), columnMajor.data(), library.capacityBytes(), cudaMemcpyHostToDevice));
    }
    std::vector<int> exact(static_cast<size_t>(queries) * k);
    const auto runGpu = [&]()
    {
        for (int first = 0; first < queries; first += batchRows)
        {
            const int rows = std::min(batchRows, queries - first);
            requireCuda(cudaMemcpy(input.get(), queryVectors.data() + first * dimensions,
                                   rows * dimensions * sizeof(float), cudaMemcpyHostToDevice));
            flatDistances<<<dim3((count + 127) / 128, rows), 128>>>(library.get(), input.get(), count, keys.get(), indices.get());
            requireCuda(cudaGetLastError());
            // 输入按素材 ID 顺序排列，稳定排序保留等距候选的固定顺序。
            requireCuda(cub::DeviceSegmentedRadixSort::SortPairs(scratch.get(), scratchBytes, keys.get(), sortedKeys.get(),
                indices.get(), sortedIndices.get(), rows * count, rows, offsets.get(), offsets.get() + 1));
            copyTop<<<(rows * k + 127) / 128, 128>>>(sortedIndices.get(), count, k, rows * k, top.get());
            requireCuda(cudaGetLastError());
            requireCuda(cudaMemcpy(exact.data() + static_cast<size_t>(first) * k, top.get(), rows * k * sizeof(int),
                                   cudaMemcpyDeviceToHost));
        }
    };
    runGpu();
    double flatMs = 0;
    {
        PhaseTimer timer(&flatMs);
        runGpu();
    }
    double recall = 0;
    std::vector<int> marks(count, -1);
    for (int q = 0; q < queries; ++q)
    {
        const auto first = static_cast<size_t>(q) * k;
        for (int j = 0; j < k; ++j)
        {
            marks.at(exact[first + j]) = q;
        }
        for (int j = 0; j < k; ++j)
        {
            const int index = approximate[first + j];
            recall += index >= 0 && marks.at(index) == q;
        }
    }
    const int checked = std::min(16, queries);
    std::vector<std::pair<float, int>> ordered(count);
    for (int sample = 0; sample < checked; ++sample)
    {
        const int q = sample * queries / checked;
        const auto *query = queryVectors.data() + q * dimensions;
        for (int i = 0; i < count; ++i)
        {
            const auto *row = rowMajor.data() + static_cast<size_t>(i) * dimensions;
            float sum = 0;
            for (int d = 0; d < dimensions; ++d)
            {
                const float difference = row[d] - query[d];
                sum = std::fma(difference, difference, sum);
            }
            ordered[i] = {sum, i};
        }
        std::partial_sort(ordered.begin(), ordered.begin() + k, ordered.end());
        for (int j = 0; j < k; ++j)
        {
            if (ordered[j].second != exact[static_cast<size_t>(q) * k + j])
            {
                throw std::runtime_error("GPU Top-K disagrees with CPU exact search");
            }
        }
    }
    const auto deviceBytes = library.capacityBytes() + input.capacityBytes() + keys.capacityBytes() + sortedKeys.capacityBytes() +
                             indices.capacityBytes() + sortedIndices.capacityBytes() + offsets.capacityBytes() +
                             top.capacityBytes() + scratch.capacityBytes();
    std::cout << "{\"rows\":" << count << ",\"nativeRows\":" << std::min(native, count) << ",\"queries\":" << queries
              << ",\"k\":" << k << ",\"cpuExactChecked\":" << checked << ",\"hnswRecall\":" << recall / exact.size()
              << ",\"hnswIndexMs\":" << indexMs << ",\"hnswQueryMs\":" << cpuMs << ",\"flatPrepareMs\":" << prepMs
              << ",\"flatUploadMs\":" << uploadMs << ",\"flatQueryMs\":" << flatMs << ",\"flatDeviceBytes\":" << deviceBytes << "}\n";
    return 0;
}
catch (const std::exception &error)
{
    std::cerr << error.what() << '\n';
    return 1;
}
