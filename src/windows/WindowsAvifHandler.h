#pragma once

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>

namespace avifHandler
{
inline constexpr wchar_t path[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\PropertySystem\\PropertyHandlers";
inline constexpr wchar_t active[] = L".avif";
inline constexpr wchar_t backup[] = L"Mosaicraft.Disabled.avif";

enum class State
{
    Enabled,
    Disabled,
    Missing,
    Conflict,
    Unreadable
};

inline State state(HKEY handlers)
{
    const auto probe = [handlers](const wchar_t *name)
    {
        HKEY key = nullptr;
        const auto result = RegOpenKeyExW(handlers, name, 0, KEY_QUERY_VALUE, &key);
        if (result == ERROR_SUCCESS)
        {
            RegCloseKey(key);
        }
        return result;
    };
    const auto current = probe(active);
    const auto saved = probe(backup);
    if ((current != ERROR_SUCCESS && current != ERROR_FILE_NOT_FOUND) ||
        (saved != ERROR_SUCCESS && saved != ERROR_FILE_NOT_FOUND))
    {
        return State::Unreadable;
    }
    if (current == ERROR_SUCCESS && saved == ERROR_SUCCESS)
    {
        return State::Conflict;
    }
    if (current == ERROR_FILE_NOT_FOUND && saved == ERROR_FILE_NOT_FOUND)
    {
        return State::Missing;
    }

    // 空键或损坏的备份不代表可用的属性处理器。默认值必须是处理器的 CLSID。
    const auto name = current == ERROR_SUCCESS ? active : backup;
    wchar_t value[39];
    DWORD bytes = sizeof(value);
    IID id;
    if (RegGetValueW(handlers, name, nullptr, RRF_RT_REG_SZ, nullptr, value, &bytes) != ERROR_SUCCESS ||
        FAILED(IIDFromString(value, &id)) || IsEqualGUID(id, GUID_NULL))
    {
        return State::Unreadable;
    }
    return current == ERROR_SUCCESS ? State::Enabled : State::Disabled;
}

inline LSTATUS setDisabled(HKEY handlers, bool disable)
{
    // 授权期间注册项可能已变化。提权后重新核对，不能把损坏的备份恢复为系统处理器。
    if (state(handlers) != (disable ? State::Enabled : State::Disabled))
    {
        return ERROR_INVALID_DATA;
    }
    // 整键改名保留原处理器的值、子键和权限。目标已存在时 Windows 会拒绝覆盖。
    return disable ? RegRenameKey(handlers, active, backup) : RegRenameKey(handlers, backup, active);
}

// 只提升独立工具。桌面端异步等待，卸载器要等到操作结束才能删除工具。
inline DWORD launchElevated(const wchar_t *file, HWND owner, bool disable, HANDLE &process)
{
    SHELLEXECUTEINFOW request
    {
        sizeof(SHELLEXECUTEINFOW)
    };
    request.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    request.hwnd = owner;
    request.lpVerb = L"runas";
    request.lpFile = file;
    request.lpParameters = disable ? L"disable" : L"restore";
    request.nShow = SW_HIDE;
    if (!ShellExecuteExW(&request))
    {
        return GetLastError();
    }
    process = request.hProcess;
    return process ? ERROR_SUCCESS : ERROR_INVALID_HANDLE;
}
}
