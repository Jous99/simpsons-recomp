<#
.SYNOPSIS
    Builds ppu-recomp and its tests on Windows with the Clang that ships with Visual Studio.

.DESCRIPTION
    Loads the Visual Studio x64 developer environment, configures build\<Config> with Ninja and Clang (GNU
    driver, MSVC ABI) and builds. With -Generated, also compiles the output of ppu-recomp (generated\ by
    default) into the ppu_generated library. Safe to run again: only what changed is rebuilt.

.EXAMPLE
    .\scripts\build.ps1
    .\scripts\build.ps1 -Tests
    .\scripts\build.ps1 -Generated
#>
[CmdletBinding()]
param(
    [ValidateSet("Release", "RelWithDebInfo", "Debug")]
    [string]$Config = "Release",
    # Run the tests after building.
    [switch]$Tests,
    # Also compile the generated code.
    [switch]$Generated,
    [string]$GeneratedDir = "generated",
    # Build only this target (for example ppu-recomp or ppu_generated).
    [string]$Target,
    # Parallel jobs. Each generated file can take a few GB of memory to compile, so keep this low with -Generated.
    [int]$Jobs = 0
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot

function Invoke-Step([string]$Title, [scriptblock]$Action) {
    Write-Host "==> $Title" -ForegroundColor Cyan
    & $Action
    if ($LASTEXITCODE -ne 0) { throw "$Title failed (exit code $LASTEXITCODE)" }
}

# --- Visual Studio environment -----------------------------------------------------------------
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) { throw "vswhere.exe not found: install Visual Studio with the C++ and Clang components" }
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Llvm.Clang -property installationPath
if (-not $vs) { throw "No Visual Studio installation with the 'C++ Clang tools for Windows' component" }
$vcvars = Join-Path $vs "VC\Auxiliary\Build\vcvars64.bat"
$env:PATH = "$(Split-Path $vswhere);$env:PATH"  # vcvars64.bat calls vswhere itself
cmd /c "`"$vcvars`" >nul 2>nul && set" | ForEach-Object {
    if ($_ -match "^([^=]+)=(.*)$") { [Environment]::SetEnvironmentVariable($Matches[1], $Matches[2]) }
}
$clang = Join-Path $vs "VC\Tools\Llvm\x64\bin\clang++.exe"
foreach ($tool in "cmake", "ninja") {
    if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) { throw "$tool not found in PATH" }
}

# --- Configure and build -------------------------------------------------------------------------
$buildDir = Join-Path $Root "build\$Config"
$cmakeArgs = @("-S", $Root, "-B", $buildDir, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=$Config",
               "-DCMAKE_CXX_COMPILER=$clang")
if ($Generated) {
    $gen = Resolve-Path (Join-Path $Root $GeneratedDir) -ErrorAction SilentlyContinue
    if (-not $gen) { throw "$GeneratedDir not found: run .\scripts\recompile.ps1 first" }
    $cmakeArgs += "-DSIMPSONS_GENERATED_DIR=$($gen.Path -replace '\\', '/')"
} else {
    $cmakeArgs += "-DSIMPSONS_GENERATED_DIR="
}

Invoke-Step "Configuring ($Config)" { cmake @cmakeArgs }
$buildArgs = @("--build", $buildDir)
if ($Target) { $buildArgs += @("--target", $Target) }
if ($Jobs -gt 0) { $buildArgs += @("--parallel", $Jobs) }
Invoke-Step "Building" { cmake @buildArgs }
if (-not $Target) {
    # The launcher window (C#, built by the compiler that ships with Windows): SimpsonsLauncher.exe in the root.
    Invoke-Step "Building the launcher" { & (Join-Path $Root "launcher\build.cmd") }
}
if ($Tests) {
    Invoke-Step "Running tests" { ctest --test-dir $buildDir --output-on-failure }
}
