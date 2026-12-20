@echo off
rem Configure + build (Release) + run offline tests, using VS 2022 Build Tools.
rem The signature test reads the game's exe: set OPWS_GAME_EXE first, for example
rem   set "OPWS_GAME_EXE=<game folder>\OPWS.exe"
rem Without it (and with no path kept from an earlier configure) that test is reported as skipped.
setlocal
for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do set VSDIR=%%i
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if defined OPWS_GAME_EXE goto :configure_with_exe
cmake -S "%~dp0." -B "%~dp0build" -G Ninja -DCMAKE_BUILD_TYPE=Release || exit /b 1
goto :build
:configure_with_exe
cmake -S "%~dp0." -B "%~dp0build" -G Ninja -DCMAKE_BUILD_TYPE=Release "-DOPWS_GAME_EXE:FILEPATH=%OPWS_GAME_EXE%" || exit /b 1
:build
cmake --build "%~dp0build" || exit /b 1
ctest --test-dir "%~dp0build" --output-on-failure || exit /b 1
endlocal
