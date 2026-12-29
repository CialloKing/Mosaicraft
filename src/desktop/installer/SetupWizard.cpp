#include "SetupWizardDialog.h"
#include "SetupAppearance.h"

#include <QApplication>
#include <QByteArray>
#include <QCheckBox>
#include <QColor>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QIODevice>
#include <QIcon>
#include <QLabel>
#include <QLineEdit>
#include <QList>
#include <QLocale>
#include <QMessageBox>
#include <QPainter>
#include <QPen>
#include <QPlainTextEdit>
#include <QPolygonF>
#include <QProcess>
#include <QProgressBar>
#include <QProxyStyle>
#include <QPushButton>
#include <QRadioButton>
#include <QRectF>
#include <QScrollBar>
#include <QSize>
#include <QStackedWidget>
#include <QString>
#include <QStringList>
#include <QStringLiteral>
#include <QStyleOption>
#include <QTextEdit>
#include <QVBoxLayout>
#include <QWidget>
#include <QtLogging>

#include <algorithm>

namespace {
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
} // namespace

namespace setup {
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

Wizard::Wizard(bool chinese, const QStringList &options, const QList<InstalledCopy> &copies,
               MachineInstall::Launch elevate)
    : zh(chinese), engineOptions(withSetupCache(options)), machine(elevate)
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
    nav->setSpacing(12);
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
    for (auto b : {back, quick, next, cancel}) { b->setAutoDefault(false); b->setMinimumWidth(86); nav->addWidget(b); }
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

void Wizard::reject() {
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
} // namespace setup

std::unique_ptr<QDialog> makeSetupWizard(const QStringList &uiLanguages, const QStringList &engineOptions,
                                       const QList<InstalledCopy> &copies, MachineInstall::Launch elevate)
{
    bool chinese = false;
    for (const auto &tag : uiLanguages) {
        const auto preferred = QLocale(tag).language();
        if (preferred == QLocale::Chinese) { chinese = true; break; }
        if (preferred == QLocale::English) break;
    }
    QApplication::setStyle(new SetupStyle);
    QApplication::setFont(QFont(chinese ? "Microsoft YaHei UI" : "Segoe UI", 10));
    return std::make_unique<setup::Wizard>(chinese, engineOptions, copies, elevate);
}
