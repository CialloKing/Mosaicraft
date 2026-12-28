#include "window/MainWindow.h"

void MainWindow::showLibraryStitch()
{
    if (!libraries.find(selectedLibraryId))
    {
        return;
    }
    setLibraryTab(3);
}
