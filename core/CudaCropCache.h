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
    void save(const CudaCropTuner::Result &result) const noexcept;

private:
    std::filesystem::path m_path;
    std::string m_key;
};
}
