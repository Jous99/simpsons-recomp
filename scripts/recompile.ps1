<#
.SYNOPSIS
    Runs ppu-recomp on your decrypted EBOOT.elf and writes the C++ into generated\.

.EXAMPLE
    .\scripts\recompile.ps1
    .\scripts\recompile.ps1 -Elf "D:\dumps\BLES00142\PS3_GAME\USRDIR\EBOOT.elf"
#>
[CmdletBinding()]
param(
    [string]$Elf = "game\Simpsons Game, The\PS3_GAME\USRDIR\EBOOT.elf",
    [string]$Out = "generated",
    [string]$Config = "Release",
    [int]$PerFile = 2000
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
$exe = Join-Path $Root "build\$Config\recompiler\ppu-recomp.exe"
if (-not (Test-Path $exe)) { throw "ppu-recomp not built: run .\scripts\build.ps1 first" }
$elfPath = if ([IO.Path]::IsPathRooted($Elf)) { $Elf } else { Join-Path $Root $Elf }
if (-not (Test-Path -LiteralPath $elfPath)) { throw "$elfPath not found" }

& $exe $elfPath (Join-Path $Root $Out) --per-file $PerFile
if ($LASTEXITCODE -ne 0) { throw "ppu-recomp failed (exit code $LASTEXITCODE)" }
