@echo off
rem BUILD_ME.bat: drag a Melee 1.02 (GALE01, US) ISO onto this file to build MACE00001.pkg.
rem The ISO can be clean or ACE-patched (m-ex). Double-click to rebuild with the
rem existing orig\GALE01 extraction. Needs Docker Desktop and Git for Windows (Git Bash).
setlocal
set "ROOT=%~dp0"
set "SH="

rem Prefer the Git for Windows shell.
if exist "%ProgramFiles%\Git\bin\sh.exe" set "SH=%ProgramFiles%\Git\bin\sh.exe"
if not defined SH if exist "%ProgramFiles(x86)%\Git\bin\sh.exe" set "SH=%ProgramFiles(x86)%\Git\bin\sh.exe"
if not defined SH if exist "%LOCALAPPDATA%\Programs\Git\bin\sh.exe" set "SH=%LOCALAPPDATA%\Programs\Git\bin\sh.exe"
if not defined SH (
    for /f "delims=" %%i in ('where sh 2^>nul') do if not defined SH set "SH=%%i"
)
if not defined SH (
    echo Git for Windows is missing. Install it from https://git-scm.com/download/win
    pause
    exit /b 1
)

set "MSYS_NO_PATHCONV=1"
set "MSYS2_ARG_CONV_EXCL=*"
if "%~1"=="" (
    "%SH%" "%ROOT%BUILD_ME.sh"
) else (
    "%SH%" "%ROOT%BUILD_ME.sh" "%~1"
)
if errorlevel 1 (
    echo.
    echo BUILD_ME failed. Read the messages above.
    pause
    exit /b 1
)
echo.
echo Done. Install ps3\build\ppu\game\MACE00001.pkg with the PS3 Package Manager.
echo Copy the disc image or the orig\GALE01 folder to /dev_hdd0/game/MACE00001/USRDIR/games/.
pause
