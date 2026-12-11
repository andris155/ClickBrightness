@echo off
setlocal
cd /d "%~dp0"
call "%~dp0build-installer.bat" arm64 %*
exit /b %ERRORLEVEL%
