#include "MainWindow.h"

#include <QTimer>

void MainWindow::start(const QString &path)
{
    show();
    if (!path.isEmpty())
    {
        QTimer::singleShot(0, this, [this, path] {
            if (isVisible())
            {
                openPath(path);
            }
        });
    }
}
