param(
    [string]$CliPath = (Join-Path $PSScriptRoot "..\build-release\x64dbg-cli.exe"),
    [string]$OutputDirectory = (Join-Path $PSScriptRoot "..\demo-output")
)

$ErrorActionPreference = "Stop"
$CliPath = [IO.Path]::GetFullPath($CliPath)
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)

if (-not (Test-Path -LiteralPath $CliPath -PathType Leaf)) {
    throw "CLI not found: $CliPath. Build target headless first or pass -CliPath."
}

New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
$jsonlPath = Join-Path $OutputDirectory "cli-session.jsonl"
$helpPath = Join-Path $OutputDirectory "cli-help.txt"
$errorPath = Join-Path $OutputDirectory "cli-invalid-argument.txt"

function Invoke-Cli {
    param(
        [string[]]$Arguments,
        [string]$InputText = ""
    )

    $startInfo = [Diagnostics.ProcessStartInfo]::new()
    $startInfo.FileName = $CliPath
    $startInfo.UseShellExecute = $false
    $startInfo.CreateNoWindow = $true
    $startInfo.RedirectStandardInput = $true
    $startInfo.RedirectStandardOutput = $true
    $startInfo.RedirectStandardError = $true
    $startInfo.Arguments = ($Arguments | ForEach-Object {
        '"' + $_.Replace('"', '\"') + '"'
    }) -join " "

    $process = [Diagnostics.Process]::new()
    $process.StartInfo = $startInfo
    [void]$process.Start()
    $process.StandardInput.Write($InputText)
    $process.StandardInput.Close()
    $stdout = $process.StandardOutput.ReadToEnd()
    $stderr = $process.StandardError.ReadToEnd()
    $process.WaitForExit()

    [PSCustomObject]@{
        ExitCode = $process.ExitCode
        Stdout = $stdout
        Stderr = $stderr
    }
}

Write-Host "[1/3] Check --help"
$help = Invoke-Cli -Arguments @("--help")
$help.Stdout | Set-Content -LiteralPath $helpPath -Encoding UTF8
if ($help.ExitCode -ne 0) {
    throw "--help failed, exit code: $($help.ExitCode)"
}

Write-Host "[2/3] Run JSONL CLI session"
$session = Invoke-Cli -Arguments @("--format", "jsonl") -InputText "exit`n"
$session.Stdout | Set-Content -LiteralPath $jsonlPath -Encoding UTF8
if ($session.ExitCode -ne 0) {
    throw "CLI session failed, exit code: $($session.ExitCode)`n$($session.Stderr)"
}

$events = @(
    $session.Stdout -split "`r?`n" |
        Where-Object { $_.Trim().Length -gt 0 } |
        ForEach-Object { $_ | ConvertFrom-Json }
)
$stateEvent = $events | Where-Object { $_.type -eq "state" -and $_.state -eq "initialized" }
$exitEvent = $events | Where-Object { $_.type -eq "exit" -and $_.code -eq 0 }
if (-not $stateEvent) {
    throw "JSONL session is missing the initialized state event."
}
if (-not $exitEvent) {
    throw "JSONL session is missing the code=0 exit event."
}

Write-Host "[3/3] Check invalid-argument exit code"
$invalid = Invoke-Cli -Arguments @("--format", "invalid")
($invalid.Stdout + $invalid.Stderr) | Set-Content -LiteralPath $errorPath -Encoding UTF8
if ($invalid.ExitCode -ne 2) {
    throw "Expected invalid-argument exit code 2, got: $($invalid.ExitCode)"
}

Write-Host "Demo passed."
Write-Host "  JSONL: $jsonlPath"
Write-Host "  Help:  $helpPath"
Write-Host "  Error: $errorPath"
