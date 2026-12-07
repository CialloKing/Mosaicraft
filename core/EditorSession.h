#pragma once

#include "MosaicService.h"

#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

namespace mosaicraft
{

inline constexpr int defaultEditorMemoryPercent = 50;

struct EditorEdit
{
    size_t position = 0;
    int imageId = 0;
    std::string version;
};

struct EditorPreviewRequest
{
    MosaicRequest mosaic;
    std::filesystem::path snapshot;
    std::vector<EditorEdit> edits;
    std::string layout;
};

// BGR pixels share storage with the published frame. Replacements create a new overview.
using EditorPixels = std::shared_ptr<const cv::Mat>;

struct EditorPreviewResult
{
    ServiceResult status;
    EditorPixels overview, reference;
    std::filesystem::path snapshot;
    uint32_t seed = 0, distinctTiles = 0;
    int columns = 0, rows = 0, tileWidth = 0, tileHeight = 0;
    std::string layout;
};

struct EditorCandidate
{
    int imageId = 0;
    std::string path, name, version;
    std::optional<double> weight;
};

struct EditorCandidatesResult
{
    ServiceResult status;
    int imageId = 0;
    std::vector<EditorCandidate> items;
};

struct EditorReplaceResult
{
    ServiceResult status;
    EditorPixels overview;
    uint32_t tileKey = 0;
    int imageId = 0;
};

// A single caller serializes this session. Selection and caches stay on its task thread.
class EditorSession
{
public:
    EditorSession();
    ~EditorSession();
    EditorPreviewResult preview(EditorPreviewRequest request, RuntimeContext &runtime,
                                int memoryPercent = defaultEditorMemoryPercent);
    EditorCandidatesResult candidates(size_t position, RuntimeContext &runtime);
    EditorReplaceResult replace(const EditorEdit &edit, RuntimeContext &runtime,
                                int memoryPercent = defaultEditorMemoryPercent);
    ServiceResult exportSelection(MosaicRequest request, RuntimeContext &runtime);
    const MosaicSelection &selection() const;
    void reset();

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace mosaicraft
