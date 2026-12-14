#include "WindowsAvifSettings.h"

#include <QCoreApplication>
#include <QDir>
#include <QFrame>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>
#include <QWinEventNotifier>
#include <qt_windows.h>
#include <shellapi.h>

#include "windows/WindowsAvifHandler.h"

namespace
{
using avifHandler::State;

State currentState()
{
    HKEY handlers = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, avifHandler::path, 0, KEY_READ | KEY_WOW64_64KEY, &handlers) != ERROR_SUCCESS)
    {
        return State::Unreadable;
    }
    const auto result = avifHandler::state(handlers);
    RegCloseKey(handlers);
    return result;
}
}

WindowsAvifSettings::WindowsAvifSettings(QWidget *parent)
    : QWidget(parent), status(new QLabel(this)), action(new QPushButton(this)), feedback(new QLabel(this))
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 6);
    layout->setSpacing(12);
    auto *heading = new QLabel(tr("Windows 兼容性"), this);
    heading->setProperty("sectionTitle", true);
    layout->addWidget(heading);

    auto *card = new QFrame(this);
    card->setObjectName("avifHandlerCard");
    auto *content = new QVBoxLayout(card);
    content->setContentsMargins(16, 14, 16, 14);
    content->setSpacing(12);
    auto *title = new QLabel(tr("AVIF 右键卡顿修复"), card);
    title->setObjectName("avifHeading");
    content->addWidget(title);
    auto *description = new QLabel(tr("右键单击包含大量 Grid 图块的 AVIF 图片时，资源管理器可能长时间无响应。"
                                      "禁用 Windows 的 AVIF 属性处理器可缓解此问题。"), card);
    description->setProperty("muted", true);
    description->setWordWrap(true);
    content->addWidget(description);

    auto *row = new QHBoxLayout;
    auto *caption = new QLabel(tr("属性处理器状态"), card);
    caption->setProperty("muted", true);
    row->addWidget(caption);
    status->setObjectName("avifHandlerStatus");
    status->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    status->setWordWrap(true);
    row->addWidget(status, 1);
    content->addLayout(row);

    // The system change is immediate. Pressing Enter to save preferences must never trigger it.
    action->setObjectName("avifHandlerButton");
    action->setAutoDefault(false);
    action->setIcon(QIcon(":/icons/shield.png"));
    action->setIconSize(QSize(17, 17));
    connect(action, &QPushButton::clicked, this, &WindowsAvifSettings::apply);
    content->addWidget(action);
    feedback->setObjectName("avifHandlerFeedback");
    feedback->setTextFormat(Qt::PlainText);
    feedback->setWordWrap(true);
    content->addWidget(feedback);
    auto *hint = new QLabel(tr("管理员授权后立即对本机所有用户生效，无需保存。此操作不会修改图片文件，"
                               "禁用后资源管理器和搜索可能无法读取图片尺寸等属性。"), card);
    hint->setWordWrap(true);
    hint->setProperty("muted", true);
    content->addWidget(hint);
    layout->addWidget(card);

    // 处理器可能被系统重新注册，不能把上一次操作当作当前状态。
    auto *timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, [this]
    {
        if (isVisible())
        {
            refresh();
        }
    });
    timer->start(2000);
    showState(currentState());
}

void WindowsAvifSettings::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    refresh();
}

void WindowsAvifSettings::refresh()
{
    if (!action->isEnabled())
    {
        return;
    }
    const auto state = currentState();
    // 周期检查只处理外部变化，不能每两秒清掉失败或取消提示。
    if (state != displayedState)
    {
        showState(state);
    }
}

void WindowsAvifSettings::showState(State state)
{
    displayedState = state;
    feedback->hide();
    action->setVisible(state == State::Enabled || state == State::Disabled);
    action->setEnabled(true);
    status->setStyleSheet(state == State::Disabled ? QStringLiteral("color: #73d79a;") : QString());
    switch (state)
    {
    case State::Enabled:
        status->setText(tr("已启用"));
        action->setText(tr("禁用 AVIF 属性处理器"));
        break;
    case State::Disabled:
        status->setText(tr("已禁用"));
        action->setText(tr("启用 AVIF 属性处理器"));
        break;
    case State::Missing: status->setText(tr("未注册 AVIF 属性处理器，没有可恢复的备份。")); break;
    case State::Conflict: status->setText(tr("AVIF 属性处理器已重新注册。为避免覆盖，已保留当前注册项和备份。")); break;
    case State::Unreadable: status->setText(tr("无法确认 AVIF 属性处理器的注册信息或备份是否有效。")); break;
    }
}

void WindowsAvifSettings::apply()
{
    // 若两次轮询之间外部改了注册项，不能把用户刚才的点击解释成相反的操作。
    const auto requested = displayedState;
    refresh();
    if (requested != displayedState || (requested != State::Enabled && requested != State::Disabled))
    {
        return;
    }
    const bool disable = requested == State::Enabled;
    action->setEnabled(false);
    feedback->hide();
    status->setStyleSheet(QString());
    status->setText(disable ? tr("正在禁用…") : tr("正在启用…"));
    const auto file = QDir::toNativeSeparators(QCoreApplication::applicationDirPath() + "/MosaicraftAvifHandler.exe").toStdWString();
    SHELLEXECUTEINFOW request
    {
        sizeof(SHELLEXECUTEINFOW)
    };
    request.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    request.hwnd = reinterpret_cast<HWND>(window()->winId());
    request.lpVerb = L"runas";
    request.lpFile = file.c_str();
    request.lpParameters = disable ? L"disable" : L"restore";
    request.nShow = SW_HIDE;
    if (!ShellExecuteExW(&request))
    {
        finish(disable, GetLastError());
        return;
    }
    if (!request.hProcess)
    {
        finish(disable, ERROR_INVALID_HANDLE);
        return;
    }

    // 即使用户提前关闭设置窗口，也要释放进程句柄。
    const auto process = request.hProcess;
    auto *done = new QWinEventNotifier(process, this);
    connect(done, &QObject::destroyed, [process]
    {
        CloseHandle(process);
    });
    connect(done, &QWinEventNotifier::activated, this, [this, done, process, disable]
    {
        done->setEnabled(false);
        done->deleteLater();
        DWORD code = ERROR_GEN_FAILURE;
        if (!GetExitCodeProcess(process, &code))
        {
            code = GetLastError();
        }
        finish(disable, code);
    });
}

void WindowsAvifSettings::finish(bool disable, unsigned long error)
{
    // 状态、可执行的下一步和操作结果都以同一次回读为准。
    const auto actual = currentState();
    showState(actual);
    if (error == ERROR_SUCCESS && actual == (disable ? State::Disabled : State::Enabled))
    {
        return;
    }
    if (error == ERROR_CANCELLED)
    {
        feedback->setStyleSheet(QString());
        feedback->setText(disable ? tr("已取消禁用。") : tr("已取消启用。"));
    }
    else
    {
        const auto reason = error == ERROR_SUCCESS ? tr("注册状态与预期不符。")
            : tr("错误 %1，%2").arg(error).arg(qt_error_string(error));
        feedback->setStyleSheet(QStringLiteral("color: #ffac99;"));
        feedback->setText((disable ? tr("禁用失败。%1") : tr("启用失败。%1")).arg(reason));
    }
    feedback->show();
}
