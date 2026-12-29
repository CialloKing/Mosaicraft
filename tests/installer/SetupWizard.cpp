#include "SetupPlan.h"
#include "SetupWizard.h"

#include <QApplication>
#include <QCheckBox>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFrame>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QProgressBar>
#include <QStackedWidget>
#include <QTemporaryDir>
#include <QTextBlock>
#include <QTextEdit>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <QtMath>
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace {
void check(bool ok, const char *message)
{
    if (!ok) throw std::runtime_error(message);
}

QStringList requested;
BOOL WINAPI cancelApproval(SHELLEXECUTEINFOW *request)
{
    check(request->hwnd && std::wstring(request->lpVerb) == L"runas" &&
          sameDirectory(QString::fromWCharArray(request->lpFile), QCoreApplication::applicationFilePath()) &&
          (request->fMask & SEE_MASK_NOCLOSEPROCESS), "Approval did not target the original installer.");
    requested = QString::fromWCharArray(request->lpParameters).split(' ');
    SetLastError(ERROR_CANCELLED);
    return FALSE;
}

BOOL WINAPI startLogWriter(SHELLEXECUTEINFOW *request)
{
    cancelApproval(request);
    const auto program = QDir::toNativeSeparators(QCoreApplication::applicationFilePath()).toStdWString();
    std::wstring command = L"\"" + program + L"\" --test-log-writer " + requested.at(1).toStdWString();
    if (requested.at(2) == "install") command += L" " + requested.at(4).toStdWString() + L" " + requested.at(3).toStdWString();
    STARTUPINFOW startup{sizeof(STARTUPINFOW)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &startup, &process)) return FALSE;
    CloseHandle(process.hThread);
    request->hProcess = process.hProcess;
    return TRUE;
}

QByteArray readBytes(const QString &path)
{
    QFile file(path);
    check(file.open(QIODevice::ReadOnly), "Missing test input file.");
    return file.readAll();
}

void writeBytes(const QString &path, const QByteArray &data)
{
    QFile file(path);
    check(file.open(QIODevice::WriteOnly) && file.write(data) == data.size(), "Cannot write test data.");
}

int writeTestLog(const QString &id, const QString &directoryToken, int choices)
{
    if (QUuid(id).isNull()) return 1;
    const auto pipe = std::wstring(L"\\\\.\\pipe\\Mosaicraft.Setup.") + id.toStdWString();
    HANDLE stream = CreateFileW(pipe.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS, nullptr);
    if (stream == INVALID_HANDLE_VALUE) return 2;
    const QByteArray line("Extracting test component\n");
    DWORD written = 0;
    WriteFile(stream, line.constData(), DWORD(line.size()), &written, nullptr);
    FlushFileBuffers(stream);
    CloseHandle(stream);
    if (written != line.size()) return 3;
    if (directoryToken.isEmpty()) return 42;
    QThread::msleep(550);
    const QDir destination(QString::fromUtf8(QByteArray::fromBase64(directoryToken.toLatin1(), QByteArray::Base64UrlEncoding)));
    InstallPlan selection;
    selection.webUi = choices & 4;
    selection.smartCrop = choices & 8;
    const auto mediaPackages = availablePackages(QCoreApplication::applicationDirPath());
    QByteArray manifest("<Packages>");
    for (const auto &id : selectedPackages(selection)) {
        const auto package = mediaPackages.value(id);
        manifest += "<Package><Name>" + id.toUtf8() + "</Name><Version>" + package.version.toUtf8()
            + "</Version><ContentSha1>" + package.contentSha1.toUtf8() + "</ContentSha1></Package>";
    }
    writeBytes(destination.filePath("components.xml"), manifest + "</Packages>");
    writeBytes(destination.filePath("InstallationLog.txt"), line);
    writeBytes(destination.filePath("MosaicraftDesktop.exe"), "fixture");
    return 0;
}

void checkBorder(QWidget &wizard, QPushButton &button)
{
    const auto capture = wizard.grab();
    const auto im = capture.toImage();
    const qreal scale = capture.devicePixelRatio();
    const auto at = button.mapTo(&wizard, QPoint());
    const int left = qRound(at.x() * scale), right = qRound((at.x() + button.width()) * scale);
    const int top = qRound(at.y() * scale), bottom = qRound((at.y() + button.height()) * scale);
    const int mx = (left + right) / 2, my = (top + bottom) / 2;
    auto coverage = [&](int x, int y) {
        const auto color = im.pixelColor(x, y);
        return qMax(0.0, (color.green() - color.red()) / 169.0);
    };
    qreal west = 0, east = 0, north = 0, south = 0;
    for (int i = -2; i < qCeil(3 * scale) + 1; ++i) {
        west += coverage(left + i, my);
        east += coverage(right - 1 - i, my);
        north += coverage(mx, top + i);
        south += coverage(mx, bottom - 1 - i);
    }
    const int edge = qMax(1, qRound(scale));
    check(qAbs(west-edge) < 0.2 && qAbs(east-west) < 0.16 &&
          qAbs(north-edge) < 0.2 && qAbs(south-north) < 0.16, "Unequal button border coverage.");
}

void checkPageFrame(QWidget &wizard, QWidget &page, QPushButton &next)
{
    const auto heading = page.findChild<QLabel *>("heading");
    const auto hint = page.findChild<QLabel *>("pageHint");
    const auto divider = page.findChild<QFrame *>("setupDivider");
    const auto body = page.findChild<QFrame *>("pageContent");
    const auto footer = wizard.findChild<QFrame *>("pageFooter");
    check(heading && hint && divider && body && footer, "Wizard page is missing its common frame.");
    const auto footerLine = footer->findChild<QFrame *>("setupDivider");
    auto top = [&](const QWidget *w) { return w->mapTo(&wizard, QPoint()).y(); };
    check(footerLine && divider->width() == wizard.width() && footerLine->width() == wizard.width() &&
          top(heading) < top(hint) && top(hint) + hint->height() <= top(divider) &&
          top(divider) < top(body) && top(body) + body->height() <= top(footerLine) &&
          top(footerLine) < top(&next), "Title, body and footer are not separated.");
}

QString displayText(QString caption) { return caption.remove(u'&'); }

void enterInstallDirectory(QLineEdit &field, QPushButton &next, const QString &path)
{
    field.setText(path);
    // The wizard validates edits on a timer, so Next may still reflect the previous path.
    QElapsedTimer timer;
    timer.start();
    while (!next.isEnabled() && timer.elapsed() < 5000)
    {
        QApplication::processEvents();
        QThread::msleep(10);
    }
    check(next.isEnabled(), "A valid installation directory did not enable Next.");
}

void exercise(const QString &captures)
{
    QTemporaryDir destination(QDir::tempPath() + QStringLiteral("/Mosaicraft 安装 测试-XXXXXX"));
    check(destination.isValid(), "Cannot create a temporary destination.");
    qputenv("MOSAICRAFT_SETUP_MEDIA", QCoreApplication::applicationFilePath().toUtf8());
    // Exercise a fresh install even on developer machines with an existing installation.
    auto wizard = makeSetupWizard({"fr-FR", "zh-Hans-CN"}, {}, {}, cancelApproval);
    wizard->setAttribute(Qt::WA_DontShowOnScreen);
    wizard->show();
    auto stack = wizard->findChild<QStackedWidget *>();
    auto next = wizard->findChild<QPushButton *>("primary");
    auto back = wizard->findChild<QPushButton *>("back");
    auto cancel = wizard->findChild<QPushButton *>("cancel");
    auto quick = wizard->findChild<QPushButton *>("quickInstall");
    check(stack && next && back && cancel && quick && wizard->windowTitle().contains(QStringLiteral("安装向导")), "Language or navigation missing.");
    auto page = [&](int number, const char *file) {
        QApplication::processEvents();
        if (stack->currentIndex() != number)
        {
            throw std::runtime_error(QStringLiteral("Expected setup page %1 (%2), got page %3.")
                .arg(QString::fromLatin1(file)).arg(number).arg(stack->currentIndex()).toStdString());
        }
        if (number) checkPageFrame(*wizard, *stack->currentWidget(), *next);
        if (!captures.isEmpty())
            check(wizard->grab().save(QDir(captures).filePath(QString::fromLatin1(file) + ".png")), "Cannot save capture.");
    };
    page(0, "welcome");
    check(!quick->isVisible(), "Fresh installs should not offer previous settings.");
    const auto welcome = wizard->grab();
    const auto image = welcome.toImage();
    const qreal scale = welcome.devicePixelRatio();
    for (int x : {50, 150, 200, 230, 255, 270, 285}) {
        const qreal fraction = qBound(0.0, (x - 104.344) / (277.834 - 104.344), 1.0);
        const int red = qRound(24 + 231 * std::pow(fraction, 4.97729));
        check(qAbs(image.pixelColor(qRound(x * scale), qRound(10 * scale)).red() - red) <= 5,
              "Welcome background does not follow the reference shading.");
    }
    checkBorder(*wizard, *cancel);
    check(next->text().contains("(&N)") && next->shortcut() == QKeySequence("Alt+N") &&
          cancel->text().contains("(&X)") && cancel->shortcut() == QKeySequence("Alt+X") &&
          quick->text().contains("(&Q)") && quick->shortcut() == QKeySequence("Alt+Q"),
          "Welcome page buttons are missing access keys.");
    const QSize welcomeNextSize = next->size();
    const int welcomeCancelHeight = cancel->height();
    next->click();
    page(1, "components");
    checkBorder(*wizard, *back);
    check(next->size() == welcomeNextSize && cancel->height() == welcomeCancelHeight &&
          back->height() == welcomeCancelHeight,
          "Welcome page button size does not match subsequent pages.");
    auto menu = wizard->findChild<QCheckBox *>("startMenuShortcut");
    auto desktop = wizard->findChild<QCheckBox *>("desktopShortcut");
    auto web = wizard->findChild<QCheckBox *>("installWebUi");
    auto crop = wizard->findChild<QCheckBox *>("installSmartCrop");
    auto size = wizard->findChild<QLabel *>("componentSpace");
    auto shared = wizard->findChild<QRadioButton *>("allUsers");
    auto personal = wizard->findChild<QRadioButton *>("currentUser");
    check(menu && desktop && shared && personal, "Missing component or scope choices.");
    check(web && crop && size && web->isVisible() && crop->isVisible() && !web->isChecked() && !crop->isChecked(),
          "Optional installer components are missing or checked by default.");
    const auto baseSpace = size->text();
    web->setChecked(true);
    const auto webSpace = size->text();
    crop->setChecked(true);
    check(baseSpace != webSpace && webSpace != size->text(), "Required space did not track component selection.");
    page(1, "components-selected");
    check(stack->currentWidget()->findChild<QLabel *>("bodyHint")->text().contains(displayText(next->text())),
          "Component instructions use a different button caption.");
    check(menu->mapTo(wizard.get(), menu->rect().topRight()).x() <
          shared->mapTo(wizard.get(), shared->rect().topLeft()).x(), "Components and installation scope overlap.");
    shared->setChecked(true);
    menu->setChecked(false);
    desktop->setChecked(true);
    back->click();
    next->click();
    check(shared->isChecked() && !menu->isChecked() && desktop->isChecked() && web->isChecked() && crop->isChecked(),
          "Going back discarded component choices.");
    next->click();
    page(2, "license");
    auto accept = wizard->findChild<QCheckBox *>("acceptAgreement");
    auto license = wizard->findChild<QTextEdit *>("licenseText");
    check(accept && license && !next->isEnabled() && accept->height() >= accept->sizeHint().height(),
          "License acceptance is clipped or not enforced.");
    check(license->mapTo(wizard.get(), license->rect().bottomLeft()).y() <
          accept->mapTo(wizard.get(), accept->rect().topLeft()).y(), "License text overlaps the checkbox.");
    check(license->document()->firstBlock().blockFormat().alignment() == Qt::AlignHCenter &&
          license->toPlainText().simplified() == QString::fromUtf8(readBytes(setupFile("LICENSE"))).simplified(),
          "License formatting lost its centered title or changed the license text.");
    const auto licenseHint = stack->currentWidget()->findChild<QLabel *>("pageHint")->text();
    check(licenseHint.contains(displayText(next->text())) && licenseHint.contains(displayText(accept->text())) &&
          accept->shortcut() == QKeySequence("Alt+A"),
          "License instructions use different control captions.");
    accept->click();
    check(next->isEnabled(), "Accepting the license did not enable Next.");
    next->click();
    page(3, "location");
    auto edit = wizard->findChild<QLineEdit *>();
    check(edit && sameDirectory(edit->text(), defaultDirectory(true)), "Wrong all-users target.");
    const auto browse = wizard->findChild<QPushButton *>("browse");
    const auto locationHint = stack->currentWidget()->findChild<QLabel *>("bodyHint")->text();
    check(locationHint.contains(displayText(next->text())) && locationHint.contains(displayText(browse->text())),
          "Location instructions use different button captions.");
    edit->setText("relative/path");
    next->click();
    check(stack->currentIndex() == 3 && !next->isEnabled() &&
          wizard->findChild<QLabel *>("locationProblem")->isVisible(), "Invalid location was accepted.");
    enterInstallDirectory(*edit, *next, destination.path());
    back->click();
    next->click();
    check(next->isEnabled() && sameDirectory(edit->text(), destination.path()), "Going back discarded the entered path.");
    const auto available = availableInstallBytes(destination.filePath("new/deeper/folder"));
    check(available > 0 && wizard->findChild<QLabel *>("availableSpace")->text().contains(
          QLocale(QLocale::Chinese).formattedDataSize(available, 1, QLocale::DataSizeTraditionalFormat)),
          "Target volume space missing.");
    next->click();
    page(4, "ready");
    auto summaryComponents = wizard->findChild<QLabel *>("summaryComponents");
    auto summaryDirectory = wizard->findChild<QLabel *>("summaryDirectory");
    auto summaryMenu = wizard->findChild<QLabel *>("summaryMenu");
    auto summaryDesktop = wizard->findChild<QLabel *>("summaryDesktop");
    check(summaryComponents && summaryDirectory && summaryMenu && summaryDesktop &&
          summaryComponents->text().contains("Mosaicraft Desktop") &&
          summaryComponents->text().contains("Mosaicraft Web UI") &&
          summaryComponents->text().contains(QStringLiteral("智能裁剪")) &&
          sameDirectory(summaryDirectory->text(), destination.path()) && summaryDesktop->isVisible() &&
          sameDirectory(summaryDesktop->text(), shortcutLocation(true, true)) && !summaryMenu->isVisible(),
          "Incorrect install summary.");
    bool openedConfirmation = false;
    QTimer::singleShot(0, wizard.get(), [&] {
        if (auto box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            openedConfirmation = true;
            box->defaultButton()->click();
        }
    });
    cancel->click();
    check(openedConfirmation && wizard->isVisible(), "Cancel did not offer to continue setup.");
    for (int attempt = 0; attempt < 2; ++attempt) {
        next->click();
        check(stack->currentIndex() == 4 && next->isEnabled() &&
              !wizard->findChild<QLabel *>("permissionNote")->text().isEmpty(), "Cancelling UAC did not allow retry.");
        check(requested.size() == 5 && requested[0] == "--machine-install" && !QUuid(requested[1]).isNull() &&
              requested[2] == "install" && requested[3] == "14" &&
              QString::fromUtf8(QByteArray::fromBase64(requested[4].toLatin1(), QByteArray::Base64UrlEncoding)) == destination.path(),
              "Machine install lost the directory or shortcut choices.");
    }
    back->click(); back->click(); back->click();
    personal->click(); menu->setChecked(true); desktop->setChecked(false);
    next->click(); next->click();
    check(sameDirectory(edit->text(), defaultDirectory(false)), "Wrong current-user target.");
    enterInstallDirectory(*edit, *next, destination.path());
    next->click();
    page(4, "ready-user");
    check(summaryMenu->isVisible() && sameDirectory(summaryMenu->text(), shortcutLocation(false, false)) &&
          !summaryDesktop->isVisible(), "Stale shortcut choices.");
    MachineInstall machine(startLogWriter);
    QEventLoop wait;
    QByteArray log;
    DWORD exit = STILL_ACTIVE;
    QObject::connect(&machine, &MachineInstall::output, &wait, [&](const auto &chunk){ log += chunk; });
    QObject::connect(&machine, &MachineInstall::finished, &wait, [&](DWORD code){ exit = code; wait.quit(); });
    machine.start({destination.path(), true, true, false}, true, reinterpret_cast<HWND>(wizard->winId()));
    QTimer::singleShot(10000, &wait, &QEventLoop::quit);
    if (exit == STILL_ACTIVE) wait.exec();
    check(requested.value(2) == "update" && requested.value(3) == "1" && exit == 42 &&
          log == "Extracting test component\n", "The machine update lost its diagnostics or exit status.");
    wizard.reset();
    const InstalledCopy previous{{destination.path(), false, true, false, false, true}, "1.0", {}};
    auto english = makeSetupWizard({"en-GB", "zh-CN"}, {}, {previous}, cancelApproval);
    english->setAttribute(Qt::WA_DontShowOnScreen);
    english->show();
    check(english->windowTitle() == "Mosaicraft Desktop Setup", "English display language not selected.");
    auto enNext = english->findChild<QPushButton *>("primary");
    auto enCancel = english->findChild<QPushButton *>("cancel");
    auto enQuick = english->findChild<QPushButton *>("quickInstall");
    check(enNext && enCancel && enQuick && enNext->shortcut() == QKeySequence("Alt+N") &&
          enCancel->shortcut() == QKeySequence("Alt+X") && enQuick->shortcut() == QKeySequence("Alt+Q"),
          "English welcome page buttons are missing access keys.");
    check(enQuick->isVisible(), "Compatible installations should offer quick install.");
    enNext->click();
    const auto previousWeb = english->findChild<QCheckBox *>("installWebUi");
    const auto previousCrop = english->findChild<QCheckBox *>("installSmartCrop");
    check(previousWeb && previousCrop && !previousWeb->isChecked() && previousCrop->isChecked(),
          "Setup did not restore the previous component selection.");
    QTemporaryDir media;
    check(media.isValid(), "Could not create test installer metadata.");
    writeBytes(media.filePath("engine.exe"), "test");
    const auto mediaPackages = availablePackages(QCoreApplication::applicationDirPath());
    const InstallPlan selection{destination.path(), false, true, false, true, true};
    check(requiredInstallBytes(media.path(), mediaPackages, selection) == 3 * 16777216 + 4,
          "Required space did not include the selected packages and maintenance tool.");
    const auto fresh = installationCommands(selection, mediaPackages, false);
    const auto defaultCache = QStringList() << "--cache-path" << QCoreApplication::applicationDirPath();
    const auto explicitCache = QStringList() << "--cp" << "custom";
    check(withSetupCache(QStringList()) == defaultCache && withSetupCache(explicitCache) == explicitCache &&
          withSetupCache(QStringList("--cache-path=custom")).size() == 1,
          "Setup should isolate the IFW cache unless an explicit cache was supplied.");
    check(fresh.size() == 1 && fresh.first().contains(setup::desktopPackage) &&
          fresh.first().contains(setup::webPackage) && fresh.first().contains(setup::cropPackage),
          "The installer did not pass all selected components to IFW.");
    writeBytes(destination.filePath("components.xml"),
        "<Packages><Package><Name>org.mosaicraft.desktop</Name><Version>1.0</Version></Package>"
        "<Package><Name>org.mosaicraft.smartcrop</Name><Version>1.0</Version></Package></Packages>");
    InstallPlan upgrade = selection;
    upgrade.smartCrop = false;
    const auto commands = installationCommands(upgrade, mediaPackages, true);
    check(commands.size() == 3 && commands[0].contains("update") && commands[0].contains(setup::desktopPackage) &&
          commands[1].contains("install") && commands[1].contains(setup::webPackage) &&
          commands[2].contains("remove") && commands[2].contains(setup::cropPackage),
          "Upgrading did not reconcile installed and selected components.");
    check(canReplaceVersion("1.9.11", "1.10.0") && canReplaceVersion("1.10", "1.10.0") &&
          !canReplaceVersion("2.0", "1.9") && !canReplaceVersion("1.0?", "1.0"),
          "Incorrect overwrite version comparison.");

    QByteArray installed("<Packages>");
    for (const auto &id : selectedPackages(selection)) {
        const auto package = mediaPackages.value(id);
        installed += "<Package><Name>" + id.toUtf8() + "</Name><Version>" + package.version.toUtf8()
            + "</Version><ContentSha1>" + package.contentSha1.toUtf8() + "</ContentSha1>"
              "<LastUpdateDate>2026-01-01</LastUpdateDate><InstallDate>2025-12-30</InstallDate></Package>";
    }
    const auto manifest = destination.filePath("components.xml");
    writeBytes(manifest, installed + "</Packages>");
    check(installationMatches(selection, mediaPackages), "Equal-version test fixture is not installed.");
    const auto overwrite = installationCommands(upgrade, mediaPackages, true);
    check(overwrite.size() == 2 && overwrite[0].contains("update") && overwrite[0].contains(setup::desktopPackage) &&
          overwrite[0].contains(setup::webPackage) && !overwrite[0].contains(setup::cropPackage) &&
          overwrite[1].contains("remove") && overwrite[1].contains(setup::cropPackage),
          "Overwrite did not schedule the installed components again.");
    QString error;
    auto lock = preparePackageUpdate(upgrade, mediaPackages, error);
    check(bool(lock), "Could not prepare a same-version update.");
    check(!preparePackageUpdate(upgrade, mediaPackages, error), "Two updates can prepare the same installation.");
    const auto prepared = installedPackages(destination.path());
    check(prepared.value(setup::desktopPackage).version == mediaPackages.value(setup::desktopPackage).version &&
          prepared.value(setup::desktopPackage).contentSha1.isEmpty() && prepared.value(setup::webPackage).contentSha1.isEmpty() &&
          prepared.value(setup::cropPackage).contentSha1 == mediaPackages.value(setup::cropPackage).contentSha1 &&
          !installationMatches(selection, mediaPackages), "Overwrite lost component records or accepted an update that did not run.");
    lock.reset();
    auto olderMedia = mediaPackages;
    olderMedia[setup::desktopPackage].version = "1.0";
    check(!preparePackageUpdate(selection, olderMedia, error), "An older installer can replace a newer version.");
}

void exerciseCompletion(const QString &captures)
{
    QTemporaryDir destination;
    check(destination.isValid(), "Cannot create a temporary install directory.");
    auto wizard = makeSetupWizard({"zh-CN"}, {}, {}, startLogWriter);
    wizard->setAttribute(Qt::WA_DontShowOnScreen);
    wizard->show();
    auto stack = wizard->findChild<QStackedWidget *>();
    auto next = wizard->findChild<QPushButton *>("primary");
    next->click();
    wizard->findChild<QRadioButton *>("allUsers")->click();
    wizard->findChild<QCheckBox *>("installWebUi")->click();
    wizard->findChild<QCheckBox *>("installSmartCrop")->click();
    next->click();
    wizard->findChild<QCheckBox *>("acceptAgreement")->click();
    next->click();
    enterInstallDirectory(*wizard->findChild<QLineEdit *>("installDirectory"), *next, destination.path());
    next->click();
    next->click();
    auto details = wizard->findChild<QPlainTextEdit *>("installDetails");
    auto toggle = wizard->findChild<QPushButton *>("detailsToggle");
    check(stack->currentIndex() == 5 && !next->isEnabled() && !details->isVisible() && !wizard->close(),
          "The wizard can close while the installer is active.");
    auto capture = [&](const QString &name) {
        QApplication::processEvents();
        checkPageFrame(*wizard, *stack->currentWidget(), *next);
        if (!captures.isEmpty()) check(wizard->grab().save(QDir(captures).filePath(name + ".png")), "Cannot save capture.");
    };
    capture("installing");
    toggle->click();
    check(details->isVisible(), "Show details did not display the live log.");
    QElapsedTimer timer;
    timer.start();
    while (details->toPlainText().isEmpty() && timer.elapsed() < 5000) {
        QApplication::processEvents();
        QThread::msleep(10);
    }
    check(details->toPlainText().contains("Extracting test component") &&
          wizard->findChild<QProgressBar *>("installProgress")->value() >= 1, "Installation output did not reach the progress page.");
    if (stack->currentIndex() == 5) capture("installing-details");
    while (stack->currentIndex() == 5 && timer.elapsed() < 5000) {
        QApplication::processEvents();
        QThread::msleep(10);
    }
    check(stack->currentIndex() == 6 && wizard->findChild<QPushButton *>("viewInstallLog")->isVisible(),
          "Finished page or install log is missing.");
    const auto installed = installedPackages(destination.path());
    check(installed.contains(setup::webPackage) && installed.contains(setup::cropPackage),
          "Optional components were lost in the elevated installation.");
    check(stack->currentWidget()->findChild<QLabel *>("bodyHint")->text().contains(displayText(next->text())),
          "Finish instructions use a different button caption.");
    capture("finished");
}
}

int main(int argc, char **argv)
{
    if (argc >= 3 && QByteArray(argv[1]) == "--test-log-writer") {
        QCoreApplication app(argc, argv);
        return writeTestLog(app.arguments().at(2), app.arguments().value(3), app.arguments().value(4).toInt());
    }
    QApplication app(argc, argv);
    try {
        exercise(app.arguments().value(1));
        exerciseCompletion(app.arguments().value(1));
    }
    catch (const std::exception &e) { std::fprintf(stderr, "%s\n", e.what()); return 1; }
    return 0;
}
