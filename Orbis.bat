@echo off
rem Lance l'interface d'Orbis Emu
where pythonw >nul 2>nul && (start "" pythonw "%~dp0Launcher\main.py" & exit /b)
where python >nul 2>nul && (start "" python "%~dp0Launcher\main.py" & exit /b)
echo Python 3 est requis pour l'interface : https://www.python.org/downloads/
pause
