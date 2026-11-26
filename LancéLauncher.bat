@echo off
setlocal EnableExtensions EnableDelayedExpansion
chcp 65001 >nul 2>&1
cd /d "%~dp0"
title orbis_emu — PlayStation 4 Emulator Launcher

:: Activation des séquences ANSI sur Windows 10/11
for /f %%A in ('echo prompt $E ^| cmd') do set "ESC=%%A"
set "C_RST=%ESC%[0m"
set "C_CYN=%ESC%[96m"
set "C_MAG=%ESC%[95m"
set "C_GRN=%ESC%[92m"
set "C_YLW=%ESC%[93m"
set "C_RED=%ESC%[91m"
set "C_DIM=%ESC%[90m"
set "C_WHT=%ESC%[97m"

:: Glisser-déposer direct d'un .pkg / eboot.bin / .elf sur le .bat
if not "%~1"=="" (
    if not exist "%~dp0build\orbis_emu.exe" (
        echo %C_RED%[ERREUR]%C_RST% build\orbis_emu.exe introuvable. Compilez d'abord ^(option 3^).
        pause
        exit /b 1
    )
    echo %C_CYN%[ORBIS]%C_RST% Lancement direct : %C_WHT%%~nx1%C_RST%
    "%~dp0build\orbis_emu.exe" "%~1"
    pause
    exit /b %errorlevel%
)

:MENU
cls
echo.
echo   %C_CYN%╔══════════════════════════════════════════════════════════════╗%C_RST%
echo   %C_CYN%║%C_RST%   %C_MAG%██████╗ ██████╗ ██████╗ ██╗███████╗    ███████╗███╗   ███╗%C_CYN%║%C_RST%
echo   %C_CYN%║%C_RST%   %C_MAG%██╔═══██╗██╔══██╗██╔══██╗██║██╔════╝    ██╔════╝████╗ ████║%C_CYN%║%C_RST%
echo   %C_CYN%║%C_RST%   %C_MAG%██║   ██║██████╔╝██████╔╝██║███████╗    █████╗  ██╔████╔██║%C_CYN%║%C_RST%
echo   %C_CYN%║%C_RST%   %C_MAG%██║   ██║██╔══██╗██╔══██╗██║╚════██║    ██╔══╝  ██║╚██╔╝██║%C_CYN%║%C_RST%
echo   %C_CYN%║%C_RST%   %C_MAG%╚██████╔╝██║  ██║██████╔╝██║███████║    ███████╗██║ ╚═╝ ██║%C_CYN%║%C_RST%
echo   %C_CYN%║%C_RST%   %C_MAG% ╚═════╝ ╚═╝  ╚═╝╚═════╝ ╚═╝╚══════╝    ╚══════╝╚═╝     ╚═╝%C_CYN%║%C_RST%
echo   %C_CYN%╠══════════════════════════════════════════════════════════════╣%C_RST%
echo   %C_CYN%║%C_RST%  %C_WHT%PS4 HLE Emulator%C_RST% %C_DIM%• Direct3D 11 • GCN VM • Support .PKG%C_RST%   %C_CYN%║%C_RST%
echo   %C_CYN%╚══════════════════════════════════════════════════════════════╝%C_RST%
echo.

if exist "%~dp0build\orbis_emu.exe" (
    echo   %C_GRN%●%C_RST% Emulateur : %C_WHT%build\orbis_emu.exe pret%C_RST%
) else (
    echo   %C_YLW%●%C_RST% Emulateur : %C_YLW%non compile ^(choisissez 3 pour compiler^)%C_RST%
)
echo.
echo   %C_CYN%[1]%C_RST% Lancer l'interface graphique %C_DIM%(Launcher\main.py)%C_RST%
echo   %C_CYN%[2]%C_RST% Lancer un jeu directement %C_DIM%(.pkg / eboot.bin / .elf)%C_RST%
echo   %C_CYN%[3]%C_RST% Compiler / Mettre a jour %C_DIM%(cmake --build build)%C_RST%
echo   %C_CYN%[4]%C_RST% Quitter
echo.
set "CHOICE="
set /p "CHOICE=  %C_MAG%❯%C_RST% Choix [1-4] : "

if "%CHOICE%"=="1" goto GUI
if "%CHOICE%"=="2" goto DIRECT
if "%CHOICE%"=="3" goto BUILD
if "%CHOICE%"=="4" exit /b 0
goto MENU

:GUI
python --version >nul 2>&1
if errorlevel 1 (
    echo.
    echo   %C_RED%[ERREUR]%C_RST% Python n'est pas installe ou absent du PATH.
    pause
    goto MENU
)
echo.
echo   %C_CYN%[ORBIS]%C_RST% Demarrage du Launcher GUI...
python "Launcher\main.py"
pause
goto MENU

:DIRECT
echo.
set "ROM_PATH="
set /p "ROM_PATH=  %C_MAG%❯%C_RST% Glissez-deposez un .pkg ou eboot.bin : "
set "ROM_PATH=%ROM_PATH:"=%"
if "%ROM_PATH%"=="" goto MENU
if not exist "%ROM_PATH%" (
    echo   %C_RED%[ERREUR]%C_RST% Fichier introuvable : "%ROM_PATH%"
    pause
    goto MENU
)
if not exist "%~dp0build\orbis_emu.exe" (
    echo   %C_RED%[ERREUR]%C_RST% build\orbis_emu.exe introuvable. Compilez d'abord ^(option 3^).
    pause
    goto MENU
)
echo.
echo   %C_GRN%[ORBIS]%C_RST% Lancement de "%ROM_PATH%"...
"%~dp0build\orbis_emu.exe" "%ROM_PATH%"
echo.
pause
goto MENU

:BUILD
echo.
echo   %C_CYN%[BUILD]%C_RST% Compilation en cours...
if not exist "%~dp0build\CMakeCache.txt" (
    cmake -B build -G "MinGW Makefiles"
)
cmake --build build -j
if errorlevel 1 (
    echo   %C_RED%[ERREUR]%C_RST% La compilation a echoue.
) else (
    echo   %C_GRN%[OK]%C_RST% build\orbis_emu.exe compile avec succes !
)
echo.
pause
goto MENU
