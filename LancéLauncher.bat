@echo off
cd /d "%~dp0"

python --version >nul 2>&1
if %errorlevel% neq 0 (
    echo [ERREUR] Python n'est pas installe ou absent du PATH.
    pause
    exit /b 1
)

python "Launcher\main.py"
pause