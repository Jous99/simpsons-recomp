@echo off
rem Runs scripts\android.ps1 without changing the system execution policy.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0android.ps1" %*
exit /b %ERRORLEVEL%
