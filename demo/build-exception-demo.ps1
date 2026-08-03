param(
    [string]$OutputPath = (Join-Path $PSScriptRoot "exception_demo.exe")
)

$ErrorActionPreference = "Stop"
$OutputPath = [IO.Path]::GetFullPath($OutputPath)
$vsDevCmd = "C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\Tools\VsDevCmd.bat"
if (-not (Test-Path -LiteralPath $vsDevCmd -PathType Leaf)) {
    throw "Visual Studio developer script not found: $vsDevCmd"
}
$environmentLines = cmd.exe /d /c "call `"$vsDevCmd`" -arch=x64 >nul && set"
foreach ($line in $environmentLines) {
    if ($line -match '^([^=]+)=(.*)$') {
        Set-Item -Path ("Env:" + $matches[1]) -Value $matches[2]
    }
}
$source = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot "exception_demo.c"))
New-Item -ItemType Directory -Path (Split-Path -Parent $OutputPath) -Force | Out-Null
& cl.exe /nologo /W4 /Zi /Od $source /Fe:$OutputPath /link /DEBUG /SUBSYSTEM:CONSOLE /OUT:$OutputPath
if ($LASTEXITCODE -ne 0) {
    throw "Exception demo compilation failed: $LASTEXITCODE"
}
Write-Host "Exception demo built: $OutputPath"
