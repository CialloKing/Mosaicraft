#pragma once

#include <cstddef>
#include <vector>

namespace mosaicraft
{
struct MosaicRequest;
struct MosaicSelection;
struct PreviewScores;
struct PreviewWorkspace;
struct ServiceResult;
class RuntimeContext;

enum class PreviewScoreSource
{
    PreviewCache, CpuRecomputed
};

struct PreviewCandidate
{
    int imageId;
    double matchScore;
};

struct PreviewCandidateRow
{
    PreviewScoreSource source = PreviewScoreSource::PreviewCache;
    std::vector<PreviewCandidate> candidates;
};

// 请求和工作区来自同一份成功预览；换图不影响候选分数。
ServiceResult previewCandidates(const MosaicRequest &request, const MosaicSelection &selection,
                                const PreviewWorkspace &workspace, size_t position, size_t limit,
                                PreviewCandidateRow &result, RuntimeContext *runtime = nullptr);

namespace detail
{
void rankPreviewCandidates(std::vector<PreviewCandidate> &candidates, size_t limit);
bool cachedPreviewCandidates(const PreviewScores &scores, size_t position, size_t limit,
                             std::vector<PreviewCandidate> &candidates);
} // namespace detail
} // namespace mosaicraft
