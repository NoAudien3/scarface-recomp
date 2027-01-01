@echo off
title Scarface for the PS5
rem Double-click this. It does everything in Ubuntu: see ps5/all.sh in the repository below
set "WSL_UTF8=1"
wsl.exe -e true >nul 2>nul
if errorlevel 1 (
    echo Ubuntu is not installed yet. Right-click the Start button, open Terminal as administrator and run:
    echo.
    echo     wsl --install -d Ubuntu-24.04
    echo.
    echo Restart the PC, open Ubuntu once to choose a name and password, then double-click this file again.
    pause
    exit /b 1
)
wsl.exe -e bash -lc "command -v curl >/dev/null || { sudo apt-get update -q && sudo apt-get install -y -q curl; }; cd ~ && curl -fsSL https://raw.githubusercontent.com/NoAudien3/scarface-recomp/main/ps5/all.sh -o .scarface-all.sh && bash .scarface-all.sh"
echo.
pause
