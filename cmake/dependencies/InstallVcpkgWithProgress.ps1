# The PowerShell -File binder can split a vcpkg option at its drive-letter colon.
$commandLine = [Environment]::GetCommandLineArgs()
$fileOption = [Array]::IndexOf($commandLine, '-File')
$firstArgument = $fileOption + 2
if ($fileOption -lt 0 -or $commandLine.Length - $firstArgument -lt 5) {
    throw 'Expected dependency install arguments from PrepareDependencies.cmake'
}
$buildtrees, $triplet, $hostTriplet, $vcpkg, $installArguments = $commandLine[$firstArgument..($commandLine.Length - 1)]
$ready = [System.Threading.ManualResetEventSlim]::new($false)
$finished = [System.Threading.ManualResetEventSlim]::new($false)
$watcher = [PowerShell]::Create()
[void]$watcher.AddScript({
    param($Buildtrees, $Triplets, $Ready, $Finished)

    $tripletPattern = ($Triplets | ForEach-Object { [regex]::Escape($_) }) -join '|'
    $logPattern = "^(?:config|build|install)-(?:$tripletPattern)(?:-rel|-dbg)?-(?:out|err)\.log$"
    $fileShare = [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete
    $snapshots = @{}
    $lastMessages = @{}
    $console = [IO.StreamWriter]::new([Console]::OpenStandardOutput(), [Text.UTF8Encoding]::new($false), 1024, $true)
    $console.AutoFlush = $true

    function Show-LogUpdate($File, $Port, $Initialize) {
        $path = $File.FullName
        try {
            # FileInfo.Length can lag while Ninja is writing on Windows.
            $stream = [IO.File]::Open($path, [IO.FileMode]::Open, [IO.FileAccess]::Read, $fileShare)
            try {
                $length = $stream.Length
                $stamp = "$length/$($File.LastWriteTimeUtc.Ticks)"
                if ($snapshots[$path] -eq $stamp) { return }
                $snapshots[$path] = $stamp
                if ($Initialize -or $length -eq 0) { return }

                [void]$stream.Seek([Math]::Max(0L, $length - 65536L), [IO.SeekOrigin]::Begin)
                $reader = [IO.StreamReader]::new($stream, [Text.Encoding]::UTF8)
                try { $tail = $reader.ReadToEnd() } finally { $reader.Dispose() }
            } finally {
                $stream.Dispose()
            }
        } catch [IO.IOException] {
            return
        } catch [UnauthorizedAccessException] {
            return
        }

        if ($File.Name -eq 'CMakeConfigureLog.yaml') {
            $checks = [regex]::Matches($tail, '(?m)^\s+variable: "([^"\r\n]+)"')
            if ($checks.Count -eq 0) { return }
            $line = 'CMake check ' + $checks[$checks.Count - 1].Groups[1].Value
        } else {
            $messages = [regex]::Matches($tail, '(?m)^(?:\[\s*\d+/\s*\d+\]|-- |CMake (?:Warning|Error)|[^\r\n]*\bfatal error\b)[^\r\n]*')
            if ($messages.Count -eq 0) { return }
            $line = $messages[$messages.Count - 1].Value
            if ($line.Length -gt 200 -and $line -match '^\[\s*\d+/\s*\d+\]') {
                $line = $Matches[0]
            }
        }
        if ($lastMessages[$path] -ne $line) {
            $lastMessages[$path] = $line
            $console.WriteLine("[$Port] $line")
        }
    }

    function Show-BuildProgress($Initialize) {
        foreach ($port in Get-ChildItem -LiteralPath $Buildtrees -Directory -ErrorAction SilentlyContinue) {
            foreach ($log in Get-ChildItem -LiteralPath $port.FullName -File -Filter '*.log' -ErrorAction SilentlyContinue) {
                if ($log.Name -match $logPattern) { Show-LogUpdate $log $port.Name $Initialize }
            }
            foreach ($target in $Triplets) {
                foreach ($config in 'rel', 'dbg') {
                    $probe = Get-Item -LiteralPath "$($port.FullName)/$target-$config/CMakeFiles/CMakeConfigureLog.yaml" `
                        -ErrorAction SilentlyContinue
                    if ($probe) { Show-LogUpdate $probe $port.Name $Initialize }
                }
            }
        }
    }

    try {
        try { Show-BuildProgress $true } finally { $Ready.Set() }
        while (-not $Finished.Wait(1000)) { Show-BuildProgress $false }
        Show-BuildProgress $false
    } finally {
        $console.Dispose()
    }
}).AddArgument($buildtrees).AddArgument(@($triplet, $hostTriplet | Select-Object -Unique)).AddArgument($ready).AddArgument($finished)
$monitor = $watcher.BeginInvoke()
$status = 1
try {
    [void]$ready.Wait(5000)
    & $vcpkg @installArguments
    $status = $LASTEXITCODE
} finally {
    $finished.Set()
    try { [void]$watcher.EndInvoke($monitor) } catch { Write-Warning $_.Exception.Message }
    $watcher.Dispose()
    $ready.Dispose()
    $finished.Dispose()
}
exit $status
