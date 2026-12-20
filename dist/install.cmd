@echo off
rem Installs OPWSUpscale into the game folder: scripts\OPWSUpscale.asi, and scripts\OPWSUpscale.ini when there is
rem none yet. On an update your settings are kept, and when they differ from the shipped ini of this version, that
rem one is put next to them as scripts\OPWSUpscale.ini.new. No game file is changed. Needs the Ultimate ASI Loader
rem (winmm.dll in the game folder), which the OPWSFix install puts there.
rem Usage: install.cmd ["game folder"]
rem   Without a folder, OPWS.exe is looked for in the current folder, in this script's folder, in the two above it
rem   and in the default Steam library. Started by double-click, the script waits for a key at the end (set
rem   OPWS_NOPAUSE=1 to skip that wait).
setlocal
set "RC=1"

set "GAME=%~1"
if not defined GAME goto :find_game
goto :have_game
:find_game
for %%d in ("%CD%" "%~dp0." "%~dp0.." "%~dp0..\.." "%ProgramFiles(x86)%\Steam\steamapps\common\ONE PIECE WORLD SEEKER") do (
  if not defined GAME if exist "%%~fd\OPWS.exe" set "GAME=%%~fd"
)
if not defined GAME goto :not_found
:have_game
for %%g in ("%GAME%\.") do set "GAME=%%~fg"
if "%GAME:~-1%"=="\" set "GAME=%GAME:~0,-1%"
if not exist "%GAME%\OPWS.exe" goto :no_game

rem the ASI loader loads every .asi in the game folder, and in scripts\ and plugins\ with their subfolders
rem (LoadRecursively=1 by default): a package unpacked into one of them would load its own OPWSUpscale.asi next to
rem the installed one. Walk up from the package folder to check every parent folder.
for %%p in ("%~dp0.") do set "PKG=%%~fp"
if /i "%PKG%"=="%GAME%" goto :pkg_in_game
set "DIR=%PKG%"
:pkg_parent
if /i "%DIR%"=="%GAME%\scripts" goto :pkg_in_game
if /i "%DIR%"=="%GAME%\plugins" goto :pkg_in_game
for %%p in ("%DIR%\..") do set "UP=%%~fp"
if /i "%UP%"=="%DIR%" goto :pkg_checked
set "DIR=%UP%"
goto :pkg_parent
:pkg_checked

rem the .asi of a release package sits next to this script; in the source tree it is in ..\build
set "ASI=%~dp0OPWSUpscale.asi"
if not exist "%ASI%" set "ASI=%~dp0..\build\OPWSUpscale.asi"
if not exist "%ASI%" goto :no_asi
if not exist "%~dp0OPWSUpscale.ini" goto :no_ini
if not exist "%GAME%\winmm.dll" goto :no_loader

if not exist "%GAME%\scripts" mkdir "%GAME%\scripts" || goto :copy_failed
copy /y "%ASI%" "%GAME%\scripts\OPWSUpscale.asi" >nul || goto :copy_failed
if not exist "%GAME%\scripts\OPWSUpscale.ini" (
  copy /y "%~dp0OPWSUpscale.ini" "%GAME%\scripts\OPWSUpscale.ini" >nul || goto :copy_failed
  goto :installed
)
rem keep the user's settings; offer the shipped ones next to them when they differ
fc /b "%~dp0OPWSUpscale.ini" "%GAME%\scripts\OPWSUpscale.ini" >nul 2>&1 && (
  del /q "%GAME%\scripts\OPWSUpscale.ini.new" 2>nul
  goto :installed
)
copy /y "%~dp0OPWSUpscale.ini" "%GAME%\scripts\OPWSUpscale.ini.new" >nul || goto :copy_failed
echo Your scripts\OPWSUpscale.ini was kept. The shipped settings of this version are in scripts\OPWSUpscale.ini.new:
echo compare the two files and copy over what you want.
findstr /b /i /c:"[FSR]" "%GAME%\scripts\OPWSUpscale.ini" >nul 2>&1 && (
  echo Your ini has the old [FSR] section, now called [Upscaler] ^(and its StartWithFsr key StartOn^): its settings
  echo are ignored until you rename them there, or replace the ini with OPWSUpscale.ini.new.
)

:installed
echo OPWSUpscale installed in "%GAME%\scripts".
echo Settings: "%GAME%\scripts\OPWSUpscale.ini"
echo Log:      "%GAME%\scripts\OPWSUpscale.log"
if not exist "%GAME%\dxgi.dll" (
  echo Note: there is no dxgi.dll in the game folder. The upscaler needs OptiScaler, installed separately ^(see
  echo README.txt^); without it the game's TAA stays in use.
)
set "RC=0"
goto :end

:not_found
echo ERROR: OPWS.exe was not found in the current folder, next to this script, in the two folders above it or in
echo the default Steam library.
goto :usage
:no_game
echo ERROR: OPWS.exe was not found in "%GAME%".
:usage
echo Pass the game folder as the first argument, for example:
echo   install.cmd "D:\SteamLibrary\steamapps\common\ONE PIECE WORLD SEEKER"
goto :end

:pkg_in_game
echo ERROR: this package is in "%PKG%", a folder the ASI loader loads plugins from. Its own OPWSUpscale.asi
echo would load next to the installed one.
echo Move all the package files ^(the .cmd scripts, OPWSUpscale.asi, OPWSUpscale.ini, ...^) into a subfolder of
echo their own, for example "%GAME%\OPWSUpscale-package", and run install.cmd from there.
goto :end

:no_asi
echo ERROR: OPWSUpscale.asi was not found next to this script or in ..\build. In the source tree, build it first
echo with build.cmd.
goto :end

:no_ini
echo ERROR: OPWSUpscale.ini was not found next to this script.
goto :end

:no_loader
echo ERROR: the Ultimate ASI Loader - winmm.dll - is not in the game folder. Install OPWSFix first.
goto :end

:copy_failed
echo ERROR: copying into "%GAME%\scripts" failed. Close the game and check that the folder is writable.

:end
if not defined OPWS_NOPAUSE call :pause_if_double_clicked
exit /b %RC%

rem A double click runs "cmd.exe /c script": wait for a key so the messages can be read before the window closes.
rem An interactive console (cmd.exe without /c) keeps its window and does not wait.
:pause_if_double_clicked
setlocal EnableDelayedExpansion
set "CMDLINE=!CMDCMDLINE!"
if /i not "!CMDLINE:/c =!"=="!CMDLINE!" (
  echo.
  pause
)
endlocal
exit /b 0
