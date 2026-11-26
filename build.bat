@echo off
cd /d "%~dp0"

echo [1/2] Configuration CMake...
if not exist "build" (
    cmake -B "build" -S "."
)

echo [2/2] Compilation du projet...
cmake --build "build" --config Release --parallel

if %errorlevel% neq 0 (
    echo.
    echo [ERREUR] La compilation a echoue.
) else (
    echo.
    echo [SUCCES] Compilation terminee !
)
pause