#pragma once

#include <windows.h>
#include <objbase.h>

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
    // 整键改名保留原处理器的值、子键和权限。目标已存在时 Windows 会拒绝覆盖。
    return disable ? RegRenameKey(handlers, active, backup) : RegRenameKey(handlers, backup, active);
}
}
