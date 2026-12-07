@echo off
rem The launcher window is SimpsonsLauncher.exe: double-click it. This file is for a fresh git clone, where it is not
rem built yet: with no arguments, it builds it (launcher\build.cmd, a few seconds, nothing to install) and opens it.
rem With arguments: the console launcher, for example
rem   launcher.cmd -Action BuildRun     (see scripts\launcher.ps1; scripts\launcher.cmd alone shows a text menu)
if "%~1"=="" (
    if not exist "%~dp0SimpsonsLauncher.exe" (
        call "%~dp0launcher\build.cmd"
        if errorlevel 1 pause & exit /b 1
    )
    start "" "%~dp0SimpsonsLauncher.exe"
    exit /b 0
)
call "%~dp0scripts\launcher.cmd" %*
