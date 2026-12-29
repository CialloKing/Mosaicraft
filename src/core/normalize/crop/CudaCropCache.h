#pragma once

#include "CudaCropTuning.h"

#include <filesystem>
#include <string>

namespace mosaicraft::detail
{
class CudaCropCache
{
public:
    CudaCropCache(std::filesystem::path path, std::string key);
    int hint(const CudaCropWorkload &workload, int limit) const noexcept;
    std::optional<CudaCropPerformance> trusted(const CudaCropWorkload &workload, int limit) const noexcept;
    void save(const CudaCropTuner::Result &result) const noexcept;
    void save(const CudaCropWorkload &workload,
              const std::array<CudaCropPerformance, kCudaCropMaxSessions + 1> &performance,
              bool healthy, bool separateMemoryLimits = false) const noexcept;

private:
    std::filesystem::path m_path;
    std::string m_key;
};
}
