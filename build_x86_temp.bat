@echo off
call "C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\Tools\VsDevCmd.bat" -arch=x86
if errorlevel 1 exit /b %errorlevel%
ninja -C build-x86 x32dbg-cli.exe
