#include "WindowsAvifSettings.h"

#include <QCoreApplication>
#include <QDir>
#include <QFrame>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QMessageBox>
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
    : QWidget(parent), status(new QLabel(this)), action(new QPushButton(this))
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
    connect(action, &QPushButton::clicked, this, [this]
    {
        apply(disableOnClick);
    });
    content->addWidget(action);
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
        if (isVisible() && isEnabled())
        {
            refresh();
        }
    });
    timer->start(2000);
    refresh();
}

void WindowsAvifSettings::refresh()
{
    const auto state = currentState();
    disableOnClick = state == State::Enabled;
    action->setVisible(disableOnClick || state == State::Disabled);
    action->setText(disableOnClick ? tr("禁用 AVIF 属性处理器") : tr("恢复 AVIF 属性处理器"));
    switch (state)
    {
    case State::Enabled: status->setText(tr("已启用")); break;
    case State::Disabled: status->setText(tr("已禁用")); break;
    case State::Missing: status->setText(tr("未注册 AVIF 属性处理器，没有可恢复的备份。")); break;
    case State::Conflict: status->setText(tr("AVIF 属性处理器已重新注册。为避免覆盖，已保留当前注册项和备份。")); break;
    case State::Unreadable: status->setText(tr("无法读取 AVIF 属性处理器的注册状态。")); break;
    }
    const auto color = state == State::Disabled ? QStringLiteral("color: #73d79a;") : QString();
    if (status->styleSheet() != color)
    {
        status->setStyleSheet(color);
    }
}

void WindowsAvifSettings::apply(bool disable)
{
    setEnabled(false);
    status->setText(tr("正在更改系统设置…"));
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
    setEnabled(true);
    refresh();
    if (error == ERROR_CANCELLED)
    {
        return;
    }
    if (error != ERROR_SUCCESS)
    {
        QMessageBox::warning(this, tr("AVIF 右键卡顿修复"), tr("无法更改 AVIF 属性处理器（错误 %1）。\n%2").arg(error).arg(qt_error_string(error)));
        return;
    }
    if (currentState() != (disable ? State::Disabled : State::Enabled))
    {
        QMessageBox::warning(this, tr("AVIF 右键卡顿修复"), tr("注册状态与预期不符，请检查当前设置。"));
    }
}
