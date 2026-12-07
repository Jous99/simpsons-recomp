<#
.SYNOPSIS
    Builds and runs the Windows version of the port from one place.

.DESCRIPTION
    This is the console version: launcher.cmd with no arguments opens the launcher window (launcher-gui.ps1)
    instead. With no -Action, shows a text menu. Each action calls the other scripts (build.ps1, recompile.ps1), so the
    launcher adds no build logic of its own:

      Setup      first build: tools, then ppu-recomp on the EBOOT, then the game (several minutes)
      Build      rebuild the game (only what changed)
      Recompile  run ppu-recomp again, then rebuild the game
      Run        start the game
      BuildRun   rebuild, then start the game
      Update     update this copy to the latest release (scripts\update.ps1), then rebuild everything
      Tests      build and run the tests

.EXAMPLE
    .\scripts\launcher.cmd
    .\scripts\launcher.cmd -Action BuildRun
    .\scripts\launcher.cmd -Action Run -Autopress 4 -Screenshots shots
    .\scripts\launcher.cmd -Action Run -Resolution 1920x1080 -Fullscreen
#>
[CmdletBinding()]
param(
    [ValidateSet("", "Setup", "Build", "Recompile", "Run", "BuildRun", "Tests", "Update")]
    [string]$Action = "",
    # The game folder (the one holding PS3_GAME).
    [string]$Game = "game\Simpsons Game, The",
    [ValidateSet("Release", "RelWithDebInfo", "Debug")]
    [string]$Config = "Release",
    # Parallel compile jobs; each generated file can take a few GB of memory.
    [int]$Jobs = 8,
    # Run options.
    [string]$Resolution = "",
    [switch]$Fullscreen,
    # Sound volume 0-100 (0 = no sound).
    [int]$Volume = 100,
    [switch]$Headless,
    [switch]$NoVulkan,
    [switch]$Validation,
    [int]$Autopress = 0,
    [string]$Screenshots = "",
    [int]$ScreenshotEvery = 0,
    # Anything else to pass to simpsons.exe, for example @("--peek", "0x10000:64").
    [string[]]$GameArgs = @()
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
$Exe = Join-Path $Root "build\$Config\simpsons.exe"
$GamePath = if ([IO.Path]::IsPathRooted($Game)) { $Game } else { Join-Path $Root $Game }

function Invoke-Script([string]$Name, [hashtable]$Arguments) {
    & (Join-Path $PSScriptRoot $Name) @Arguments
    if ($LASTEXITCODE -and $LASTEXITCODE -ne 0) { throw "$Name failed (exit code $LASTEXITCODE)" }
}

function Build-Tools { Invoke-Script "build.ps1" @{ Config = $Config } }

function Build-Game {
    if (-not (Test-Path (Join-Path $Root "generated\function_table.cpp"))) {
        throw "generated\ is missing: run Setup (or Recompile) first"
    }
    Invoke-Script "build.ps1" @{ Config = $Config; Generated = $true; Target = "simpsons"; Jobs = $Jobs }
}

function Invoke-Recompile {
    $elf = Join-Path $GamePath "PS3_GAME\USRDIR\EBOOT.elf"
    if (-not (Test-Path -LiteralPath $elf)) { throw "$elf not found: see the README for how to get EBOOT.elf" }
    if (-not (Test-Path (Join-Path $Root "build\$Config\recompiler\ppu-recomp.exe"))) { Build-Tools }
    Write-Host "==> Recompiling $elf" -ForegroundColor Cyan
    Invoke-Script "recompile.ps1" @{ Elf = $elf; Config = $Config }
}

function Start-Game {
    if (-not (Test-Path $Exe)) { throw "$Exe not built: run Setup or Build first" }
    if (-not (Test-Path -LiteralPath (Join-Path $GamePath "PS3_GAME"))) { throw "No PS3_GAME folder in $GamePath" }
    $argList = @($GamePath)
    if ($Resolution) { $argList += @("--resolution", $Resolution) }
    if ($Fullscreen) { $argList += "--fullscreen" }
    if ($Headless) { $argList += "--headless" }
    if ($Volume -le 0) { $argList += "--no-audio" } elseif ($Volume -lt 100) { $argList += @("--volume", "$Volume") }
    if ($NoVulkan) { $argList += "--no-vulkan" }
    if ($Autopress -gt 0) { $argList += @("--autopress", "$Autopress") }
    if ($Screenshots) { $argList += @("--screenshots", $Screenshots) }
    if ($ScreenshotEvery -gt 0) { $argList += @("--screenshot-every", "$ScreenshotEvery") }
    $argList += $GameArgs
    if ($Validation) { $env:SIMPSONS_VK_VALIDATION = "1" }
    Write-Host "==> simpsons.exe $($argList -join ' ')" -ForegroundColor Cyan
    try {
        Push-Location $Root
        & $Exe @argList
        Write-Host "simpsons.exe exited with code $LASTEXITCODE"
    } finally {
        Pop-Location
        if ($Validation) { Remove-Item Env:SIMPSONS_VK_VALIDATION -ErrorAction SilentlyContinue }
    }
}

function Update-Copy {
    & (Join-Path $PSScriptRoot "update.ps1") -Apply
    if ($LASTEXITCODE -eq 2) { return }  # already up to date
    if ($LASTEXITCODE -ne 0) { throw "The update failed (see above)" }
    if (-not (Test-Path -LiteralPath (Join-Path $GamePath "PS3_GAME\USRDIR\EBOOT.elf"))) {
        Write-Host "No EBOOT.elf in $GamePath yet: run First-time setup once the game is in place."
        return
    }
    # The scripts may have changed too: the rebuild runs in a new PowerShell, with the updated ones.
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot "launcher.ps1") -Action Setup -Game $GamePath -Config $Config -Jobs $Jobs
    if ($LASTEXITCODE -ne 0) { throw "The rebuild after the update failed" }
}

function Invoke-Action([string]$Name) {
    switch ($Name) {
        "Setup"     { Build-Tools; Invoke-Recompile; Build-Game }
        "Build"     { Build-Game }
        "Recompile" { Invoke-Recompile; Build-Game }
        "Run"       { Start-Game }
        "BuildRun"  { Build-Game; Start-Game }
        "Tests"     { Invoke-Script "build.ps1" @{ Config = $Config; Tests = $true } }
        "Update"    { Update-Copy }
    }
}

function Show-Settings {
    $flags = @()
    if ($Headless) { $flags += "headless" }
    if ($NoVulkan) { $flags += "no Vulkan" }
    if ($Validation) { $flags += "Vulkan validation" }
    if ($Autopress -gt 0) { $flags += "autopress every $Autopress s" }
    if ($Screenshots) { $flags += "screenshots in $Screenshots" + $(if ($ScreenshotEvery) { " every $ScreenshotEvery flips" } else { "" }) }
    if (-not $flags) { $flags = @("window, Vulkan") }
    Write-Host "  game:    $GamePath"
    Write-Host "  build:   $Config, $Jobs jobs$(if (Test-Path $Exe) { '' } else { ' (not built yet)' })"
    Write-Host "  run:     $($flags -join ', ')"
}

if ($Action) {
    Invoke-Action $Action
    exit 0
}

# --- Menu ----------------------------------------------------------------------------------------
while ($true) {
    Write-Host ""
    Write-Host "The Simpsons Game - static recompilation" -ForegroundColor Yellow
    Show-Settings
    Write-Host ""
    Write-Host "  1  Build and run"
    Write-Host "  2  Run"
    Write-Host "  3  Build"
    Write-Host "  4  Recompile the EBOOT and build"
    Write-Host "  5  First-time setup (tools, recompile, build)"
    Write-Host "  6  Build and run the tests"
    Write-Host "  u  Update to the latest release (then rebuild)"
    Write-Host "  o  Run options"
    Write-Host "  q  Quit"
    $choice = (Read-Host "Choice").Trim().ToLower()
    try {
        switch ($choice) {
            "1" { Invoke-Action "BuildRun" }
            "2" { Invoke-Action "Run" }
            "3" { Invoke-Action "Build" }
            "4" { Invoke-Action "Recompile" }
            "5" { Invoke-Action "Setup" }
            "6" { Invoke-Action "Tests" }
            "u" { Invoke-Action "Update" }
            "o" {
                Write-Host "  h  headless (no window)        : $Headless"
                Write-Host "  v  without Vulkan (GDI window)  : $NoVulkan"
                Write-Host "  l  Vulkan validation layers     : $Validation"
                Write-Host "  a  autopress START/cross (s)    : $Autopress"
                Write-Host "  s  screenshots folder           : $Screenshots"
                Write-Host "  e  screenshot every N flips     : $ScreenshotEvery"
                switch ((Read-Host "Option to change").Trim().ToLower()) {
                    "h" { $Headless = -not $Headless }
                    "v" { $NoVulkan = -not $NoVulkan }
                    "l" { $Validation = -not $Validation }
                    "a" { $Autopress = [int](Read-Host "Seconds (0 = off)") }
                    "s" { $Screenshots = (Read-Host "Folder (empty = off)").Trim() }
                    "e" { $ScreenshotEvery = [int](Read-Host "Flips (0 = every 60th)") }
                }
            }
            "q" { exit 0 }
            ""  { }
            default { Write-Host "Unknown choice: $choice" -ForegroundColor Red }
        }
    } catch {
        Write-Host "Error: $($_.Exception.Message)" -ForegroundColor Red
    }
}
