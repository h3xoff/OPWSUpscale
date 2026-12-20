@echo off
rem Removes OPWSUpscale from the game folder: scripts\OPWSUpscale.asi, its log and scripts\OPWSUpscale.ini.new. Your
rem settings (scripts\OPWSUpscale.ini) are kept, so a later install finds them again. OPWSFix, the Ultimate ASI Loader
rem and OptiScaler are not touched: to remove both mods, uninstall OPWSUpscale first and then OPWSFix, whose
rem uninstall.cmd also removes the loader once no ASI plugin is left.
rem Usage: uninstall.cmd ["game folder"]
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

del /q "%GAME%\scripts\OPWSUpscale.asi" 2>nul
if exist "%GAME%\scripts\OPWSUpscale.asi" goto :in_use
for %%f in (OPWSUpscale.log OPWSUpscale.ini.new) do del /q "%GAME%\scripts\%%f" 2>nul
echo OPWSUpscale removed from "%GAME%".
if exist "%GAME%\scripts\OPWSUpscale.ini" echo Your settings were kept: "%GAME%\scripts\OPWSUpscale.ini" - delete it by hand if you no longer need it.
set "RC=0"
rem a package unpacked into the game folder, or into scripts\ or plugins\ or one of their subfolders (the ASI loader
rem searches those recursively), leaves a copy the loader still loads. scripts\OPWSUpscale.asi is deleted above.
set "LEFT="
if exist "%GAME%\OPWSUpscale.asi" call :report_left "%GAME%\OPWSUpscale.asi"
call :find_left "%GAME%\scripts"
call :find_left "%GAME%\plugins"
if defined LEFT (
  echo It is probably an unpacked release package: delete that OPWSUpscale.asi by hand ^(keep release packages in
  echo a subfolder of their own^).
)

if not exist "%GAME%\winmm.dll" goto :end
set "OTHER="
for %%f in ("%GAME%\*.asi") do set "OTHER=1"
call :any_asi "%GAME%\scripts"
call :any_asi "%GAME%\plugins"
if defined OTHER goto :end
echo winmm.dll ^(the Ultimate ASI Loader^) is still in the game folder and no ASI plugin is left. If OPWSFix
echo installed it, run OPWSFix's uninstall.cmd again to remove it.
goto :end

:not_found
echo ERROR: OPWS.exe was not found in the current folder, next to this script, in the two folders above it or in
echo the default Steam library.
goto :usage
:no_game
echo ERROR: OPWS.exe was not found in "%GAME%".
:usage
echo Pass the game folder as the first argument, for example:
echo   uninstall.cmd "D:\SteamLibrary\steamapps\common\ONE PIECE WORLD SEEKER"
goto :end

:in_use
echo ERROR: OPWSUpscale.asi could not be deleted. Close the game and run this script again.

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

:report_left
if not defined LEFT echo WARNING: the ASI loader still loads OPWSUpscale from:
set "LEFT=1"
echo   %~1
exit /b 0

:find_left
if not exist "%~1\" exit /b 0
for /r "%~1" %%f in (OPWSUpscale.asi) do if exist "%%~f" call :report_left "%%~f"
exit /b 0

:any_asi
if not exist "%~1\" exit /b 0
for /r "%~1" %%f in (*.asi) do set "OTHER=1"
exit /b 0
