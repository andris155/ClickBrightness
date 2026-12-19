@echo off
setlocal enabledelayedexpansion

echo ===================================================
echo Building ClickBrightness MSI Installer (WiX v5)
echo ===================================================
echo.

cd /d "%~dp0"

:: Target architecture (x64, ARM64, or all)
set "ARCH=x64"
set "NO_PAUSE=0"
set "VERSION="
set "BUILD_ERR=0"

:parse_args
if "%~1"=="" goto done_args
if /i "%~1"=="arm64" (
    set "ARCH=arm64"
) else if /i "%~1"=="x64" (
    set "ARCH=x64"
) else if /i "%~1"=="all" (
    set "ARCH=all"
) else if /i "%~1"=="--no-pause" (
    set "NO_PAUSE=1"
) else if /i "%~1"=="-h" (
    goto show_help
) else if /i "%~1"=="--help" (
    goto show_help
) else (
    echo [ERROR] Unknown argument: %~1
    echo Run "build-installer.bat --help" for usage.
    if "%NO_PAUSE%"=="0" pause
    exit /b 1
)
shift
goto parse_args

:show_help
echo Usage: build-installer.bat [x64^|arm64^|all] [Options]
echo.
echo Options:
echo   --no-pause      Do not pause at script completion
echo   -h, --help      Display this help message
exit /b 0

:done_args

:: Read version (major.minor.patch) from VERSION file
if not exist "%~dp0VERSION" (
    echo [ERROR] VERSION file not found at "%~dp0VERSION".
    if "%NO_PAUSE%"=="0" pause
    exit /b 1
)
set /p VERSION=<"%~dp0VERSION"
for /f "tokens=1" %%v in ("%VERSION%") do set "VERSION=%%v"
if "%VERSION%"=="" (
    echo [ERROR] VERSION file is empty.
    if "%NO_PAUSE%"=="0" pause
    exit /b 1
)

:: Check if WiX is installed
where wix >nul 2>&1
if %ERRORLEVEL% neq 0 (
    echo [INFO] WiX CLI tool not found. Installing WiX v5.0.2 via dotnet tool...
    dotnet tool install --global wix --version 5.0.2
    if %ERRORLEVEL% neq 0 (
        echo [ERROR] Failed to install WiX toolset. Please ensure .NET SDK is installed.
        if "%NO_PAUSE%"=="0" pause
        exit /b 1
    )
)

:: Ensure extensions are present (only install if missing)
wix extension list -g 2>nul | findstr /i "WixToolset.UI.wixext" >nul
if %ERRORLEVEL% neq 0 (
    echo Installing WixToolset.UI.wixext...
    wix extension add WixToolset.UI.wixext/5.0.2 -g
    if !ERRORLEVEL! neq 0 exit /b !ERRORLEVEL!
)
wix extension list -g 2>nul | findstr /i "WixToolset.Util.wixext" >nul
if %ERRORLEVEL% neq 0 (
    echo Installing WixToolset.Util.wixext...
    wix extension add WixToolset.Util.wixext/5.0.2 -g
    if !ERRORLEVEL! neq 0 exit /b !ERRORLEVEL!
)

:: Build requested architecture
if /i "%ARCH%"=="all" (
    call :build_msi x64
    if !ERRORLEVEL! neq 0 set "BUILD_ERR=!ERRORLEVEL!"
    call :build_msi ARM64
    if !ERRORLEVEL! neq 0 set "BUILD_ERR=!ERRORLEVEL!"
    goto done
) else if /i "%ARCH%"=="arm64" (
    call :build_msi ARM64
    if !ERRORLEVEL! neq 0 set "BUILD_ERR=!ERRORLEVEL!"
    goto done
) else (
    call :build_msi x64
    if !ERRORLEVEL! neq 0 set "BUILD_ERR=!ERRORLEVEL!"
    goto done
)

:build_msi
set "TARGET_ARCH=%~1"
set "LOWER_ARCH=%TARGET_ARCH%"
if /i "%TARGET_ARCH%"=="arm64" set "LOWER_ARCH=arm64"

set "SOURCE_DIR=%~dp0bin\%TARGET_ARCH%\Release"
set "OUTPUT_MSI=%~dp0bin\ClickBrightness-%VERSION%-%LOWER_ARCH%.msi"

echo.
echo ---------------------------------------------------
echo Building %TARGET_ARCH% MSI Installer...
echo Source Directory: "%SOURCE_DIR%"
echo Output MSI      : "%OUTPUT_MSI%"
echo ---------------------------------------------------

:: Ensure binary is up-to-date via incremental build before packaging
echo Building %TARGET_ARCH% project with build.bat...
call "%~dp0build.bat" Release %TARGET_ARCH% --no-pause
if %ERRORLEVEL% neq 0 (
    echo [ERROR] %TARGET_ARCH% build failed. Cannot create %TARGET_ARCH% installer.
    exit /b %ERRORLEVEL%
)
if not exist "%SOURCE_DIR%\ClickBrightness.exe" (
    echo [ERROR] Binary "%SOURCE_DIR%\ClickBrightness.exe" is missing. Cannot create %TARGET_ARCH% installer.
    exit /b 1
)

wix build "%~dp0installer\Package.wxs" ^
    -arch %LOWER_ARCH% ^
    -ext WixToolset.UI.wixext ^
    -ext WixToolset.Util.wixext ^
    -d ProjectDir="%~dp0." ^
    -d SourceDir="%SOURCE_DIR%" ^
    -d Version="%VERSION%" ^
    -o "%OUTPUT_MSI%"

if %ERRORLEVEL% equ 0 (
    echo [SUCCESS] Successfully generated: "%OUTPUT_MSI%"
) else (
    echo [ERROR] WiX build failed for %TARGET_ARCH% with exit code %ERRORLEVEL%.
)
exit /b %ERRORLEVEL%

:done
echo.
echo ===================================================
if %BUILD_ERR% equ 0 (
    echo Installer build process completed!
) else (
    echo [ERROR] Installer build completed with errors ^(exit code %BUILD_ERR%^).
)
echo ===================================================
if "%NO_PAUSE%"=="0" pause
endlocal & exit /b %BUILD_ERR%
