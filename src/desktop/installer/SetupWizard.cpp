#include "SetupPlan.h"
#include "SetupAppearance.h"
#include "SetupWizard.h"

#include <QApplication>
#include <QCheckBox>
#include <QDesktopServices>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFormLayout>
#include <QFrame>
#include <QtLogging>
#include <QLabel>
#include <QIcon>
#include <QLineEdit>
#include <QLocale>
#include <QMessageBox>
#include <QPainter>
#include <QPlainTextEdit>
#include <QProcess>
#include <QProgressBar>
#include <QProxyStyle>
#include <QStyleOption>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollBar>
#include <QStackedWidget>
#include <QStringDecoder>
#include <QTextEdit>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>
#include <optional>

namespace {
enum Step { Welcome, Components, License, Location, Ready, Installing, Finished };
enum Phase { Preparing, Unpacking, Configuring, Finalizing };

QString quotedCaption(QString caption)
{
    caption.remove(u'&');
    return QStringLiteral("“%1”").arg(caption);
}

QByteArray readFile(const QString &name)
{
    QFile file(name);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

class SetupStyle : public QProxyStyle {
public:
    SetupStyle() : QProxyStyle("Fusion") {}
    void drawPrimitive(PrimitiveElement element, const QStyleOption *opt, QPainter *p, const QWidget *widget) const override {
        if (element != PE_IndicatorCheckBox && element != PE_IndicatorRadioButton) {
            QProxyStyle::drawPrimitive(element, opt, p, widget);
            return;
        }
        p->save();
        p->setRenderHint(QPainter::Antialiasing);
        const QColor accent = opt->state.testFlag(State_Enabled) ? QColor("#087f79") : QColor("#758989");
        const bool checked = opt->state.testFlag(State_On);
        const QRectF rect = QRectF(opt->rect).adjusted(1, 1, -1, -1);
        p->setPen(QPen(checked ? accent : QColor("#637c7d"), 1.4));
        p->setBrush(checked && element == PE_IndicatorCheckBox ? accent : QColor(Qt::white));
        if (element == PE_IndicatorRadioButton) {
            p->drawEllipse(rect);
            if (checked) { p->setBrush(accent); p->drawEllipse(rect.adjusted(3, 3, -3, -3)); }
        } else {
            p->drawRoundedRect(rect, 2.5, 2.5);
            if (checked) {
                p->translate(rect.topLeft());
                p->scale(rect.width() / 16, rect.height() / 16);
                p->setPen(QPen(Qt::white, 2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
                p->drawPolyline(QPolygonF{{3,8}, {6.5,11.5}, {13,4.5}});
            }
        }
        p->restore();
    }
};

class WizardPages : public QStackedWidget {
public:
    // The two-column component page must not take width away from the welcome illustration.
    QSize minimumSizeHint() const override {
        return currentWidget() ? currentWidget()->minimumSizeHint() : QSize();
    }
    QSize sizeHint() const override {
        return currentWidget() ? currentWidget()->sizeHint() : QSize();
    }
};

class Wizard final : public QDialog {
public:
    Wizard(bool chinese, const QStringList &options, MachineInstall::Launch elevate)
        : zh(chinese), engineOptions(options), machine(elevate)
    {
        setWindowTitle(t("Mosaicraft Desktop 安装向导", "Mosaicraft Desktop Setup"));
        setWindowIcon(QIcon(setupFile("icon.png")));
        resize(640, 456);
        setMinimumSize(640, 435);
        setStyleSheet(QStringLiteral(
            "QDialog,QStackedWidget{background:white;color:#17383c}"
            "QLabel,QCheckBox,QRadioButton{color:#233f42;background:transparent}"
            "QFrame#pageHeader{background:white}"
            "QLabel#headerIcon{background:qlineargradient(x1:0,y1:0,x2:1,y2:0,"
            "stop:0 #d0eeeb,stop:0.60 #e8f7f5,stop:1 white)}"
            "QLabel#heading{font-size:20px;font-weight:bold;color:#17383c}"
            "QLabel#pageHint{color:#3b5d60}"
            "QFrame#pageContent,QFrame#pageFooter{background:#f0f4f4}"
            "QFrame#setupDivider{background:#c3d0d0}"
            "QFrame#fieldPanel{background:white;border:1px solid #b9caca;border-radius:4px}"
            "QLabel#groupTitle{font-weight:bold;color:#245c60} QLabel#spaceInfo{color:#425c5e}"
            "QLabel#locationProblem,QLabel#permissionNote{color:#9b3a25}"
            "QCheckBox,QRadioButton{min-height:27px;spacing:8px} QCheckBox:disabled{color:#4c595a}"
            "QTextEdit,QPlainTextEdit,QLineEdit{background:white;color:#203437;border:1px solid #9fb0b0;"
            "border-radius:4px;padding:5px;selection-background-color:#137a75;selection-color:white}"
            "QProgressBar{min-height:12px;border:1px solid #8ba8a8;border-radius:5px;background:#edf3f3}"
            "QProgressBar::chunk{background:#009b92;border-radius:4px}"));
        auto outer = new QHBoxLayout(this);
        outer->setContentsMargins(0, 0, 0, 0);
        outer->setSpacing(0);
        brand = makeBrandPanel();
        outer->addWidget(brand);
        right = new QVBoxLayout;
        outer->addLayout(right, 1);
        pages = new WizardPages;
        right->addWidget(pages, 1);
        footer = new QFrame;
        footer->setObjectName("pageFooter");
        auto footerLayout = new QVBoxLayout(footer);
        footerLayout->setContentsMargins(0, 0, 0, 0);
        footerLayout->setSpacing(0);
        footerDivider = makeSetupDivider();
        footerLayout->addWidget(footerDivider);
        nav = new QHBoxLayout;
        footerLayout->addLayout(nav);
        nav->addStretch();
        back = makeSetupButton(t("上一步(&B)", "&Back"));
        quick = makeSetupButton(t("快速安装(&Q)", "&Quick install"));
        back->setObjectName("back");
        quick->setObjectName("quickInstall");
        next = makeSetupButton({}, true);
        next->setObjectName("primary");
        cancel = makeSetupButton();
        cancel->setObjectName("cancel");
        for (auto b : {back, quick, next, cancel}) { b->setAutoDefault(false); nav->addWidget(b); }
        next->setDefault(true);
        right->addWidget(footer);
        for (const auto &copy : copies) {
            if (canReplaceVersion(copy.version, packageVersion) && (!previous || previous->lastChanged < copy.lastChanged))
                previous = copy;
        }
        if (previous) plan = previous->plan;
        else plan.directory = defaultDirectory(false);
        plan.webUi = plan.webUi && packages.contains(setup::webPackage);
        plan.smartCrop = plan.smartCrop && packages.contains(setup::cropPackage);

        addWelcome();
        setMinimumWidth(qMax(640, brand->width() + 31 + pages->widget(Welcome)->minimumSizeHint().width()));
        addComponents();
        addLicense();
        addLocation();
        addReady();
        addInstalling();
        addFinished();
        configureEngine(engine);
        engine.setProcessChannelMode(QProcess::MergedChannels);
        connect(&engine, &QProcess::readyReadStandardOutput, this, [this]{ readProgress(engine.readAllStandardOutput()); });
        connect(&engine, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
            readProgress(engine.readAllStandardOutput());
            if (code == 0 && status == QProcess::NormalExit) runNextCommand();
            else complete(false);
        });
        connect(&engine, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart) { log += engine.errorString().toUtf8(); complete(false); }
        });
        connect(&machine, &MachineInstall::output, this, &Wizard::readProgress);
        connect(&machine, &MachineInstall::finished, this, [this](DWORD status) {
            if (status == ERROR_CANCELLED) {
                fast = false;
                showStep(Ready);
                setNote(permissionNote, t("已取消管理员授权。单击%1重试，或单击%2更改安装设置。",
                    "Administrator approval was cancelled. Click %1 to retry or %2 to review your choices.")
                    .arg(quotedCaption(nextCaption(Ready)), quotedCaption(back->text())));
                return;
            }
            if (status) log += '\n' + qt_error_string(int(status)).toUtf8();
            complete(status == 0 && installationMatches(plan, packages));
        });
        connect(next, &QPushButton::clicked, this, [this]{ forward(); });
        connect(back, &QPushButton::clicked, this, [this]{ goBack(); });
        connect(cancel, &QPushButton::clicked, this, &Wizard::reject);
        connect(quick, &QPushButton::clicked, this, [this]{
            plan = previous->plan;
            fast = true;
            const auto oldLicense = readFile(QDir(plan.directory).filePath("LICENSE"));
            if (!licenseBytes.isEmpty() && oldLicense == licenseBytes) start();
            else { agree->setChecked(false); showStep(License); }
        });
        showStep(Welcome);
    }
protected:
    void reject() override {
        if (step == Installing) return;
        if (step != Welcome && step != Finished) {
            QMessageBox question(QMessageBox::Question, windowTitle(),
                t("确定退出安装向导吗？", "Do you want to exit setup?"), QMessageBox::NoButton, this);
            auto quit = question.addButton(t("退出安装", "Exit setup"), QMessageBox::RejectRole);
            auto stay = question.addButton(t("继续安装", "Continue setup"), QMessageBox::AcceptRole);
            question.setDefaultButton(stay);
            question.setEscapeButton(stay);
            question.exec();
            if (question.clickedButton() != quit) return;
        }
        QDialog::reject();
    }
private:
    const bool zh;
    const QStringList engineOptions;
    const QString version = QString::fromUtf8(readFile(setupFile("version.txt"))).trimmed();
    const QString product = "Mosaicraft Desktop";
    const QString fullName = product + " " + version;
    const QByteArray licenseBytes = readFile(setupFile("LICENSE"));
    const SetupPackages packages = availablePackages(QCoreApplication::applicationDirPath());
    const QString packageVersion = packages.value(setup::desktopPackage).version;
    const QList<InstalledCopy> copies = installedCopies();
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
    QString nextCaption(Step s) const {
        if (s == Welcome) return t("下一步", "&Next");
        if (s == Ready) {
            return QFileInfo::exists(plan.directory + "/components.xml") ? t("覆盖安装(&I)", "Re&install")
                                                                       : t("安装(&I)", "&Install");
        }
        if (s == Finished) return t("完成(&F)", "&Finish");
        return t("下一步(&N)", "&Next");
    }
    QString nextInstruction(Step s) const {
        return t("单击%1继续。", "Click %1 to continue.").arg(quotedCaption(nextCaption(s)));
    }
    QString sizeText(qint64 bytes) const {
        return bytes < 0 ? t("无法读取", "Unavailable")
                         : QLocale(zh ? QLocale::Chinese : QLocale::English).formattedDataSize(
                               bytes, 1, QLocale::DataSizeTraditionalFormat);
    }
    qint64 installBytes(const InstallPlan &selection) const {
        return requiredInstallBytes(QCoreApplication::applicationDirPath(), packages, selection);
    }
    QString requiredSpace(const InstallPlan &selection) const {
        const auto requiredBytes = installBytes(selection);
        return requiredBytes < 0 ? t("无法读取所需空间", "Required space unavailable")
                                 : t("所需空间约 %1", "Approximate space required  %1").arg(sizeText(requiredBytes));
    }
    QLabel *label(const QString &text) {
        auto item = new QLabel(text);
        item->setTextFormat(Qt::PlainText);
        item->setWordWrap(true);
        return item;
    }
    QLabel *bodyHint(QVBoxLayout *body, const QString &text) {
        auto hint = label(text);
        hint->setObjectName("bodyHint");
        body->addWidget(hint);
        return hint;
    }
    static void setNote(QLabel *label, const QString &text) {
        label->setText(text);
        label->setVisible(!text.isEmpty());
    }
    static QFrame *fieldPanel() {
        auto frame = new QFrame;
        frame->setObjectName("fieldPanel");
        return frame;
    }
    QVBoxLayout *makePage(const QString &title, const QString &hint) {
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
    void addWelcome() {
        QStringList info{t("建议在继续安装前关闭正在运行的Mosaicraft实例。", "Close any running Mosaicraft windows before continuing."),
                         t("单击“下一步”继续，或单击“退出安装”以取消。", "Click Next to continue, or Exit setup to cancel.")};
        if (canQuickInstall()) info << t("单击“快速安装”使用上次的安装设置。", "Click Quick install to use your previous installation settings.");
        pages->addWidget(makeWelcomeText(product, "v" + version, t("安装向导", "Setup wizard"), info));
    }
    void addComponents() {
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
    void addLicense() {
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
    void addLocation() {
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
    void addReady() {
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
    void addInstalling() {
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
    void addFinished() {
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
    void showStep(Step s) {
        step = s;
        const bool home = s == Welcome;
        brand->setVisible(home);
        right->setContentsMargins(home ? 16 : 0, 0, home ? 15 : 0, home ? 11 : 0);
        right->setSpacing(0);
        footer->setStyleSheet(home ? QStringLiteral("QFrame#pageFooter{background:white}") : QString());
        footerDivider->setVisible(!home);
        nav->setContentsMargins(home ? 0 : 20, home ? 0 : 10, home ? 0 : 20, home ? 0 : 11);
        nav->setSpacing(home ? 18 : 12);
        for (auto button : {quick, next, cancel}) {
            button->setProperty("welcomeButton", home);
            button->updateGeometry();
        }
        for (auto button : {back, next, cancel}) button->setMinimumWidth(home ? 0 : 86);
        pages->setCurrentIndex(s);
        pages->updateGeometry();
        quick->setVisible(s == Welcome && canQuickInstall());
        const bool installing = s == Installing;
        back->setVisible(!home && s != Finished);
        back->setEnabled(!installing);
        next->setEnabled(!installing && (s != License || (agree->isChecked() && !licenseBytes.isEmpty())));
        next->setText(nextCaption(s));
        cancel->setText(home ? t("退出安装", "E&xit setup") : t("取消(&C)", "&Cancel"));
        if (home && zh) {
            next->setShortcut(QKeySequence("Alt+N"));
            cancel->setShortcut(QKeySequence("Alt+X"));
        }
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
    bool canQuickInstall() const {
        return previous && componentsAvailable(packages, previous->plan);
    }
    void updateComponentSpace() {
        InstallPlan selection = plan;
        selection.webUi = webUi->isChecked();
        selection.smartCrop = smartCrop->isChecked();
        componentSpace->setText(requiredSpace(selection));
    }
    void saveComponents() {
        if (plan.allUsers != shared->isChecked()) plan.directory = defaultDirectory(shared->isChecked());
        plan.allUsers = shared->isChecked();
        plan.startMenu = menu->isChecked();
        plan.desktop = desktop->isChecked();
        plan.webUi = webUi->isChecked();
        plan.smartCrop = smartCrop->isChecked();
    }
    QString enteredDirectory() const {
        return QDir::cleanPath(QDir::fromNativeSeparators(directory->text().trimmed()));
    }
    void goBack() {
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
    void forward() {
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
    QString destinationIssue(const QString &path, bool valid, qint64 available, bool verifyExisting) const {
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
    bool updateLocation(bool verifyExisting = false) {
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
    void start() {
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
    void runNextCommand() {
        if (pendingCommands.isEmpty()) complete(installationMatches(plan, packages));
        else engine.start(engineProgram, engineOptions + pendingCommands.takeFirst());
    }
    void readProgress(const QByteArray &chunk) {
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
    void complete(bool success) {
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
};
}

std::unique_ptr<QDialog> makeSetupWizard(const QStringList &uiLanguages, const QStringList &engineOptions,
                                       MachineInstall::Launch elevate)
{
    bool chinese = false;
    for (const auto &tag : uiLanguages) {
        const auto preferred = QLocale(tag).language();
        if (preferred == QLocale::Chinese) { chinese = true; break; }
        if (preferred == QLocale::English) break;
    }
    QApplication::setStyle(new SetupStyle);
    QApplication::setFont(QFont(chinese ? "Microsoft YaHei UI" : "Segoe UI", 10));
    return std::make_unique<Wizard>(chinese, engineOptions, elevate);
}
