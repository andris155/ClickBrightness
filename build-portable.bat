@echo off
setlocal enabledelayedexpansion

echo ===================================================
echo Building ClickBrightness Portable ZIP Packages
echo ===================================================
echo.

cd /d "%~dp0"
set "VERSION="
set "ARCH=x64"
set "NO_PAUSE=0"

:parse_args
if "%~1"=="" goto done_args
if /i "%~1"=="arm64" (
    set "ARCH=ARM64"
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
    echo Run "build-portable.bat --help" for usage.
    if "%NO_PAUSE%"=="0" pause
    exit /b 1
)
shift
goto parse_args

:show_help
echo Usage: build-portable.bat [x64^|arm64^|all] [Options]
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

set "CB_VERSION=%VERSION%"
set "CB_ROOT=%~dp0"
set "CB_ARCH=%ARCH%"

powershell -NoProfile -ExecutionPolicy Bypass -Command ^
    "$version = $env:CB_VERSION;" ^
    "$root = $env:CB_ROOT.TrimEnd('\');" ^
    "$bin = Join-Path $root 'bin';" ^
    "$targetArch = $env:CB_ARCH;" ^
    "if ($targetArch -eq 'all') { $archs = @('x64', 'ARM64') } else { $archs = @($targetArch) };" ^
    "$builtCount = 0;" ^
    "foreach ($arch in $archs) {" ^
    "    $src = Join-Path $bin ($arch + '\Release');" ^
    "    if (-not (Test-Path (Join-Path $src 'ClickBrightness.exe'))) {" ^
    "        Write-Host ('[WARNING] Executable not found in: ' + $src + '. Skipping ' + $arch + '.');" ^
    "        continue;" ^
    "    };" ^
    "    $lowerArch = $arch.ToLowerInvariant();" ^
    "    $zipPath = Join-Path $bin ('ClickBrightness-' + $version + '-' + $lowerArch + '-portable.zip');" ^
    "    $staging = Join-Path $bin ('staging-' + $lowerArch);" ^
    "    if (Test-Path $staging) { Remove-Item $staging -Recurse -Force };" ^
    "    New-Item -ItemType Directory -Path $staging | Out-Null;" ^
    "    $excludeExt = @('.pdb', '.lib', '.exp', '.iobj', '.ipdb', '.ilk', '.obj', '.res', '.tlog', '.lastbuildstate', '.zip', '.msi', '.ini', '.log', '.tmp', '.bak');" ^
    "    Get-ChildItem $src -Recurse | Where-Object {" ^
    "        -not $_.PSIsContainer -and" ^
    "        $_.Extension.ToLowerInvariant() -notin $excludeExt -and" ^
    "        $_.FullName -notlike (Join-Path $src 'lang\*')" ^
    "    } | ForEach-Object {" ^
    "        $rel = $_.FullName.Substring($src.Length).TrimStart('\');" ^
    "        $dest = Join-Path $staging $rel;" ^
    "        $destDir = Split-Path $dest -Parent;" ^
    "        if (-not (Test-Path $destDir)) { New-Item -ItemType Directory -Path $destDir -Force | Out-Null };" ^
    "        Copy-Item $_.FullName -Destination $dest -Force;" ^
    "    };" ^
    "    Set-Content -Path (Join-Path $staging 'portable.txt') -Value 'ClickBrightness Portable Mode';" ^
    "    if (Test-Path (Join-Path $root 'LICENSE')) { Copy-Item (Join-Path $root 'LICENSE') -Destination $staging -Force };" ^
    "    if (Test-Path (Join-Path $root 'README.md')) { Copy-Item (Join-Path $root 'README.md') -Destination $staging -Force };" ^
    "    $stagingLang = Join-Path $staging 'lang';" ^
    "    if (-not (Test-Path $stagingLang)) { New-Item -ItemType Directory -Path $stagingLang | Out-Null };" ^
    "    Copy-Item (Join-Path $root 'lang\*') -Destination $stagingLang -Force;" ^
    "    if (Test-Path $zipPath) { Remove-Item $zipPath -Force };" ^
    "    Write-Host ('Compressing ' + $arch + ' portable zip...');" ^
    "    Compress-Archive -Path ($staging + '\*') -DestinationPath $zipPath -CompressionLevel Optimal;" ^
    "    Remove-Item $staging -Recurse -Force;" ^
    "    $builtCount++;" ^
    "    Write-Host ('[SUCCESS] Generated: ' + $zipPath);" ^
    "};" ^
    "if ($builtCount -eq 0) { Write-Error 'No portable packages were created.'; exit 1 }"

set "ZIP_ERR=%ERRORLEVEL%"
echo.
echo ===================================================
if %ZIP_ERR% equ 0 (
    echo Portable ZIP creation completed!
) else (
    echo [ERROR] Portable ZIP creation failed with exit code %ZIP_ERR%.
)
echo ===================================================
if "%NO_PAUSE%"=="0" pause
endlocal & exit /b %ZIP_ERR%
