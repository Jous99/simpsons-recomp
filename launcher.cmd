@echo off
rem No arguments (double-click): the launcher window. With arguments: the console launcher, for example
rem   launcher.cmd -Action BuildRun     (see scripts\launcher.ps1; scripts\launcher.cmd alone shows a text menu)
if "%~1"=="" (
    start "" powershell -NoProfile -ExecutionPolicy Bypass -STA -WindowStyle Hidden -File "%~dp0scripts\launcher-gui.ps1"
    exit /b 0
)
call "%~dp0scripts\launcher.cmd" %*
