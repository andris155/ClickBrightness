@echo off
setlocal
cd /d "%~dp0"
call "%~dp0build-portable.bat" arm64 %*
exit /b %ERRORLEVEL%
