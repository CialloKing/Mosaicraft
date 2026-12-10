#pragma once

#include "BuildService.h"
#include "DatabaseService.h"

namespace mosaicraft
{
enum class DesktopLibraryOperation
{
    Summary, Import, Report, Check, CreateManaged, Build, Append, Maintain
};

struct DesktopLibraryRequest
{
    DesktopLibraryOperation operation;
    BuildRequest build;
    DatabaseRequest read;
};

struct DesktopLibraryResult
{
    ServiceResult status;
    std::string database;
    int width = 0, height = 0, total = 0;
    std::optional<DatabaseStats> stats;
    std::optional<DatabaseHealth> health;
    std::optional<uintmax_t> bytes;
    std::optional<bool> rebuilt;
    bool empty = false;
};

DesktopLibraryResult runDesktopLibrary(DesktopLibraryRequest request, RuntimeContext &runtime);

} // namespace mosaicraft
