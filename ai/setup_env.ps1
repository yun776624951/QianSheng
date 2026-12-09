# QianSheng AI voice - environment installer (Windows PowerShell 5.1+).
# Creates a private Python venv, installs PyTorch (CUDA) + dependencies and downloads the
# official RVC pretrained weights, verifying every file against its published hash.
# Progress is printed as single-line JSON prefixed with "QS_SETUP " so QianSheng can show it.
#
# Usage: powershell -NoProfile -ExecutionPolicy Bypass -File setup_env.ps1 [-Root <dir>]
#        [-TorchIndex <url>] [-TorchVersion <ver>] [-HfBase <url>] [-SkipTorch]
#
# Use an ASCII-only -Root. Default: %LOCALAPPDATA%\QianSheng\ai (or C:\QianSheng-AI when the
# Windows username contains non-ASCII characters).
param(
    [string]$Root = '',
    [string]$TorchIndex = 'https://download.pytorch.org/whl/cu128',
    [string]$TorchVersion = '2.7.1',
    [string]$TorchTag = 'cu128',
    [string]$HfBase = 'https://huggingface.co',
    [switch]$SkipTorch
)
# Native tools write progress to stderr; with 'Stop' Windows PowerShell 5.1 would turn that
# into a terminating error. Every step checks $LASTEXITCODE explicitly instead.
$ErrorActionPreference = 'Continue'
$ProgressPreference = 'SilentlyContinue'

function Emit([string]$stage, [string]$status, [string]$message = '', [hashtable]$extra = @{}) {
    $o = [ordered]@{ stage = $stage; status = $status; message = $message }
    foreach ($k in $extra.Keys) { $o[$k] = $extra[$k] }
    Write-Output ('QS_SETUP ' + ($o | ConvertTo-Json -Compress -Depth 4))
}

function Fail([string]$stage, [string]$message, [hashtable]$extra = @{}) {
    Emit $stage 'error' $message $extra
    exit 1
}

# Runs a native command and returns only its exit code; its stdout/stderr are echoed to the host
# (not the pipeline), so callers can safely do `$rc = Invoke-Native ...`.
function Invoke-Native([string]$exe, [string[]]$arguments) {
    & $exe @arguments 2>&1 | ForEach-Object { Write-Host "$_" }
    return $LASTEXITCODE
}

# Torch (about 3 GB) and the weights (588 MB) must fit on the target drive: refuse before downloading.
$MinFreeBytes = 10GB
function Assert-FreeSpace([string]$stage, [string]$path) {
    $drive = [IO.Path]::GetPathRoot([IO.Path]::GetFullPath($path))
    $free = (New-Object IO.DriveInfo($drive)).AvailableFreeSpace
    if ($free -lt $MinFreeBytes) {
        Fail $stage ("Not enough free space on {0}: {1:N1} GB free, {2:N0} GB required." -f $drive, ($free / 1GB), ($MinFreeBytes / 1GB)) @{
            code = 'disk_full'
            free_gb = [math]::Round($free / 1GB, 1)
        }
    }
}

function Get-GitBlobSha1([string]$path) {
    $bytes = [IO.File]::ReadAllBytes($path)
    $prefix = [Text.Encoding]::ASCII.GetBytes("blob $($bytes.Length)`0")
    $sha = [Security.Cryptography.SHA1]::Create()
    $all = New-Object byte[] ($prefix.Length + $bytes.Length)
    [Array]::Copy($prefix, 0, $all, 0, $prefix.Length)
    [Array]::Copy($bytes, 0, $all, $prefix.Length, $bytes.Length)
    return (($sha.ComputeHash($all) | ForEach-Object { $_.ToString('x2') }) -join '')
}

function Test-Hash($file, $entry) {
    if (-not (Test-Path $file)) { return $false }
    if ((Get-Item $file).Length -ne $entry.size) { return $false }
    if ($entry.sha256) { return ((Get-FileHash -Algorithm SHA256 $file).Hash.ToLower() -eq $entry.sha256) }
    return ((Get-GitBlobSha1 $file) -eq $entry.gitsha1)
}

# ---------------------------------------------------------------- python
function Find-Python {
    $candidates = @()
    if (Get-Command py -ErrorAction SilentlyContinue) {
        # Python 3.10-3.12 only: numpy<2 has no cp313 wheel on Windows.
        foreach ($v in '3.11', '3.12', '3.10') { $candidates += , @('py', "-$v-64") }
        foreach ($v in '3.11', '3.12', '3.10') { $candidates += , @('py', "-$v") }
    }
    if (Get-Command python -ErrorAction SilentlyContinue) { $candidates += , @('python') }
    foreach ($c in $candidates) {
        $exe = $c[0]
        $pyArgs = @()
        if ($c.Count -gt 1) { $pyArgs += $c[1] }
        $out = & $exe @pyArgs -c "import sys; print('%d.%d %d %s' % (sys.version_info[0], sys.version_info[1], 64 if sys.maxsize > 2**32 else 32, sys.executable))" 2>$null
        if ($LASTEXITCODE -ne 0 -or -not $out) { continue }
        $parts = "$out".Trim().Split(' ', 3)
        if ($parts.Count -lt 3) { continue }
        $ver = [version]$parts[0]
        $bits = [int]$parts[1]
        if ($bits -eq 64 -and $ver.Major -eq 3 -and $ver.Minor -ge 10 -and $ver.Minor -le 12) { return $parts[2] }
    }
    return $null
}

if (-not $Root) {
    $defaultLocal = Join-Path $env:LOCALAPPDATA 'QianSheng\ai'
    if ($defaultLocal -match '[^\x20-\x7E]') {
        $Root = 'C:\QianSheng-AI'
    } else {
        $Root = $defaultLocal
    }
}
if ($Root -match '[^\x20-\x7E]') { Fail 'python' "The AI folder path must be ASCII-only: $Root" }
New-Item -ItemType Directory -Force -Path $Root -ErrorAction Stop | Out-Null
$envDir = Join-Path $Root 'env'
$py = Join-Path $envDir 'Scripts\python.exe'

if (-not (Test-Path $py)) {
    $base = Find-Python
    if (-not $base) { Fail 'python' 'Python 3.10-3.12 (64-bit) not found. Install it from python.org first.' }
    Emit 'python' 'running' "Creating virtual environment with $base"
    $rc = Invoke-Native $base @('-m', 'venv', $envDir)
    if ($rc -ne 0 -or -not (Test-Path $py)) { Fail 'python' 'Could not create the virtual environment.' }
}
Emit 'python' 'ok' $py

$rc = Invoke-Native $py @('-m', 'pip', 'install', '--disable-pip-version-check', '-q', '--upgrade', 'pip')
if ($rc -ne 0) { Fail 'pip' 'pip upgrade failed (network?).' }

# ---------------------------------------------------------------- torch
if (-not $SkipTorch) {
    $probe = & $py -c "import torch,sys; sys.stdout.write(torch.__version__ + ' ' + ('1' if torch.cuda.is_available() else '0'))" 2>$null
    if ($LASTEXITCODE -eq 0 -and "$probe" -like "$TorchVersion*1") {
        Emit 'torch' 'ok' "PyTorch $probe already installed"
    } else {
        Assert-FreeSpace 'torch' $Root
        Emit 'torch' 'running' "Installing torch==$TorchVersion+$TorchTag from $TorchIndex (about 3 GB)"
        $rc = Invoke-Native $py @('-m', 'pip', 'install', '--no-cache-dir', '--disable-pip-version-check', "torch==$TorchVersion+$TorchTag", "torchaudio==$TorchVersion+$TorchTag", '--index-url', $TorchIndex)
        if ($rc -ne 0) { Fail 'torch' 'PyTorch installation failed.' }
        Emit 'torch' 'ok' 'PyTorch installed'
    }
}

# ---------------------------------------------------------------- other packages
Emit 'packages' 'running' 'Installing numpy, scipy, soundfile, librosa, faiss-cpu, transformers, av ...'
$rc = Invoke-Native $py @('-m', 'pip', 'install', '--no-cache-dir', '--disable-pip-version-check', '-r', (Join-Path $PSScriptRoot 'requirements.txt'))
if ($rc -ne 0) { Fail 'packages' 'Dependency installation failed.' }
Emit 'packages' 'ok' ''

# ---------------------------------------------------------------- pretrained weights (official RVC repo)
$assets = Join-Path $Root 'assets'
$files = @(
    @{ path = 'hubert_base/config.json'; size = 1492; gitsha1 = '6f40f9bd2481c05c03d59f2b36f016fedc386187' },
    @{ path = 'hubert_base/preprocessor_config.json'; size = 225; gitsha1 = '3cb012fae1b439d92a815fec1c09fa0ce19fd6bf' },
    @{ path = 'hubert_base/pytorch_model.bin'; size = 189206711; sha256 = 'cc8c20f4b90a520757260197a3ff2505705a7adbd20ad9eeaa4e1a9b38442ef5' },
    @{ path = 'rmvpe/rmvpe.pt'; src = 'rmvpe.pt'; size = 181184272; sha256 = '6d62215f4306e3ca278246188607209f09af3dc77ed4232efdd069798c4ec193' },
    @{ path = 'pretrained_v2/f0G48k.pth'; size = 75465569; sha256 = 'b5d51f589cc3632d4eae36a315b4179397695042edc01d15312e1bddc2b764a4' },
    @{ path = 'pretrained_v2/f0D48k.pth'; size = 142875703; sha256 = '2269b73c7a4cf34da09aea99274dabf99b2ddb8a42cbfb065fb3c0aa9a2fc748' }
)
$curl = Join-Path $env:SystemRoot 'System32\curl.exe'
# Layout follows RVC 2.3 (assets/rmvpe/rmvpe.pt); migrate a file left by an older installer.
$legacyRmvpe = Join-Path $assets 'rmvpe.pt'
$newRmvpe = Join-Path $assets 'rmvpe\rmvpe.pt'
if ((Test-Path $legacyRmvpe) -and -not (Test-Path $newRmvpe)) {
    New-Item -ItemType Directory -Force -Path (Split-Path $newRmvpe) | Out-Null
    Move-Item -Force $legacyRmvpe $newRmvpe
}
$spaceChecked = $false
foreach ($f in $files) {
    $dest = Join-Path $assets ($f.path -replace '/', '\')
    New-Item -ItemType Directory -Force -Path (Split-Path $dest) -ErrorAction Stop | Out-Null
    if (Test-Hash $dest $f) { Emit 'weights' 'ok' "$($f.path) already present"; continue }
    # Only a run that really downloads is blocked by a full disk.
    if (-not $spaceChecked) { Assert-FreeSpace 'weights' $Root; $spaceChecked = $true }
    $remote = $f.path
    if ($f.src) { $remote = $f.src }
    $url = "$HfBase/lj1995/VoiceConversionWebUI/resolve/main/$remote"
    $tmp = "$dest.part"
    Emit 'weights' 'running' "Downloading $($f.path)" @{ bytes = $f.size }
    $rc = Invoke-Native $curl @('--fail', '--location', '--retry', '3', '--retry-delay', '3', '--continue-at', '-', '--silent', '--show-error', '--output', $tmp, $url)
    if ($rc -ne 0) { Fail 'weights' "Download failed: $url" }
    if (-not (Test-Hash $tmp $f)) {
        Remove-Item $tmp -Force
        Fail 'weights' "Hash mismatch for $($f.path); the partial file was deleted."
    }
    Move-Item -Force $tmp $dest
    Emit 'weights' 'ok' "$($f.path) verified"
}

# ---------------------------------------------------------------- report
$report = @'
import json, platform
d = {"python": platform.python_version()}
try:
    import torch
    d["torch"] = torch.__version__
    d["cuda"] = bool(torch.cuda.is_available())
    d["cuda_version"] = torch.version.cuda
    if torch.cuda.is_available():
        d["gpu"] = torch.cuda.get_device_name(0)
        d["vram_gb"] = round(torch.cuda.get_device_properties(0).total_memory / 2**30, 1)
except Exception as e:
    d["torch_error"] = str(e)
for m in ("torchaudio", "numpy", "scipy", "soundfile", "librosa", "faiss", "transformers", "av", "sklearn"):
    try:
        d[m] = __import__(m).__version__
    except Exception as e:
        d[m] = "missing: " + str(e)[:80]
print(json.dumps(d))
'@
$reportFile = Join-Path $Root 'env_report.py'
Set-Content -Path $reportFile -Value $report -Encoding ASCII
$info = & $py $reportFile 2>$null
if ($LASTEXITCODE -ne 0 -or -not $info) { Fail 'verify' 'The environment could not import its packages.' }
Set-Content -Path (Join-Path $Root 'env_info.json') -Value $info -Encoding UTF8
Emit 'done' 'ok' 'AI environment ready' @{ info = ($info | ConvertFrom-Json) }
exit 0
