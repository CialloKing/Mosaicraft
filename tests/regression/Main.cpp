#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest.h"
#include "tests/support/RegressionFixtures.h"
#include "tests/support/TestMemory.h"

#include <cstdlib>
#include <string_view>

using namespace mosaicraft;
using namespace mosaicraft::test;

int main(int argc, char **argv)
{
    if (argc == 2 && (std::string_view(argv[1]) == "--ingest-crash-before-commit" ||
                      std::string_view(argv[1]) == "--ingest-crash-after-commit"))
    {
        const auto root = fs::current_path();
        Database db(utf8(root / "mosaicraft.db"), Database::OpenMode::Recover);
        if (!db.isOpen())
        {
            return 1;
        }
        LibraryIngest ingest(db, root);
        if (!publishIngestFixture(db, ingest) ||
            (std::string_view(argv[1]) == "--ingest-crash-after-commit" && !db.commitTransaction()))
        {
            return 1;
        }
        // 仅测试目标：跳过析构和 SQLite close，保留进程崩溃时的磁盘状态。
        std::_Exit(86);
    }
    mosaicraft::test::useNormalMemory();
    return doctest::Context(argc, argv).run();
}
