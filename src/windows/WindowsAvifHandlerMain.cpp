#include "WindowsAvifHandler.h"

#include <cstring>
#include <shlobj_core.h>

namespace
{
DWORD restoreAsAdministrator()
{
    wchar_t file[32768];
    const auto length = GetModuleFileNameW(nullptr, file, ARRAYSIZE(file));
    if (!length || length >= ARRAYSIZE(file))
    {
        return GetLastError();
    }
    HANDLE process = nullptr;
    const auto error = avifHandler::launchElevated(file, nullptr, false, process);
    if (error != ERROR_SUCCESS)
    {
        return error;
    }
    DWORD code = ERROR_GEN_FAILURE;
    if (WaitForSingleObject(process, INFINITE) == WAIT_OBJECT_0)
    {
        GetExitCodeProcess(process, &code);
    }
    CloseHandle(process);
    return code;
}
}

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR command, int)
{
    // 提权入口只接受固定动作，注册表位置和备份名称均不由调用者提供。
    const bool disable = std::strcmp(command, "disable") == 0;
    const bool check = std::strcmp(command, "status") == 0;
    const bool interactive = std::strcmp(command, "restore-interactive") == 0;
    if (!check && !disable && !interactive && std::strcmp(command, "restore") != 0)
    {
        return ERROR_INVALID_PARAMETER;
    }

    HKEY handlers = nullptr;
    const REGSAM access = KEY_READ | KEY_WOW64_64KEY | (check ? 0 : KEY_WRITE);
    const auto error = RegOpenKeyExW(HKEY_LOCAL_MACHINE, avifHandler::path, 0, access, &handlers);
    if (interactive && error == ERROR_ACCESS_DENIED)
    {
        // 提权子进程只执行 restore，取消授权或权限仍不足时不能重复弹窗。
        return restoreAsAdministrator();
    }
    if (error != ERROR_SUCCESS)
    {
        return error;
    }
    if (check)
    {
        const auto state = avifHandler::state(handlers);
        RegCloseKey(handlers);
        switch (state)
        {
        case avifHandler::State::Enabled:
        case avifHandler::State::Missing:
            return ERROR_SUCCESS;
        case avifHandler::State::Disabled:
            return ERROR_SERVICE_DISABLED;
        case avifHandler::State::Conflict:
            return ERROR_ALREADY_EXISTS;
        default:
            return ERROR_INVALID_DATA;
        }
    }
    const auto result = avifHandler::setDisabled(handlers, disable);
    RegCloseKey(handlers);
    if (result == ERROR_SUCCESS)
    {
        // Qt 和 PowerShell 都需要通知资源管理器重新读取关联。
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    }
    return result;
}
