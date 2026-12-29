#pragma once

#include <filesystem>

namespace mosaicraft
{
// Resolve the running executable independently of the caller's working directory.
std::filesystem::path executableDirectory();

// An empty result disables persistence. Never resolve application data relative to the working directory.
std::filesystem::path localDataDirectory();
}
