#include "SetupWizardDialog.h"
#include "SetupAppearance.h"

#include <QApplication>
#include <QCheckBox>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollBar>
#include <QStackedWidget>
#include <QString>
#include <QStringList>
#include <QTextEdit>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>

namespace setup {
QString Wizard::nextCaption(Step s) const {
    if (s == Ready) {
        return QFileInfo::exists(plan.directory + "/components.xml") ? t("覆盖安装(&I)", "Re&install")
                                                                   : t("安装(&I)", "&Install");
    }
    if (s == Finished) return t("完成(&F)", "&Finish");
    return t("下一步(&N)", "&Next");
}

QString Wizard::nextInstruction(Step s) const {
    return t("单击%1继续。", "Click %1 to continue.").arg(quotedCaption(nextCaption(s)));
}

QString Wizard::sizeText(qint64 bytes) const {
    return bytes < 0 ? t("无法读取", "Unavailable")
                     : QLocale(zh ? QLocale::Chinese : QLocale::English).formattedDataSize(
                           bytes, 1, QLocale::DataSizeTraditionalFormat);
}

qint64 Wizard::installBytes(const InstallPlan &selection) const {
    return requiredInstallBytes(QCoreApplication::applicationDirPath(), packages, selection);
}

QString Wizard::requiredSpace(const InstallPlan &selection) const {
    const auto requiredBytes = installBytes(selection);
    return requiredBytes < 0 ? t("无法读取所需空间", "Required space unavailable")
                             : t("所需空间约 %1", "Approximate space required  %1").arg(sizeText(requiredBytes));
}

QLabel *Wizard::label(const QString &text) {
    auto item = new QLabel(text);
    item->setTextFormat(Qt::PlainText);
    item->setWordWrap(true);
    return item;
}

QLabel *Wizard::bodyHint(QVBoxLayout *body, const QString &text) {
    auto hint = label(text);
    hint->setObjectName("bodyHint");
    body->addWidget(hint);
    return hint;
}

void Wizard::setNote(QLabel *label, const QString &text) {
    label->setText(text);
    label->setVisible(!text.isEmpty());
}

QFrame *Wizard::fieldPanel() {
    auto frame = new QFrame;
    frame->setObjectName("fieldPanel");
    return frame;
}

QVBoxLayout *Wizard::makePage(const QString &title, const QString &hint) {
    auto page = new QWidget;
    auto layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(makeSetupHeader(windowIcon(), title, hint));
    layout->addWidget(makeSetupDivider());
    auto body = new QFrame;
    body->setObjectName("pageContent");
    layout->addWidget(body, 1);
    auto content = new QVBoxLayout(body);
    content->setContentsMargins(24, 16, 24, 16);
    content->setSpacing(10);
    pages->addWidget(page);
    return content;
}

void Wizard::addWelcome() {
    QStringList info{t("建议在继续安装前关闭正在运行的Mosaicraft实例。", "Close any running Mosaicraft windows before continuing."),
                     t("单击“下一步”继续，或单击“退出安装”以取消。", "Click Next to continue, or Exit setup to cancel.")};
    if (canQuickInstall()) info << t("单击“快速安装”使用上次的安装设置。", "Click Quick install to use your previous installation settings.");
    pages->addWidget(makeWelcomeText(product, "v" + version, t("安装向导", "Setup wizard"), info));
}

void Wizard::addComponents() {
    auto box = makePage(t("选择组件", "Select components"),
                        t("选择你想安装的 %1 功能组件。", "Choose the %1 features you want to install.").arg(product));
    bodyHint(box, t("请勾选你想安装的组件，并取消勾选你不想安装的组件。", "Select the components you want and clear the others.")
                  + (zh ? "" : " ") + nextInstruction(Components));
    auto columns = new QHBoxLayout;
    columns->setSpacing(20);
    auto features = new QVBoxLayout;
    auto scope = new QVBoxLayout;
    for (auto group : {features, scope}) {
        group->setSpacing(7);
        columns->addLayout(group, 1);
    }
    auto featuresTitle = label(t("安装组件", "Components"));
    auto scopeTitle = label(t("安装范围", "Install for"));
    featuresTitle->setObjectName("groupTitle");
    scopeTitle->setObjectName("groupTitle");
    features->addWidget(featuresTitle);
    scope->addWidget(scopeTitle);
    auto app = new QCheckBox(t("Mosaicraft Desktop（必选）", "Mosaicraft Desktop (required)"));
    app->setChecked(true);
    app->setEnabled(false);
    menu = new QCheckBox(t("创建开始菜单快捷方式", "Create a Start menu shortcut"));
    desktop = new QCheckBox(t("创建桌面快捷方式", "Create a desktop shortcut"));
    webUi = new QCheckBox(t("安装 Web UI", "Install Web UI"));
    smartCrop = new QCheckBox(t("安装智能裁剪组件", "Install Smart Crop"));
    menu->setObjectName("startMenuShortcut");
    desktop->setObjectName("desktopShortcut");
    webUi->setObjectName("installWebUi");
    smartCrop->setObjectName("installSmartCrop");
    webUi->setToolTip(t("含本地 Web UI 服务器与浏览器界面。", "Includes the local server and browser interface."));
    smartCrop->setToolTip(t("含真人和动漫智能裁剪的离线模型。", "Includes offline models for real and anime smart cropping."));
    auto featurePanel = fieldPanel();
    auto featureRows = new QVBoxLayout(featurePanel);
    featureRows->setContentsMargins(12, 8, 12, 8);
    featureRows->setSpacing(1);
    for (auto choice : {app, webUi, smartCrop, menu, desktop}) featureRows->addWidget(choice);
    webUi->setVisible(packages.contains(setup::webPackage));
    smartCrop->setVisible(packages.contains(setup::cropPackage));
    featureRows->addStretch();
    features->addWidget(featurePanel, 1);
    personal = new QRadioButton(t("仅为当前用户安装", "Current user only"));
    shared = new QRadioButton(t("为所有用户安装", "All users"));
    personal->setObjectName("currentUser");
    shared->setObjectName("allUsers");
    auto scopePanel = fieldPanel();
    auto scopeRows = new QVBoxLayout(scopePanel);
    scopeRows->setContentsMargins(12, 8, 12, 8);
    scopeRows->setSpacing(1);
    scopeRows->addWidget(personal);
    scopeRows->addWidget(shared);
    auto adminHint = label(t("为所有用户安装需要管理员权限。", "Installing for all users requires administrator approval."));
    adminHint->setObjectName("spaceInfo");
    scopeRows->addWidget(adminHint);
    scopeRows->addStretch();
    scope->addWidget(scopePanel, 1);
    box->addSpacing(3);
    box->addLayout(columns);
    box->addStretch();
    componentSpace = label({});
    componentSpace->setObjectName("componentSpace");
    box->addWidget(componentSpace);
    for (auto option : {webUi, smartCrop}) {
        connect(option, &QCheckBox::toggled, this, [this]{ updateComponentSpace(); });
    }
}

void Wizard::addLicense() {
    agree = new QCheckBox(t("我接受此协议(&A)", "I &accept the agreement"));
    agree->setObjectName("acceptAgreement");
    auto box = makePage(t("许可协议", "License agreement"),
                        t("请阅读以下许可协议。\n若同意协议条款，请选择%1，然后单击%2。",
                          "Read the license agreement.\nIf you agree, select %1, then click %2.")
                        .arg(quotedCaption(agree->text()), quotedCaption(nextCaption(License))));
    auto text = makeLicenseView(QString::fromUtf8(licenseBytes));
    text->setAccessibleName(t("许可协议正文", "License agreement text"));
    box->addWidget(text, 1);
    box->addWidget(agree);
    connect(agree, &QCheckBox::toggled, this, [this](bool on){ if (step == License) next->setEnabled(on && !licenseBytes.isEmpty()); });
}

void Wizard::addLocation() {
    auto box = makePage(t("选择安装位置", "Choose installation location"),
                        t("选择 %1 的安装文件夹。", "Choose the installation folder for %1.").arg(fullName));
    auto browse = makeSetupButton(t("浏览(&R)…", "B&rowse…"));
    browse->setObjectName("browse");
    bodyHint(box, t("%1 将安装到下方所示的文件夹。若要更改位置，请单击%2。",
                    "%1 will be installed in the folder below. To change the location, click %2.")
                  .arg(fullName, quotedCaption(browse->text())) + '\n' + nextInstruction(Location));
    auto row = new QHBoxLayout;
    directory = new QLineEdit;
    directory->setObjectName("installDirectory");
    directory->setAccessibleName(t("安装文件夹", "Installation folder"));
    row->addWidget(directory, 1);
    row->addWidget(browse);
    box->addLayout(row);
    locationProblem = label({});
    locationProblem->setObjectName("locationProblem");
    box->addWidget(locationProblem);
    box->addStretch();
    locationSpace = label({});
    locationSpace->setObjectName("spaceInfo");
    box->addWidget(locationSpace);
    availableSpace = label({});
    availableSpace->setObjectName("availableSpace");
    box->addWidget(availableSpace);
    locationRefresh.setSingleShot(true);
    locationRefresh.setInterval(180);
    connect(&locationRefresh, &QTimer::timeout, this, [this]{ if (step == Location) updateLocation(); });
    connect(directory, &QLineEdit::textChanged, this, [this]{ if (step == Location) locationRefresh.start(); });
    connect(qApp, &QApplication::applicationStateChanged, this, [this](Qt::ApplicationState state){
        if (state == Qt::ApplicationActive && step == Location) updateLocation();
    });
    connect(browse, &QPushButton::clicked, this, [this]{
        const QString chosen = QFileDialog::getExistingDirectory(this, t("选择安装位置", "Choose installation location"), directory->text());
        if (!chosen.isEmpty()) {
            directory->setText(QDir::toNativeSeparators(chosen));
            updateLocation();
        }
    });
}

void Wizard::addReady() {
    auto body = makePage(t("准备安装", "Ready to install"),
                        t("安装向导已准备好安装 %1。", "Setup is ready to install %1.").arg(fullName));
    readyHint = bodyHint(body, {});
    auto panel = fieldPanel();
    summary = new QFormLayout(panel);
    summary->setObjectName("installSummary");
    summary->setContentsMargins(13, 12, 13, 12);
    summary->setHorizontalSpacing(20);
    summary->setVerticalSpacing(9);
    summary->setLabelAlignment(Qt::AlignLeft | Qt::AlignTop);
    summary->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    auto field = [this](const QString &title, const QString &value, const char *name) {
        auto item = label(value);
        item->setObjectName(QString::fromLatin1(name));
        item->setTextInteractionFlags(Qt::TextSelectableByMouse);
        summary->addRow(label(title), item);
        return item;
    };
    summaryComponents = field(t("安装组件", "Components"), {}, "summaryComponents");
    summaryScope = field(t("安装范围", "Install for"), {}, "summaryScope");
    summaryDirectory = field(t("安装位置", "Location"), {}, "summaryDirectory");
    summaryMenu = field(t("开始菜单快捷方式", "Start menu shortcut"), {}, "summaryMenu");
    summaryDesktop = field(t("桌面快捷方式", "Desktop shortcut"), {}, "summaryDesktop");
    body->addWidget(panel);
    permissionNote = label({});
    permissionNote->setObjectName("permissionNote");
    body->addWidget(permissionNote);
    body->addStretch();
}

void Wizard::addInstalling() {
    auto body = makePage(t("正在安装", "Installing"),
                        t("请稍候，安装向导正在安装 %1。", "Please wait while setup installs %1.").arg(fullName));
    task = label({});
    task->setObjectName("installTask");
    body->addWidget(task);
    progress = new QProgressBar;
    progress->setObjectName("installProgress");
    progress->setFixedHeight(16);
    progress->setTextVisible(false);
    body->addWidget(progress);
    detailsToggle = makeSetupButton(t("显示详细信息(&D)", "Show &details"));
    detailsToggle->setObjectName("detailsToggle");
    detailsToggle->setCheckable(true);
    body->addWidget(detailsToggle, 0, Qt::AlignLeft);
    details = new QPlainTextEdit;
    details->setObjectName("installDetails");
    details->setAccessibleName(t("安装详细信息", "Installation details"));
    details->setReadOnly(true);
    details->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    details->setMaximumBlockCount(1000);
    body->addWidget(details, 1);
    body->addStretch();
    connect(detailsToggle, &QPushButton::toggled, this, [this, body](bool checked){
        detailsToggle->setText(checked ? t("隐藏详细信息(&D)", "Hide &details") : t("显示详细信息(&D)", "Show &details"));
        details->setVisible(checked);
        body->setStretch(body->count() - 1, checked ? 0 : 1);
    });
    details->hide();
}

void Wizard::addFinished() {
    auto body = makePage(t("安装完成", "Installation complete"),
                        t("%1 已成功安装。", "%1 was installed successfully.").arg(fullName));
    result = label({});
    result->setObjectName("installResult");
    body->addWidget(result);
    run = new QCheckBox(t("启动 Mosaicraft Desktop", "Launch Mosaicraft Desktop"));
    run->setChecked(true);
    body->addWidget(run);
    bodyHint(body, t("单击%1退出安装向导。", "Click %1 to exit setup.").arg(quotedCaption(nextCaption(Finished))));
    finishNote = label({});
    body->addWidget(finishNote);
    body->addStretch();
    viewInstallLog = makeSetupButton(t("查看安装日志(&L)", "View installation &log"));
    viewInstallLog->setObjectName("viewInstallLog");
    body->addWidget(viewInstallLog, 0, Qt::AlignLeft);
    connect(viewInstallLog, &QPushButton::clicked, this, [this]{
        if (!QDesktopServices::openUrl(QUrl::fromLocalFile(plan.directory + "/InstallationLog.txt")))
            setNote(finishNote, t("无法打开安装日志。", "Could not open the installation log."));
    });
}
} // namespace setup
