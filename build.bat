@echo off
rem Compile orbis_emu (double-clic). Options : build.bat -Clang / -Install / -Clean
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0build.ps1" %*
if errorlevel 1 pause
