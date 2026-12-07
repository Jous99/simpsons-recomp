<#
.SYNOPSIS
    Checks for a newer release of simpsons-recomp and updates this copy to it.

.DESCRIPTION
    Releases are published on GitHub (https://github.com/Jous99/simpsons-recomp/releases). This script compares
    the version of this copy with the latest release:

      -Check   prints the local and latest versions; with -Json <file>, also writes them there (the launcher
               window reads that file)
      -Apply   updates this copy to the latest release (or -Tag), then the game has to be rebuilt
               (launcher.cmd -Action Update does both)

    How a copy is updated depends on how it was installed:

      git clone      git fetch, then a fast-forward merge to the release tag. Refused if tracked files have local
                     changes or the branch has diverged: nothing is overwritten.
      source zip     the release's source zip is downloaded, checked against the release's SHA256SUMS.txt and
                     copied over this folder. Files that the previous update installed and the new version no
                     longer has are removed.

    game\, generated\, build\ and data\ are never touched: the game files and your saves stay where they are.
    The version of a zip copy comes from the VERSION file (filled in by git archive) or, after an update, from
    data\update\installed.txt.

    Exit codes: 0 updated (or, with -Check, an update is available), 2 already up to date, 1 error.
#>
[CmdletBinding()]
param(
    [switch]$Check,
    [switch]$Apply,
    [string]$Tag = "",
    [string]$Json = ""
)

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"  # Invoke-WebRequest's progress bar makes downloads very slow on 5.1
[Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12

$Repo = "Jous99/simpsons-recomp"
$Api = "https://api.github.com/repos/$Repo"
$Root = Split-Path -Parent $PSScriptRoot
$UpdateDir = Join-Path $Root "data\update"
$InstalledFile = Join-Path $UpdateDir "installed.txt"
$ManifestFile = Join-Path $UpdateDir "manifest.txt"
$Protected = @("game", "generated", "build", "data", ".git")

function ConvertTo-Version([string]$Text) {
    if ($Text -match '^v?(\d+)\.(\d+)(?:\.(\d+))?') {
        $patch = if ($Matches[3]) { [int]$Matches[3] } else { 0 }
        return New-Object Version ([int]$Matches[1]), ([int]$Matches[2]), $patch
    }
    return $null
}

function Test-GitCopy {
    return (Test-Path (Join-Path $Root ".git")) -and $null -ne (Get-Command git -ErrorAction SilentlyContinue)
}

function Invoke-Git {
    $out = & git -C $Root @args 2>&1
    if ($LASTEXITCODE -ne 0) { throw "git $($args -join ' ') failed: $out" }
    return $out
}

# The newest release tag this copy contains.
function Get-LocalVersion {
    if (Test-GitCopy) {
        $tag = & git -C $Root describe --tags --abbrev=0 --match "v[0-9]*" 2>$null
        if ($LASTEXITCODE -eq 0 -and $tag) { return "$tag".Trim() }
        return ""
    }
    $file = Join-Path $Root "VERSION"
    if (Test-Path $file) {
        $v = (Get-Content -Raw $file).Trim()
        if ($v -and -not $v.StartsWith('$Format')) { return $v }
    }
    if (Test-Path $InstalledFile) { return (Get-Content -Raw $InstalledFile).Trim() }
    return ""
}

function Get-Release([string]$Name) {
    $url = if ($Name) { "$Api/releases/tags/$Name" } else { "$Api/releases/latest" }
    return Invoke-RestMethod -Uri $url -Headers @{ Accept = "application/vnd.github+json"; "User-Agent" = "simpsons-recomp-updater" }
}

function Get-Asset($Release, [string]$Name) {
    $a = $Release.assets | Where-Object { $_.name -eq $Name } | Select-Object -First 1
    if (-not $a) { throw "The release $($Release.tag_name) has no $Name" }
    return $a.browser_download_url
}

function Update-Git([string]$To) {
    $dirty = Invoke-Git status --porcelain --untracked-files=no
    if ($dirty) { throw "This git copy has local changes to tracked files: commit or stash them, then update again." }
    $branch = "$(& git -C $Root symbolic-ref --quiet --short HEAD 2>$null)".Trim()
    Write-Host "==> git fetch (tags included)"
    Invoke-Git fetch --tags origin | Out-Null
    if (-not $branch) { throw "HEAD is detached: check out a branch (for example main), then update again." }
    Write-Host "==> fast-forward $branch to $To"
    $out = & git -C $Root merge --ff-only "refs/tags/$To" 2>&1
    if ($LASTEXITCODE -ne 0) { throw "Cannot fast-forward $branch to ${To}: the branch has its own commits ($out)" }
    Write-Host ($out -join "`n")
}

function Update-Zip($Release) {
    $tag = $Release.tag_name
    $zipName = "simpsons-recomp-$tag-source.zip"
    $work = Join-Path $UpdateDir "download"
    if (Test-Path $work) { Remove-Item -Recurse -Force $work }
    New-Item -ItemType Directory -Force $work | Out-Null
    $zip = Join-Path $work $zipName
    $sums = Join-Path $work "SHA256SUMS.txt"
    Write-Host "==> Downloading $zipName"
    Invoke-WebRequest -UseBasicParsing -Uri (Get-Asset $Release $zipName) -OutFile $zip
    Invoke-WebRequest -UseBasicParsing -Uri (Get-Asset $Release "SHA256SUMS.txt") -OutFile $sums

    $expected = Get-Content $sums | ForEach-Object {
        $parts = $_ -split '\s+\*?', 2
        if ($parts.Count -eq 2 -and $parts[1].Trim() -eq $zipName) { $parts[0].Trim().ToUpper() }
    } | Select-Object -First 1
    if (-not $expected) { throw "SHA256SUMS.txt does not list $zipName" }
    $actual = (Get-FileHash -Algorithm SHA256 -LiteralPath $zip).Hash
    if ($actual -ne $expected) { throw "$zipName is damaged (SHA-256 $actual, expected $expected): nothing was changed" }
    Write-Host "    SHA-256 checked"

    $extract = Join-Path $work "x"
    Expand-Archive -LiteralPath $zip -DestinationPath $extract
    $top = Get-ChildItem -LiteralPath $extract -Directory | Select-Object -First 1
    if (-not $top) { throw "$zipName is empty" }
    $files = Get-ChildItem -LiteralPath $top.FullName -Recurse -File | ForEach-Object {
        $_.FullName.Substring($top.FullName.Length + 1)
    }
    foreach ($rel in $files) {
        if ($Protected -contains ($rel -split '[\\/]')[0]) { throw "$zipName holds $rel, which an update must not write" }
    }

    Write-Host "==> Copying $($files.Count) files"
    foreach ($rel in $files) {
        $dest = Join-Path $Root $rel
        New-Item -ItemType Directory -Force (Split-Path -Parent $dest) | Out-Null
        Copy-Item -LiteralPath (Join-Path $top.FullName $rel) -Destination $dest -Force
    }
    if (Test-Path $ManifestFile) {
        $keep = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
        foreach ($rel in $files) { [void]$keep.Add($rel) }
        foreach ($old in Get-Content $ManifestFile) {
            if (-not $old -or $keep.Contains($old) -or $Protected -contains ($old -split '[\\/]')[0]) { continue }
            $path = Join-Path $Root $old
            if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -Force; Write-Host "    removed $old" }
        }
    }
    Set-Content -Encoding utf8 -Path $ManifestFile -Value $files
    Set-Content -Encoding utf8 -Path $InstalledFile -Value $tag
    Remove-Item -Recurse -Force $work
}

try {
    New-Item -ItemType Directory -Force $UpdateDir | Out-Null
    $local = Get-LocalVersion
    $release = Get-Release $Tag
    $latest = $release.tag_name
    $lv = ConvertTo-Version $local
    $rv = ConvertTo-Version $latest
    if (-not $rv) { throw "The release tag '$latest' is not a version" }
    $newer = (-not $lv) -or ($rv -gt $lv) -or ($Tag -and $rv -ne $lv)
    $how = if (Test-GitCopy) { "git" } else { "zip" }

    Write-Host "This copy: $(if ($local) { $local } else { 'unknown version' }) ($how)"
    Write-Host "Latest release: $latest ($($release.html_url))"
    if ($Json) {
        [ordered]@{ local = $local; latest = $latest; newer = [bool]$newer; url = $release.html_url; how = $how } |
            ConvertTo-Json | Set-Content -Encoding utf8 -Path $Json
    }

    if ($Apply) {
        if (-not $newer) { Write-Host "Already up to date."; exit 2 }
        if ($how -eq "git") { Update-Git $latest } else { Update-Zip $release }
        Write-Host "Updated to $latest. Rebuild the game now (SimpsonsLauncher.exe: First-time setup, or launcher.cmd -Action Setup)."
        exit 0
    }
    if ($newer) { Write-Host "An update is available: $latest"; exit 0 }
    Write-Host "Up to date."
    exit 2
} catch {
    Write-Host "Update error: $($_.Exception.Message)" -ForegroundColor Red
    if ($Json) {
        [ordered]@{ error = $_.Exception.Message } | ConvertTo-Json | Set-Content -Encoding utf8 -Path $Json
    }
    exit 1
}
