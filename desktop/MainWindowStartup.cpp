#include "MainWindow.h"

#include "ui_StartupWindow.h"

#include <QCoreApplication>
#include <QIcon>
#include <QScreen>
#include <QShortcut>
#include <QTimer>

#include <utility>

void MainWindow::start(const QString &path)
{
    startupPath = path;
    startupWindow = std::make_unique<QWidget>(nullptr, Qt::Window | Qt::CustomizeWindowHint | Qt::WindowTitleHint |
                                       Qt::WindowSystemMenuHint | Qt::WindowMinimizeButtonHint | Qt::WindowCloseButtonHint);
    Ui::StartupWindow form;
    form.setupUi(startupWindow.get());
    startupMessage = form.startupMessage;
    form.logo->setPixmap(windowIcon().pixmap(QSize(76, 76), startupWindow->devicePixelRatioF()));
    form.version->setText(QStringLiteral("v%1").arg(QCoreApplication::applicationVersion()));
    startupWindow->move(startupWindow->screen()->availableGeometry().center() - startupWindow->rect().center());
    startupWindow->installEventFilter(this);
    auto escape = new QShortcut(QKeySequence(Qt::Key_Escape), startupWindow.get());
    connect(escape, &QShortcut::activated, startupWindow.get(), &QWidget::close);
    startupWindow->show();
    QTimer::singleShot(0, this, [this] {
        if (startupWindow && startupWindow->isVisible()) checkLibrary();
    });
}

void MainWindow::finishStartup()
{
    if (!startupWindow) return;

    auto *splash = startupWindow.release();
    startupMessage = nullptr;
    if (splash->isMinimized()) showMinimized();
    else show();
    splash->hide();
    splash->deleteLater();
    updateLogWindow();

    const auto path = std::exchange(startupPath, {});
    if (!path.isEmpty())
    {
        // Opening a portable project may start the same QProcess again.
        QTimer::singleShot(0, this, [this, path] {
            if (isVisible()) openPath(path);
        });
    }
}
