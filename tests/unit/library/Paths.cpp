#include "doctest.h"
#include "core/library/storage/LibraryPaths.h"
#include "core/runtime/platform/UnicodeIO.h"

#include <cctype>
#include <filesystem>
#include <stdexcept>

using namespace mosaicraft;

TEST_CASE("library paths are database relative and reject root escape")
{
    using namespace mosaicraft;
    const auto aliasRoot = std::filesystem::temp_directory_path() / std::filesystem::u8path("库 with spaces");
    const auto root = std::filesystem::weakly_canonical(aliasRoot);
    LibraryPaths paths((aliasRoot / "mosaicraft.db").u8string());
    CHECK(paths.store((root / "features" / "a.tiny").u8string()) == "features/a.tiny");
    CHECK(paths.store((aliasRoot / "features" / "a.tiny").u8string()) == "features/a.tiny");
    CHECK(paths.resolve("features/a.tiny") == (root / "features" / "a.tiny").u8string());
    for (const auto &name : {"images/id_1.png", "features/./a.tiny", "features//a.tiny", u8"images/中文.png"})
    {
        CHECK(paths.resolve(name) == (root / std::filesystem::u8path(name)).lexically_normal().u8string());
    }
    CHECK_THROWS_AS(paths.resolve("images/../outside.png"), std::invalid_argument);
    CHECK(paths.store("features/a.tiny") == "features/a.tiny");
    CHECK(paths.store("").empty());
    CHECK_THROWS_AS(paths.store((root.parent_path() / "outside.png").u8string()), std::invalid_argument);
    CHECK_THROWS_AS(paths.resolve("../outside.png"), std::invalid_argument);
    CHECK_FALSE(LibraryPaths::relative("C:/old/image.png"));
    CHECK_FALSE(LibraryPaths::relative("C:relative.png"));
    CHECK_FALSE(LibraryPaths::relative("/outside.png"));
    CHECK_FALSE(LibraryPaths::relative("features\\a.tiny"));
#ifdef _WIN32
    auto alias = (root / "features" / "a.tiny").u8string();
    alias[0] = static_cast<char>(std::tolower(alias[0]));
    CHECK(paths.store(alias) == "features/a.tiny");
#endif
}
