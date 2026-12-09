# Builds the standalone version folder "QianSheng-v<version>": QianSheng.exe, the Python side
# of the AI voice (ai\), licences, README and a SHA-256 file. The folder is self-contained: copy
# it anywhere and run QianSheng.exe.
#
#   powershell -ExecutionPolicy Bypass -File tools\package_release.ps1 [-BuildDir build-msvc] [-OutDir <dir>] [-Force]
#
# Default output: beside the checkout (…\QianSheng-v1.0.1\source -> …\QianSheng-v1.1.0), so every
# version gets its own sibling folder. -OutDir overrides it.
#
# -Force replaces an existing folder of the same version. The exe must come from a Release build
# whose file version matches CMakeLists.txt (the single source of the version number).
[CmdletBinding()]
param(
    [string]$BuildDir = "",
    [string]$OutDir = "",
    [switch]$Force
)
$ErrorActionPreference = "Stop"

$source = Split-Path -Parent $PSScriptRoot
if (-not $BuildDir) { $BuildDir = Join-Path $source "build-msvc" }
if (-not $OutDir) {
    $holder = Split-Path -Parent $source   # the folder that contains the source tree
    $OutDir = if ((Split-Path -Leaf $holder) -like "QianSheng-v*") { Split-Path -Parent $holder } else { $holder }
}

$cmake = Get-Content -LiteralPath (Join-Path $source "CMakeLists.txt") -Raw
if ($cmake -notmatch 'project\(QianSheng\s+VERSION\s+(\d+\.\d+\.\d+)') { throw "cannot read the version from CMakeLists.txt" }
$version = $Matches[1]

$exe = Join-Path $BuildDir "Release\QianSheng.exe"
if (-not (Test-Path -LiteralPath $exe)) { throw "missing $exe - build the Release configuration first" }
$fileVersion = (Get-Item -LiteralPath $exe).VersionInfo.FileVersion
if ($fileVersion -notlike "$version.*") { throw "QianSheng.exe is $fileVersion but CMakeLists.txt says $version - rebuild first" }

$target = Join-Path $OutDir "QianSheng-v$version"
if (Test-Path -LiteralPath $target) {
    if (-not $Force) { throw "$target already exists (use -Force to replace it)" }
    Remove-Item -LiteralPath $target -Recurse -Force
}
New-Item -ItemType Directory -Path $target | Out-Null

Copy-Item -LiteralPath $exe -Destination (Join-Path $target "QianSheng.exe")

# ai\: everything the AI voice needs at run time, without Python caches
$aiSource = Join-Path $source "ai"
$aiTarget = Join-Path $target "ai"
Get-ChildItem -LiteralPath $aiSource -Recurse -File | ForEach-Object {
    $rel = $_.FullName.Substring($aiSource.Length + 1)
    if ($rel -match '(^|\\)__pycache__(\\|$)' -or $_.Extension -eq ".pyc") { return }
    $dest = Join-Path $aiTarget $rel
    $dir = Split-Path -Parent $dest
    if (-not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
    Copy-Item -LiteralPath $_.FullName -Destination $dest
}

Copy-Item -LiteralPath (Join-Path $source "LICENSES") -Destination (Join-Path $target "LICENSES") -Recurse
Copy-Item -LiteralPath (Join-Path $source "LICENSE") -Destination (Join-Path $target "LICENSE.txt")
Copy-Item -LiteralPath (Join-Path $source "README.md") -Destination (Join-Path $target "README.txt")

$hash = (Get-FileHash -LiteralPath (Join-Path $target "QianSheng.exe") -Algorithm SHA256).Hash.ToLowerInvariant()
[System.IO.File]::WriteAllText((Join-Path $target "QianSheng.exe.sha256"), "$hash  QianSheng.exe`n", (New-Object System.Text.UTF8Encoding($false)))

$files = Get-ChildItem -LiteralPath $target -Recurse -File
$mb = [math]::Round(($files | Measure-Object Length -Sum).Sum / 1MB, 1)
Write-Output "QianSheng v$version -> $target"
Write-Output ("  {0} files, {1} MB, exe sha256 {2}" -f $files.Count, $mb, $hash)
