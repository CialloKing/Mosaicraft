#pragma once

#include "SetupWizard.h"

#include <QCoreApplication>
#include <QProcess>
#include <QStringDecoder>
#include <QTimer>

#include <optional>

class QCheckBox;
class QFormLayout;
class QFrame;
class QHBoxLayout;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QRadioButton;
class QStackedWidget;
class QVBoxLayout;

namespace setup {
enum Step { Welcome, Components, License, Location, Ready, Installing, Finished };
enum Phase { Preparing, Unpacking, Configuring, Finalizing };

QString quotedCaption(QString caption);
QByteArray readFile(const QString &name);

class Wizard final : public QDialog {
public:
    Wizard(bool chinese, const QStringList &options, MachineInstall::Launch elevate,
           const QList<InstalledCopy> &copies);
protected:
    void reject() override;
private:
    const bool zh;
    const QStringList engineOptions;
    const QString version = QString::fromUtf8(readFile(setupFile("version.txt"))).trimmed();
    const QString product = "Mosaicraft Desktop";
    const QString fullName = product + " " + version;
    const QByteArray licenseBytes = readFile(setupFile("LICENSE"));
    const SetupPackages packages = availablePackages(QCoreApplication::applicationDirPath());
    const QString packageVersion = packages.value(setup::desktopPackage).version;
    std::optional<InstalledCopy> previous;
    InstallPlan plan;
    bool fast = false;
    Step step = Welcome;
    QWidget *brand;
    QFrame *footer, *footerDivider;
    QVBoxLayout *right;
    QHBoxLayout *nav;
    QStackedWidget *pages;
    QPushButton *back, *next, *cancel, *quick, *viewInstallLog;
    QCheckBox *menu, *desktop, *webUi, *smartCrop, *agree, *run;
    QRadioButton *personal, *shared;
    QLineEdit *directory;
    QLabel *componentSpace, *locationSpace, *availableSpace, *locationProblem, *task, *result, *finishNote, *permissionNote;
    QLabel *readyHint, *summaryComponents;
    QLabel *summaryScope, *summaryDirectory, *summaryMenu, *summaryDesktop;
    QFormLayout *summary;
    QProgressBar *progress;
    QPlainTextEdit *details;
    QPushButton *detailsToggle;
    QTimer locationRefresh;
    QProcess engine;
    QString engineProgram;
    QList<QStringList> pendingCommands;
    std::unique_ptr<QLockFile> updateLock;
    MachineInstall machine;
    QByteArray log;
    QByteArray progressTail;
    QStringDecoder logDecoder{QStringConverter::System};
    Phase phase = Preparing;

    QString t(const char *chinese, const char *english) const { return QString::fromUtf8(zh ? chinese : english); }
    QString nextCaption(Step s) const;
    QString nextInstruction(Step s) const;
    QString sizeText(qint64 bytes) const;
    qint64 installBytes(const InstallPlan &selection) const;
    QString requiredSpace(const InstallPlan &selection) const;
    QLabel *label(const QString &text);
    QLabel *bodyHint(QVBoxLayout *body, const QString &text);
    static void setNote(QLabel *label, const QString &text);
    static QFrame *fieldPanel();
    QVBoxLayout *makePage(const QString &title, const QString &hint);
    void addWelcome();
    void addComponents();
    void addLicense();
    void addLocation();
    void addReady();
    void addInstalling();
    void addFinished();
    void showStep(Step s);
    bool canQuickInstall() const;
    void updateComponentSpace();
    void saveComponents();
    QString enteredDirectory() const;
    void goBack();
    void forward();
    QString destinationIssue(const QString &path, bool valid, qint64 available, bool verifyExisting) const;
    bool updateLocation(bool verifyExisting = false);
    void start();
    void runNextCommand();
    void readProgress(const QByteArray &chunk);
    void complete(bool success);
};
} // namespace setup
