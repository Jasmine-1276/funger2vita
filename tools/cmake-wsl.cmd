@echo off
wsl.exe -d archlinux --cd "%~dp0.." -- bash -l tools/cmake-wsl.sh %*
exit /b %errorlevel%
