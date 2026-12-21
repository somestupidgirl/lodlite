# Package clean Nexus-ready release zips for EasyLod - lodlite.
# Usage: .\tools\package.ps1 [-NoBuild] [-Version 0.4.2b] [-Tag alpha]
param(
    [switch]$NoBuild,
    [string]$Version = '',
    [string]$Tag = 'alpha'
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent

# Read runtime version from runtime/CMakeLists.txt (unless overridden via -Version)
$cmake = Get-Content (Join-Path $root 'runtime\CMakeLists.txt') -Raw
if ($cmake -notmatch 'project\(lodlite VERSION ([0-9]+\.[0-9]+\.[0-9]+)') {
    Write-Error 'Could not parse version from runtime/CMakeLists.txt'
}
$ver = if ($Version) { $Version } else { $Matches[1] }
$label = if ($Tag) { "$ver-$Tag" } else { $ver }

if (-not $NoBuild) {
    Write-Output "Building runtime ($ver)..."
    & cmd /c "`"$root\runtime\build.cmd`" Release" | Select-String -Pattern ' error |warning C|FAILED:' | ForEach-Object { $_.Line }
    if ($LASTEXITCODE -ne 0) { Write-Error 'Runtime build failed' }
    Write-Output "Building CLI ($ver)..."
    & cmd /c "`"$root\build.cmd`" Release" | Select-String -Pattern ' error |FAILED:' | ForEach-Object { $_.Line }
    if ($LASTEXITCODE -ne 0) { Write-Error 'CLI build failed' }
}

$dll = Join-Path $root 'runtime\build\Release\lodlite.dll'
$ini = Join-Path $root 'runtime\lodlite.ini'
$cli = Join-Path $root 'build\Release\lodlite_cli.exe'
$py  = Join-Path $root 'mo2\lodlite\__init__.py'
$readme = Join-Path $root 'README.md'
$license = Join-Path $root 'LICENSE'

foreach ($f in @($dll, $ini, $cli, $py, $readme, $license)) {
    if (-not (Test-Path $f)) { Write-Error "Missing release artifact: $f" }
}

$releaseDir = Join-Path $root 'out\release'
$skseStage = Join-Path $releaseDir "EasyLod-lodlite-SKSE-$label"
$mo2Stage  = Join-Path $releaseDir "EasyLod-lodlite-MO2-Plugin-$label"
$skseZip   = Join-Path $releaseDir "EasyLod-lodlite-SKSE-$label.zip"
$mo2Zip    = Join-Path $releaseDir "EasyLod-lodlite-MO2-Plugin-$label.zip"

foreach ($p in @($skseStage, $mo2Stage, $skseZip, $mo2Zip)) {
    if (Test-Path $p) { Remove-Item $p -Recurse -Force }
}

# 1) SKSE plugin archive (Mod Manager Download ready: SKSE\Plugins\ at archive root)
$skseDst = Join-Path $skseStage 'SKSE\Plugins'
New-Item -ItemType Directory -Force $skseDst | Out-Null
Copy-Item $dll $skseDst
Copy-Item $ini $skseDst
Copy-Item $readme $skseStage
Copy-Item $license $skseStage

# 2) MO2 plugin archive (Manual Download: copy lodlite\ into <MO2 Instance>\plugins\)
$mo2Dst = Join-Path $mo2Stage 'lodlite'
New-Item -ItemType Directory -Force $mo2Dst | Out-Null
Copy-Item $cli $mo2Dst
Copy-Item $py  $mo2Dst
Copy-Item $readme $mo2Stage
Copy-Item $license $mo2Stage

# Safety check: make sure no personal drive paths leaked into staged text files or binaries
foreach ($stage in @($skseStage, $mo2Stage)) {
    $leaks = Select-String -Path (Get-ChildItem $stage -Recurse -Include '*.py','*.ini','*.md','*.txt') `
        -Pattern 'C:\\Users\\|[D-Z]:\\[^"''\s]*\\mods\\' -CaseSensitive:$false
    if ($leaks) {
        $leaks | ForEach-Object { Write-Warning "LEAK CHECK: $($_.Path):$($_.LineNumber): $($_.Line)" }
        Write-Error 'Release staging failed path leak check!'
    }
}
foreach ($bin in @((Join-Path $skseDst 'lodlite.dll'), (Join-Path $mo2Dst 'lodlite_cli.exe'))) {
    $ascii = [System.Text.Encoding]::ASCII.GetString([System.IO.File]::ReadAllBytes($bin))
    $binLeaks = [regex]::Matches($ascii, '[A-Za-z]:\\(?:Users|[^\\\x00-\x1f"]+\\(?:lodlite|CommonLibSSE))[^\x00-\x1f]{0,80}', 'IgnoreCase')
    if ($binLeaks.Count -gt 0) {
        $binLeaks | Select-Object -First 5 | ForEach-Object { Write-Warning "BINARY LEAK ($bin): $($_.Value)" }
        Write-Error "Release staging failed binary path leak check for $bin!"
    }
}

# Write POSIX-compliant ZIP archives (forward-slash entry paths, required on Linux / Steam Deck).
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
function New-PosixZip([string]$SourceDir, [string]$ZipPath) {
    $srcFull = [System.IO.Path]::GetFullPath($SourceDir).TrimEnd('\', '/') + '\'
    $zip = [System.IO.Compression.ZipFile]::Open($ZipPath, [System.IO.Compression.ZipArchiveMode]::Create)
    try {
        foreach ($f in Get-ChildItem $SourceDir -Recurse -File) {
            $rel = $f.FullName.Substring($srcFull.Length).Replace('\', '/')
            [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
                $zip, $f.FullName, $rel, [System.IO.Compression.CompressionLevel]::Optimal
            ) | Out-Null
        }
    } finally {
        $zip.Dispose()
    }
}

New-PosixZip $skseStage $skseZip
New-PosixZip $mo2Stage  $mo2Zip
Remove-Item $skseStage, $mo2Stage -Recurse -Force

foreach ($zip in @($skseZip, $mo2Zip)) {
    $sizeMB = [math]::Round((Get-Item $zip).Length / 1MB, 2)
    $sha = (Get-FileHash $zip -Algorithm SHA256).Hash
    Write-Output "PACKAGED: $zip ($sizeMB MB)"
    Write-Output "SHA256:   $sha"
}
