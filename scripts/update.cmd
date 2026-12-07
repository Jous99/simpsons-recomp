@echo off
rem Runs scripts\update.ps1 without changing the system execution policy (-Check: is there an update?).
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0update.ps1" %*
exit /b %ERRORLEVEL%
