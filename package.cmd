@echo off
rem Builds the release package: build\package\OPWSUpscale-<version>\ and build\package\OPWSUpscale-<version>.zip.
rem Runs build.cmd first (configure, build, tests) and stops if it fails. The version comes from
rem src\upscale\version.h (OPWSU_VERSION_STR). Set OPWS_GAME_EXE to include the signature test (see build.cmd).
setlocal
set "ROOT=%~dp0."
for %%r in ("%ROOT%") do set "ROOT=%%~fr"

set "VERSION="
for /f "tokens=3" %%v in ('findstr /b /c:"#define OPWSU_VERSION_STR " "%ROOT%\src\upscale\version.h"') do set "VERSION=%%~v"
if not defined VERSION (
  echo ERROR: OPWSU_VERSION_STR was not found in src\upscale\version.h.
  exit /b 1
)

call "%ROOT%\build.cmd" || goto :build_failed
if not exist "%ROOT%\build\OPWSUpscale.asi" goto :build_failed

set "NAME=OPWSUpscale-%VERSION%"
set "OUT=%ROOT%\build\package"
set "PKG=%OUT%\%NAME%"
set "ZIP=%OUT%\%NAME%.zip"
if exist "%PKG%" rmdir /s /q "%PKG%" || goto :failed
if exist "%ZIP%" del /q "%ZIP%" || goto :failed
mkdir "%PKG%" || goto :failed

copy /y "%ROOT%\build\OPWSUpscale.asi" "%PKG%\" >nul || goto :failed
for %%f in (OPWSUpscale.ini install.cmd uninstall.cmd README.txt) do (
  copy /y "%ROOT%\dist\%%f" "%PKG%\" >nul || goto :failed
)
for %%f in (LICENSE THIRD_PARTY.md) do (
  copy /y "%ROOT%\%%f" "%PKG%\" >nul || goto :failed
)

rem The zip is written by the tar.exe of Windows 10 and later (bsdtar), which stores the entry names with '/' as the
rem zip format requires (Compress-Archive of Windows PowerShell 5.1 writes '\'). The full path avoids a GNU tar on PATH.
set "TAR=%SystemRoot%\System32\tar.exe"
if not exist "%TAR%" (
  echo ERROR: "%TAR%" was not found ^(it ships with Windows 10 1803 and later^).
  goto :failed
)
"%TAR%" -a -c -f "%ZIP%" -C "%OUT%" "%NAME%" || goto :failed

rem The paths reach PowerShell through the environment, so any character in them is safe. PSModulePath is cleared
rem so that Windows PowerShell uses its own modules even when started from a PowerShell 7 console.
set "PSModulePath="
set "OPWS_PKG=%PKG%"
set "OPWS_ZIP=%ZIP%"
powershell -NoProfile -ExecutionPolicy Bypass -Command ^
  "$ErrorActionPreference = 'Stop'; Get-ChildItem -LiteralPath $env:OPWS_PKG | Format-Table -AutoSize Length, Name | Out-String | Write-Host; $f = [IO.File]::OpenRead($env:OPWS_ZIP); try { $h = [BitConverter]::ToString([Security.Cryptography.SHA256]::Create().ComputeHash($f)) -replace '-', '' } finally { $f.Dispose() }; Write-Host ('SHA-256 ' + $h + '  ' + (Split-Path -Leaf $env:OPWS_ZIP))" || goto :failed

echo Package: "%PKG%"
echo Zip:     "%ZIP%"
endlocal
exit /b 0

:build_failed
echo ERROR: build.cmd failed - no package was made.
exit /b 1

:failed
echo ERROR: making the package in "%OUT%" failed.
exit /b 1
