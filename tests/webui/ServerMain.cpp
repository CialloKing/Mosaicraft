#include "tests/support/TestMemory.h"
#include "webui/Server.h"

int main(int argc, char *argv[])
{
    mosaicraft::test::useNormalMemory();
    return runWebUiServer(argc, argv);
}
