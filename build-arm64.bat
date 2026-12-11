@echo off
setlocal
cd /d "%~dp0"
call "%~dp0build.bat" Release ARM64 %*
exit /b %ERRORLEVEL%
