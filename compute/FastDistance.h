#pragma once
#include <cstdint>

namespace mosaicraft::compute
{
// 三个固定长度的归约共用同一调度；不把布局、精度或 ISA 假设传给兼容路径。
struct DistanceSums
{
    float grid, lbp;
    unsigned tiny;
};
using ReduceDistances = DistanceSums (*)(const float *, const float *, const float *, const float *,
                                         const uint8_t *, const uint8_t *, const float *);
using AnnDistance = float (*)(const void *, const void *, const void *);
AnnDistance acceleratedAnnDistance();
#if defined(_WIN32) && !defined(mosaicraft_core_EXPORTS)
// 取地址时直接使用 DLL 中的函数，使其与调度器返回的地址一致。
#define MOSAICRAFT_ANN_IMPORT __declspec(dllimport)
#else
#define MOSAICRAFT_ANN_IMPORT
#endif
MOSAICRAFT_ANN_IMPORT float avx2AnnDistance(const void *left, const void *right, const void *dimension);
MOSAICRAFT_ANN_IMPORT float avx512AnnDistance(const void *left, const void *right, const void *dimension);
#undef MOSAICRAFT_ANN_IMPORT
template<bool Planar>
DistanceSums vectorDistanceSums(const float *grid, const float *otherGrid, const float *lbp,
                                const float *otherLbp, const uint8_t *tiny, const uint8_t *otherTiny,
                                const float *weights);
template<bool Planar>
DistanceSums avx512DistanceSums(const float *grid, const float *otherGrid, const float *lbp,
                                const float *otherLbp, const uint8_t *tiny, const uint8_t *otherTiny,
                                const float *weights);
} // namespace mosaicraft::compute
