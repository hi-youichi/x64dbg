param(
    [string]$OutputPath = (Join-Path $PSScriptRoot "dns_demo.exe")
)

$ErrorActionPreference = "Stop"
$OutputPath = [IO.Path]::GetFullPath($OutputPath)
$cl = "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\MSVC\14.42.34433\bin\Hostx64\x64\cl.exe"
if (-not (Test-Path -LiteralPath $cl -PathType Leaf)) {
    throw "找不到 MSVC cl.exe: $cl"
}

$vsDevCmd = "C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\Tools\VsDevCmd.bat"
if (-not (Test-Path -LiteralPath $vsDevCmd -PathType Leaf)) {
    throw "找不到 Visual Studio 开发环境脚本: $vsDevCmd"
}
$environmentLines = cmd.exe /d /c "call `"$vsDevCmd`" -arch=x64 >nul && set"
foreach ($line in $environmentLines) {
    if ($line -match '^([^=]+)=(.*)$') {
        Set-Item -Path ("Env:" + $matches[1]) -Value $matches[2]
    }
}

$source = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot "dns_demo.c"))
$outputDirectory = Split-Path -Parent $OutputPath
New-Item -ItemType Directory -Path $outputDirectory -Force | Out-Null

& $cl /nologo /W4 /Zi /Od $source /Fe:$OutputPath /link /DEBUG /SUBSYSTEM:CONSOLE /OUT:$OutputPath
if ($LASTEXITCODE -ne 0) {
    throw "DNS Demo 编译失败，退出码: $LASTEXITCODE"
}

Write-Host "DNS Demo 编译完成: $OutputPath"
