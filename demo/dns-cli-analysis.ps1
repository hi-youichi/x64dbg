param(
    [string]$CliPath = (Join-Path $PSScriptRoot "..\build-release\x64dbg-cli.exe"),
    [string]$DemoPath = (Join-Path $PSScriptRoot "dns_demo.exe"),
    [string]$Hostname = "example.com",
    [string]$OutputDirectory = (Join-Path $PSScriptRoot "..\demo-output")
)

$ErrorActionPreference = "Stop"
$CliPath = [IO.Path]::GetFullPath($CliPath)
$DemoPath = [IO.Path]::GetFullPath($DemoPath)
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
$logPath = Join-Path $OutputDirectory "dns-cli-analysis.jsonl"

if (-not (Test-Path -LiteralPath $CliPath -PathType Leaf)) {
    throw "找不到 x64dbg CLI: $CliPath"
}
if (-not (Test-Path -LiteralPath $DemoPath -PathType Leaf)) {
    throw "找不到 DNS Demo: $DemoPath。请先运行 build-dns-demo.ps1。"
}

New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null

$startInfo = [Diagnostics.ProcessStartInfo]::new()
$startInfo.FileName = $CliPath
$startInfo.UseShellExecute = $false
$startInfo.CreateNoWindow = $true
$startInfo.RedirectStandardInput = $true
$startInfo.RedirectStandardOutput = $true
$startInfo.RedirectStandardError = $true
$startInfo.Arguments = '--format jsonl -c run "' + $DemoPath + '" -- "' + $Hostname.Replace('"', '\"') + '"'

$process = [Diagnostics.Process]::new()
$process.StartInfo = $startInfo
[void]$process.Start()
$process.StandardInput.WriteLine("exit")
$process.StandardInput.Close()
$stdout = $process.StandardOutput.ReadToEnd()
$stderr = $process.StandardError.ReadToEnd()
$process.WaitForExit()

$stdout | Set-Content -LiteralPath $logPath -Encoding UTF8
if ($process.ExitCode -ne 0) {
    throw "x64dbg CLI 分析失败，退出码: $($process.ExitCode)`n$stderr"
}

$events = @(
    $stdout -split "`r?`n" |
        Where-Object { $_.Trim().Length -gt 0 } |
        ForEach-Object { $_ | ConvertFrom-Json }
)
$joinedLogs = ($events | Where-Object { $_.type -eq "log" } | ForEach-Object message) -join "`n"
if ($joinedLogs -notmatch "dns_demo\.exe") {
    throw "CLI 日志中没有发现 DNS Demo 模块。"
}
if ($joinedLogs -notmatch "ws2_32\.dll") {
    throw "CLI 日志中没有发现 Winsock 模块。"
}
if (-not ($events | Where-Object { $_.type -eq "state" -and $_.state -eq "stopped" })) {
    throw "CLI 日志中没有发现目标初始断点事件。"
}

Write-Host "DNS x64dbg CLI 分析完成。"
Write-Host "  Hostname: $Hostname"
Write-Host "  JSONL:    $logPath"
