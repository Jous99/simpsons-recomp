<#
.SYNOPSIS
    Builds the Android app (an APK for arm64, such as the AYN Thor) and puts it and the game on the device.

.DESCRIPTION
    Needs the Windows build first (scripts\build.cmd -Generated): it uses the generated code and spu-recomp
    from there. Needs the Android SDK with the NDK, build-tools and platform 36, and a JDK 17 (for keytool and
    apksigner). By default they are looked for in %USERPROFILE%\Android\sdk and %USERPROFILE%\Android\jdk17, or
    in ANDROID_HOME and JAVA_HOME.

    -Action Build      shaderc for arm64 (once), libsimpsons.so, then build\android\simpsons-recomp.apk
    -Action Install    installs the APK on the device connected over USB (USB debugging on)
    -Action PushGame   copies game\<folder> (the one holding PS3_GAME) to the app's folder on the device
    -Action Log        copies the game's log.txt from the device to build\android\log.txt

    The APK holds the recompiled game: it is for your own device. Never share it.

.EXAMPLE
    .\scripts\android.cmd
    .\scripts\android.cmd -Action Install
    .\scripts\android.cmd -Action PushGame
#>
[CmdletBinding()]
param(
    [ValidateSet("Build", "Install", "PushGame", "Log")]
    [string]$Action = "Build",
    [string]$Sdk = "",
    [string]$Jdk = "",
    [string]$GeneratedDir = "generated",
    [string]$Game = "",
    [int]$Jobs = 8
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
$Package = "space.joustech.simpsonsrecomp"
$Out = Join-Path $Root "build\android"
$Apk = Join-Path $Out "simpsons-recomp.apk"

function Invoke-Step([string]$Title, [scriptblock]$Step) {
    Write-Host "==> $Title" -ForegroundColor Cyan
    & $Step
    if ($LASTEXITCODE -ne 0) { throw "$Title failed (exit code $LASTEXITCODE)" }
}

if (-not $Sdk) { $Sdk = if ($env:ANDROID_HOME) { $env:ANDROID_HOME } else { Join-Path $env:USERPROFILE "Android\sdk" } }
if (-not $Jdk) { $Jdk = if ($env:JAVA_HOME) { $env:JAVA_HOME } else { Join-Path $env:USERPROFILE "Android\jdk17" } }
if (-not (Test-Path $Sdk)) { throw "Android SDK not found in $Sdk (pass -Sdk)" }
$env:JAVA_HOME = $Jdk
$adb = Join-Path $Sdk "platform-tools\adb.exe"

if ($Action -eq "Install") {
    if (-not (Test-Path $Apk)) { throw "$Apk not found: run .\scripts\android.cmd first" }
    Invoke-Step "Installing on the device" { & $adb install -r $Apk }
    return
}
if ($Action -eq "PushGame") {
    if (-not $Game) { $Game = Get-ChildItem (Join-Path $Root "game") -Directory | Where-Object { Test-Path (Join-Path $_.FullName "PS3_GAME") } | Select-Object -First 1 -ExpandProperty FullName }
    if (-not $Game -or -not (Test-Path (Join-Path $Game "PS3_GAME"))) { throw "no game folder holding PS3_GAME (pass -Game)" }
    $files = "/sdcard/Android/data/$Package/files"
    # The app makes its own folder on its first start: a folder made by adb is not the app's, and Android refuses
    # adb push into folders below it ("secure_mkdirs failed"). So start it once, then stream the files with tar.
    Invoke-Step "Starting the app once (it makes its folder)" { & $adb shell monkey -p $Package -c android.intent.category.LAUNCHER 1 | Out-Null }
    Start-Sleep 4
    Invoke-Step "Stopping it" { & $adb shell am force-stop $Package }
    Invoke-Step "Making $files/game" { & $adb shell mkdir -p "$files/game" }
    Write-Host "==> Copying $Game to the device (several GB: about 10 minutes)" -ForegroundColor Cyan
    cmd /c "tar -cf - -C `"$Game`" PS3_GAME | `"$adb`" exec-in `"tar -xf - -C $files/game`""
    if ($LASTEXITCODE -ne 0) { throw "Copying the game failed (exit code $LASTEXITCODE)" }
    return
}
if ($Action -eq "Log") {
    Invoke-Step "Copying log.txt" { & $adb pull "/sdcard/Android/data/$Package/files/log.txt" (Join-Path $Out "log.txt") }
    return
}

# --- Build ---------------------------------------------------------------------------------------------
$ndk = Get-ChildItem (Join-Path $Sdk "ndk") -Directory -ErrorAction SilentlyContinue | Sort-Object { [version]$_.Name } | Select-Object -Last 1 -ExpandProperty FullName
if (-not $ndk) { throw "no NDK in $Sdk\ndk" }
$buildTools = Get-ChildItem (Join-Path $Sdk "build-tools") -Directory | Sort-Object { [version]$_.Name } | Select-Object -Last 1 -ExpandProperty FullName
$platform = Join-Path $Sdk "platforms\android-36\android.jar"
if (-not (Test-Path $platform)) { throw "platforms\android-36 is not installed in $Sdk" }
$spuRecomp = Join-Path $Root "build\Release\recompiler\spu-recomp.exe"
if (-not (Test-Path $spuRecomp)) { throw "$spuRecomp not found: run .\scripts\build.cmd -Generated first" }
$gen = Resolve-Path (Join-Path $Root $GeneratedDir) -ErrorAction SilentlyContinue
if (-not $gen) { throw "$GeneratedDir not found: run .\scripts\recompile.cmd first" }
foreach ($tool in "cmake", "ninja", "python") {
    if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) { throw "$tool not found in PATH" }
}
New-Item -ItemType Directory -Force $Out | Out-Null

# shaderc (the shader compiler the renderer uses) from the NDK's sources, once: about 10 minutes.
$shaderc = Join-Path $Root "build\android-shaderc"
$shadercLibs = "shaderc", "shaderc_util", "glslang", "HLSL", "OGLCompiler", "OSDependent", "SPIRV", "SPIRV-Tools-opt", "SPIRV-Tools" |
    ForEach-Object { Join-Path $shaderc "obj\local\arm64-v8a\lib$_.a" }
if (-not (Test-Path $shadercLibs[0]) -or -not (Test-Path $shadercLibs[-1])) {
    if (-not (Test-Path $shaderc)) { Copy-Item -Recurse (Join-Path $ndk "sources\third_party\shaderc") $shaderc }
    Push-Location $shaderc
    try {
        Invoke-Step "Building shaderc for arm64" {
            & (Join-Path $ndk "ndk-build.cmd") NDK_PROJECT_PATH=. APP_BUILD_SCRIPT=Android.mk APP_STL=c++_static `
                APP_ABI=arm64-v8a APP_PLATFORM=android-29 "APP_MODULES=shaderc shaderc_util glslang HLSL OGLCompiler OSDependent SPIRV SPIRV-Tools-opt SPIRV-Tools" -j $Jobs
        }
    } finally { Pop-Location }
}

$fwd = { param($p) $p -replace '\\', '/' }
$cmakeArgs = @("-S", $Root, "-B", $Out, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
               "-DCMAKE_TOOLCHAIN_FILE=$(& $fwd (Join-Path $ndk 'build\cmake\android.toolchain.cmake'))",
               "-DANDROID_ABI=arm64-v8a", "-DANDROID_PLATFORM=android-29", "-DANDROID_STL=c++_static",
               "-DSIMPSONS_GENERATED_DIR=$(& $fwd $gen.Path)",
               "-DSIMPSONS_HOST_SPU_RECOMP=$(& $fwd $spuRecomp)",
               "-DSIMPSONS_ANDROID_SHADERC_LIBS=$(($shadercLibs | ForEach-Object { & $fwd $_ }) -join ';')",
               "-DSIMPSONS_ANDROID_SHADERC_INCLUDE=$(& $fwd (Join-Path $ndk 'sources\third_party\shaderc\libshaderc\include'))")
Invoke-Step "Configuring (Android arm64)" { cmake @cmakeArgs }
Invoke-Step "Building libsimpsons.so (the generated code takes a while)" { cmake --build $Out --target simpsons --parallel $Jobs }

# --- Package -------------------------------------------------------------------------------------------
$llvm = Get-ChildItem (Join-Path $ndk "toolchains\llvm\prebuilt") -Directory | Select-Object -First 1 -ExpandProperty FullName
$lib = Join-Path $Out "apk\lib\arm64-v8a\libsimpsons.so"
New-Item -ItemType Directory -Force (Split-Path $lib) | Out-Null
Invoke-Step "Stripping debug information" { & (Join-Path $llvm "bin\llvm-strip.exe") --strip-debug -o $lib (Join-Path $Out "libsimpsons.so") }
$unsigned = Join-Path $Out "unsigned.apk"
$res = Join-Path $Out "res.zip"
Invoke-Step "Compiling the icon" { & (Join-Path $buildTools "aapt2.exe") compile --dir (Join-Path $Root "android\res") -o $res }
Invoke-Step "Packaging the manifest and the icon" {
    & (Join-Path $buildTools "aapt2.exe") link -o $unsigned --manifest (Join-Path $Root "android\AndroidManifest.xml") -I $platform $res
}
Invoke-Step "Adding the library" {
    python -c "import sys, zipfile; z = zipfile.ZipFile(sys.argv[1], 'a', zipfile.ZIP_DEFLATED); z.write(sys.argv[2], 'lib/arm64-v8a/libsimpsons.so'); z.close()" $unsigned $lib
}
$aligned = Join-Path $Out "aligned.apk"
Invoke-Step "Aligning" { & (Join-Path $buildTools "zipalign.exe") -f -p 4 $unsigned $aligned }

# A signing key of this PC's own, made once and kept in data\android (never committed).
$keyDir = Join-Path $Root "data\android"
$keystore = Join-Path $keyDir "debug.keystore"
if (-not (Test-Path $keystore)) {
    New-Item -ItemType Directory -Force $keyDir | Out-Null
    Invoke-Step "Making a signing key" {
        & (Join-Path $Jdk "bin\keytool.exe") -genkeypair -keystore $keystore -storepass android -keypass android `
            -alias simpsons -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=simpsons-recomp local build" -noprompt
    }
}
Invoke-Step "Signing" {
    & (Join-Path $buildTools "apksigner.bat") sign --ks $keystore --ks-pass pass:android --ks-key-alias simpsons --out $Apk $aligned
}
Remove-Item $unsigned, $aligned -ErrorAction SilentlyContinue
$size = [math]::Round((Get-Item $Apk).Length / 1MB)
Write-Host "Done: $Apk ($size MB). Next: .\scripts\android.cmd -Action Install, then -Action PushGame." -ForegroundColor Green
