#include "SetupWizardDialog.h"
#include "SetupAppearance.h"

#include <QByteArray>
#include <QCheckBox>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollBar>
#include <QStackedWidget>
#include <QString>
#include <QStringList>
#include <QStringLiteral>
#include <QTextCursor>
#include <QUrl>
#include <QVBoxLayout>
#include <QtLogging>

#include <algorithm>

namespace setup {
void Wizard::showStep(Step s) {
    step = s;
    const bool home = s == Welcome;
    brand->setVisible(home);
    right->setContentsMargins(home ? 16 : 0, 0, home ? 15 : 0, home ? 11 : 0);
    right->setSpacing(0);
    footer->setStyleSheet(home ? QStringLiteral("QFrame#pageFooter{background:white}") : QString());
    footerDivider->setVisible(!home);
    nav->setContentsMargins(home ? 0 : 20, home ? 0 : 10, home ? 0 : 20, home ? 0 : 11);
    pages->setCurrentIndex(s);
    pages->updateGeometry();
    quick->setVisible(s == Welcome && canQuickInstall());
    const bool installing = s == Installing;
    back->setVisible(!home && s != Finished);
    back->setEnabled(!installing);
    next->setEnabled(!installing && (s != License || (agree->isChecked() && !licenseBytes.isEmpty())));
    next->setText(nextCaption(s));
    cancel->setText(home ? t("退出安装(&X)", "E&xit setup") : t("取消(&C)", "&Cancel"));
    setNote(permissionNote, {});
    cancel->setEnabled(!installing);
    cancel->setVisible(s != Finished);
    if (s == Components) {
        menu->setChecked(plan.startMenu); desktop->setChecked(plan.desktop);
        webUi->setChecked(plan.webUi);
        smartCrop->setChecked(plan.smartCrop);
        (plan.allUsers ? shared : personal)->setChecked(true);
        updateComponentSpace();
    } else if (s == Location) {
        directory->setText(QDir::toNativeSeparators(plan.directory));
        updateLocation();
    } else if (s == Ready) {
        readyHint->setText(t("请核对以下设置。单击%1开始，或单击%2更改设置。",
                             "Review the settings below. Click %1 to begin or %2 to make changes.")
                             .arg(quotedCaption(next->text()), quotedCaption(back->text())));
        QStringList components{fullName};
        if (plan.webUi) components << "Mosaicraft Web UI";
        if (plan.smartCrop) components << t("智能裁剪", "Smart Crop");
        summaryComponents->setText(components.join('\n'));
        summaryScope->setText(plan.allUsers ? t("所有用户", "All users") : t("当前用户", "Current user"));
        summaryDirectory->setText(QDir::toNativeSeparators(plan.directory));
        summaryMenu->setText(QDir::toNativeSeparators(shortcutLocation(plan.allUsers, false)));
        summaryDesktop->setText(QDir::toNativeSeparators(shortcutLocation(plan.allUsers, true)));
        summary->setRowVisible(summaryMenu, plan.startMenu);
        summary->setRowVisible(summaryDesktop, plan.desktop);
    } else if (s == Finished) {
        setNote(finishNote, {});
        run->setVisible(QFileInfo::exists(installedAppPath(plan.directory)));
        viewInstallLog->setVisible(QFileInfo::exists(plan.directory + "/InstallationLog.txt"));
    }
}

bool Wizard::canQuickInstall() const {
    return previous && componentsAvailable(packages, previous->plan);
}

void Wizard::updateComponentSpace() {
    InstallPlan selection = plan;
    selection.webUi = webUi->isChecked();
    selection.smartCrop = smartCrop->isChecked();
    componentSpace->setText(requiredSpace(selection));
}

void Wizard::saveComponents() {
    if (plan.allUsers != shared->isChecked()) plan.directory = defaultDirectory(shared->isChecked());
    plan.allUsers = shared->isChecked();
    plan.startMenu = menu->isChecked();
    plan.desktop = desktop->isChecked();
    plan.webUi = webUi->isChecked();
    plan.smartCrop = smartCrop->isChecked();
}

QString Wizard::enteredDirectory() const {
    return QDir::cleanPath(QDir::fromNativeSeparators(directory->text().trimmed()));
}

void Wizard::goBack() {
    if (step == Components) saveComponents();
    if (step == Location) plan.directory = enteredDirectory();
    if (fast && step == License) {
        fast = false;
        showStep(Welcome);
    } else if (fast && step == Ready) {
        showStep(License);
    } else {
        showStep(static_cast<Step>(step - 1));
    }
}

void Wizard::forward() {
    if (step == Finished) {
        const QString app = installedAppPath(plan.directory);
        if (run->isVisible() && run->isChecked() && !QProcess::startDetached(app, {}, QFileInfo(app).absolutePath())) {
            run->setChecked(false);
            setNote(finishNote, t("无法启动 Mosaicraft Desktop。您可以从安装文件夹手动打开。",
                "Could not launch Mosaicraft Desktop. You can open it from the installation folder."));
            return;
        }
        accept(); return;
    }
    if (step == Ready) { start(); return; }
    if (step == License && fast) { showStep(Ready); return; }
    if (step == Components) {
        saveComponents();
    } else if (step == Location) {
        plan.directory = enteredDirectory();
        if (!updateLocation(true)) return;
    }
    showStep(static_cast<Step>(step + 1));
}

QString Wizard::destinationIssue(const QString &path, bool valid, qint64 available, bool verifyExisting) const {
    if (!valid) return t("请输入完整的安装文件夹路径。", "Enter a valid, full path to the installation folder.");
    if (QFileInfo::exists(path + "/components.xml") || QFileInfo::exists(path + "/MosaicraftMaintenance.exe")) {
        if (verifyExisting) {
            auto destination = plan;
            destination.directory = path;
            if (!canOverinstall(destination, packages))
                return t("无法覆盖此位置的现有安装。请使用原安装范围及同版或更新版的安装包，或另选文件夹。",
                    "Setup cannot replace the installation in this folder. Match the original scope and use the same or a newer version, or choose another folder.");
        }
    } else if (available >= 0) {
        const auto requiredBytes = installBytes(plan);
        if (requiredBytes > available)
            return t("目标磁盘空间不足。需要约 %1，可用 %2。请另选安装位置或释放空间。",
                     "There is not enough disk space. About %1 is required and %2 is available. Choose another location or free some space.")
                     .arg(sizeText(requiredBytes), sizeText(available));
    }
    return {};
}

bool Wizard::updateLocation(bool verifyExisting) {
    locationRefresh.stop();
    const QString path = enteredDirectory();
    const bool valid = validInstallDirectory(path, plan.allUsers);
    const qint64 available = valid ? availableInstallBytes(path) : -1;
    locationSpace->setText(requiredSpace(plan));
    availableSpace->setText(t("可用空间 %1", "Available space  %1").arg(sizeText(available)));
    const QString issue = destinationIssue(path, valid, available, verifyExisting);
    setNote(locationProblem, issue);
    next->setEnabled(issue.isEmpty());
    return issue.isEmpty();
}

void Wizard::start() {
    const bool valid = validInstallDirectory(plan.directory, plan.allUsers);
    const auto available = valid ? availableInstallBytes(plan.directory) : -1;
    const QString issue = destinationIssue(plan.directory, valid, available, true);
    if (!issue.isEmpty()) {
        fast = false;
        showStep(Location);
        setNote(locationProblem, issue);
        next->setEnabled(false);
        return;
    }
    const bool upgrade = installedPackages(plan.directory).contains(setup::desktopPackage);
    if (upgrade && installedAppIsRunning(plan.directory)) {
        fast = false;
        showStep(Ready);
        setNote(permissionNote, t("请关闭此目录下正在运行的 Mosaicraft Desktop、CLI 或 Web UI，然后单击%1重试。",
            "Close any running Desktop, CLI, or Web UI process from this folder, then click %1 to retry.")
            .arg(quotedCaption(nextCaption(Ready))));
        return;
    }
    showStep(Installing);
    task->setText(upgrade ? t("正在覆盖安装所选组件…", "Reinstalling selected components…")
                          : t("正在安装所选组件…", "Installing selected components…"));
    progress->setRange(0, 0);
    phase = Preparing;
    progressTail.clear();
    logDecoder.resetState();
    log.clear();
    details->clear();
    if (plan.allUsers) {
        machine.start(plan, upgrade, reinterpret_cast<HWND>(winId()));
    } else {
        if (upgrade) {
            QString error;
            updateLock = preparePackageUpdate(plan, packages, error);
            if (!updateLock) {
                readProgress(error.toUtf8());
                complete(false);
                return;
            }
        }
        engineProgram = upgrade ? plan.directory + "/MosaicraftMaintenance.exe" : setupFile("engine.exe");
        pendingCommands = installationCommands(plan, packages, upgrade);
        runNextCommand();
    }
}

void Wizard::runNextCommand() {
    if (pendingCommands.isEmpty()) complete(installationMatches(plan, packages));
    else engine.start(engineProgram, engineOptions + pendingCommands.takeFirst());
}

void Wizard::readProgress(const QByteArray &chunk) {
    if (chunk.isEmpty()) return;
    log += chunk;
    if (log.size() > 65536) log = log.right(65536);
    auto scroll = details->verticalScrollBar();
    const bool atEnd = scroll->value() == scroll->maximum();
    const int scrollPosition = scroll->value();
    QTextCursor cursor(details->document());
    cursor.movePosition(QTextCursor::End);
    cursor.insertText(logDecoder.decode(chunk));
    scroll->setValue(atEnd ? scroll->maximum() : scrollPosition);

    const QByteArray message = progressTail + chunk;
    progressTail = message.right(40);
    // IFW reports installation phases in its log, without a byte-level progress value.
    if (phase < Finalizing && message.contains("Writing maintenance tool")) {
        phase = Finalizing;
        task->setText(t("正在写入维护工具…", "Writing the maintenance tool…"));
    } else if (phase < Configuring && message.contains("Installing component ")) {
        phase = Configuring;
        task->setText(t("正在应用安装设置…", "Applying installation settings…"));
    } else if (phase < Unpacking && (message.contains("Extracting ") || message.contains("Unpacking components"))) {
        phase = Unpacking;
        task->setText(t("正在解包程序文件…", "Extracting application files…"));
    }
    if (phase != Preparing) {
        progress->setRange(0, Finalizing + 1);
        progress->setValue(phase);
    }
}

void Wizard::complete(bool success) {
    if (step != Installing) return;
    updateLock.reset();
    if (!success) {
        QMessageBox failure(QMessageBox::Critical, windowTitle(), t("安装未完成。请查看详细信息后重试。", "Setup did not finish. Check the details before retrying."), QMessageBox::Ok, this);
        failure.setDetailedText(QString::fromLocal8Bit(log));
        failure.exec();
        fast = false; showStep(Ready); return;
    }
    progress->setRange(0, Finalizing + 1);
    progress->setValue(progress->maximum());
    result->setText(t("安装位置 %1", "Installation folder  %1").arg(QDir::toNativeSeparators(plan.directory)));
    showStep(Finished);
}
} // namespace setup
