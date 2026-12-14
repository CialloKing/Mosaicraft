#Requires -Version 5.1
<#
.SYNOPSIS
    查看、禁用或恢复 Windows 的 AVIF 属性处理器。与 Mosaicraft Qt 共用备份。
.EXAMPLE
    .\Set-AvifPropertyHandler.ps1 Disable
.EXAMPLE
    .\Set-AvifPropertyHandler.ps1 Restore
#>
[CmdletBinding(SupportsShouldProcess)]
param(
    [Parameter(Position = 0)]
    [ValidateSet('Status', 'Disable', 'Restore')]
    [string]$Action
)

$ErrorActionPreference = 'Stop'
if ([Environment]::OSVersion.Platform -ne 'Win32NT') {
    throw '此工具仅适用于 Windows。'
}

function Get-AvifHandlerState {
    # 即使从 32 位 PowerShell 启动，也读取文件资源管理器使用的 64 位视图。
    $machine = [Microsoft.Win32.RegistryKey]::OpenBaseKey('LocalMachine', 'Registry64')
    $handlers = $null
    try {
        $handlers = $machine.OpenSubKey('SOFTWARE\Microsoft\Windows\CurrentVersion\PropertySystem\PropertyHandlers')
        if (!$handlers) { throw '无法读取 Windows 属性处理器注册表。' }
        $names = $handlers.GetSubKeyNames()
        $active = $names -contains '.avif'
        $backup = $names -contains 'Mosaicraft.Disabled.avif'
        if ($active -and $backup) { return 'Conflict' }
        if (!$active -and !$backup) { return 'Missing' }

        # 和 Qt 一样，只把含有效 CLSID 的默认值视为可用的注册项或备份。
        $name = if ($active) { '.avif' } else { 'Mosaicraft.Disabled.avif' }
        $key = $handlers.OpenSubKey($name)
        try {
            $id = [guid]::Empty
            if (!$key -or ![guid]::TryParseExact($key.GetValue(''), 'B', [ref]$id) -or
                $id -eq [guid]::Empty -or $key.GetValueKind('') -ne 'String') {
                throw '无法确认 AVIF 属性处理器注册项或备份的有效性。'
            }
        }
        finally {
            if ($key) { $key.Dispose() }
        }
        if ($active) { return 'Enabled' }
        return 'Disabled'
    }
    finally {
        if ($handlers) { $handlers.Dispose() }
        $machine.Dispose()
    }
}

$interactive = !$Action
$messages = @{
    Enabled  = 'Enabled  AVIF 属性处理器已启用。'
    Disabled = 'Disabled  已禁用，原注册项已备份。'
    Missing  = 'Missing  未注册 AVIF 属性处理器，也没有 Mosaicraft 备份。'
    Conflict = 'Conflict  当前注册项与备份同时存在，已保留两者，未覆盖。'
}
try {
    $state = Get-AvifHandlerState
    Write-Output $messages[$state]
    if ($Action -eq 'Status') { return }
    if ($state -in 'Missing', 'Conflict') {
        if ($interactive) { return }
        throw '没有可安全执行的操作。'
    }

    if ($interactive) {
        Write-Host '更改影响本机所有用户。禁用后，资源管理器和搜索可能无法读取 AVIF 尺寸等信息。'
        if ($state -eq 'Enabled') {
            if ((Read-Host '输入 D 禁用 (Disable)，其他输入取消') -ne 'D') { return }
            $Action = 'Disable'
        } else {
            if ((Read-Host '输入 R 恢复 (Restore)，其他输入取消') -ne 'R') { return }
            $Action = 'Restore'
        }
    }
    $expected = if ($Action -eq 'Disable') { 'Disabled' } else { 'Enabled' }
    if ($state -eq $expected) { return }
    if (!$PSCmdlet.ShouldProcess('Windows AVIF property handler (all users)', $Action)) { return }

    # 只提升同目录下的专用程序，脚本本身不需要管理员权限。
    $helper = Join-Path $PSScriptRoot 'MosaicraftAvifHandler.exe'
    if (!(Test-Path -LiteralPath $helper -PathType Leaf)) {
        throw '请将脚本和 MosaicraftAvifHandler.exe 放在同一个目录。'
    }
    $process = Start-Process -FilePath $helper -ArgumentList $Action.ToLowerInvariant() -Verb RunAs -WindowStyle Hidden -Wait -PassThru
    if ($process.ExitCode -ne 0) {
        throw [ComponentModel.Win32Exception]::new($process.ExitCode)
    }
    $state = Get-AvifHandlerState
    Write-Output $messages[$state]
    if ($state -ne $expected) { throw '注册状态与预期不符，请重新检查。' }
}
finally {
    if ($interactive) { [void](Read-Host '按 Enter 键退出') }
}
