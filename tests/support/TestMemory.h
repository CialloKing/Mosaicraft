#pragma once

#include "core/runtime/DesktopPreviewMemory.h"

namespace mosaicraft::test
{
// Exercise the same paths on busy CI machines and on developer workstations.
inline constexpr HostMemorySample normalMemory{16 * hostGiB, 12 * hostGiB};

inline void useNormalMemory()
{
    setDesktopMemoryTestSample(normalMemory);
}
} // namespace mosaicraft::test
