#include "WindowsAvifHandler.h"

#include <cstring>

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR command, int)
{
    // 提权入口只接受固定动作，注册表位置和备份名称均不由调用者提供。
    const bool disable = std::strcmp(command, "disable") == 0;
    if (!disable && std::strcmp(command, "restore") != 0)
    {
        return ERROR_INVALID_PARAMETER;
    }

    HKEY handlers = nullptr;
    const auto error = RegOpenKeyExW(HKEY_LOCAL_MACHINE, avifHandler::path, 0, KEY_WRITE | KEY_WOW64_64KEY, &handlers);
    if (error != ERROR_SUCCESS)
    {
        return error;
    }
    const auto result = avifHandler::setDisabled(handlers, disable);
    RegCloseKey(handlers);
    return result;
}
