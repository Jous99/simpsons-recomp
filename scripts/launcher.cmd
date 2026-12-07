@echo off
rem Runs scripts\launcher.ps1 (build and run menu) without changing the system execution policy.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0launcher.ps1" %*
exit /b %ERRORLEVEL%
