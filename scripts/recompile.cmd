@echo off
rem Runs scripts\recompile.ps1 without changing the system execution policy.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0recompile.ps1" %*
exit /b %ERRORLEVEL%
