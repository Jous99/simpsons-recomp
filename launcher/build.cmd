@echo off
rem Builds SimpsonsLauncher.exe with the C# compiler of the .NET Framework 4, which ships with Windows (nothing to
rem install), and puts it in the repository root. scripts\build.ps1 runs this with every build of the tools.
setlocal
set "FW=%WINDIR%\Microsoft.NET\Framework64\v4.0.30319"
set "CSC=%FW%\csc.exe"
for %%I in ("%~dp0..") do set "ROOT=%%~fI"
set "OUT=%ROOT%\build\launcher"
if not exist "%CSC%" (
    echo The .NET Framework 4 C# compiler was not found: %CSC%
    exit /b 1
)
if not exist "%OUT%" mkdir "%OUT%"
"%CSC%" /nologo /target:winexe /optimize+ /out:"%OUT%\SimpsonsLauncher.exe" ^
    /win32manifest:"%~dp0app.manifest" /win32icon:"%~dp0SimpsonsLauncher.ico" ^
    /resource:"%~dp0Launcher.xaml",Launcher.xaml ^
    /r:"%FW%\WPF\PresentationFramework.dll" /r:"%FW%\WPF\PresentationCore.dll" /r:"%FW%\WPF\WindowsBase.dll" ^
    /r:"%FW%\System.Xaml.dll" /r:"%FW%\System.Web.Extensions.dll" /r:"%FW%\System.Windows.Forms.dll" ^
    /r:"%FW%\System.Xml.dll" /r:"%FW%\System.Drawing.dll" ^
    "%~dp0SimpsonsLauncher.cs"
if errorlevel 1 exit /b 1
rem A running launcher cannot be overwritten, but it can be renamed: the new one starts it again, and deletes the .old.
if exist "%ROOT%\SimpsonsLauncher.exe" (
    del "%ROOT%\SimpsonsLauncher.exe.old" >nul 2>&1
    ren "%ROOT%\SimpsonsLauncher.exe" SimpsonsLauncher.exe.old
    if errorlevel 1 exit /b 1
)
copy /y "%OUT%\SimpsonsLauncher.exe" "%ROOT%\SimpsonsLauncher.exe" >nul
if errorlevel 1 exit /b 1
del "%ROOT%\SimpsonsLauncher.exe.old" >nul 2>&1
echo Built SimpsonsLauncher.exe
