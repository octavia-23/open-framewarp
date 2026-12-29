# Packages the standalone zero-injection Open Framewarp overlay release zip.
# Compatible with Windows PowerShell 5.1+.
[CmdletBinding()]
param(
    [string]$RepoRoot = "",
    [string]$BuildDir = "",
    [string]$ExePath = "",
    [string]$ReadmePath = "",
    [string]$LicensePath = "",
    [string]$SampleIniPath = "",
    [string]$OutputZip = ""
)

$ErrorActionPreference = "Stop"

if ([string]::IsNullOrWhiteSpace($RepoRoot)) {
    $RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
}
if ([string]::IsNullOrWhiteSpace($BuildDir)) {
    $BuildDir = Join-Path $RepoRoot "build"
}
if ([string]::IsNullOrWhiteSpace($ExePath)) {
    $ExePath = Join-Path $BuildDir "open-framewarp-overlay.exe"
}
if ([string]::IsNullOrWhiteSpace($ReadmePath)) {
    $ReadmePath = Join-Path $RepoRoot "apps\rot_overlay\README.md"
}
if ([string]::IsNullOrWhiteSpace($LicensePath)) {
    $LicensePath = Join-Path $RepoRoot "LICENSE"
}
if ([string]::IsNullOrWhiteSpace($OutputZip)) {
    $OutputZip = Join-Path $BuildDir "open-framewarp-overlay-win64.zip"
}

if (-not (Test-Path -LiteralPath $ExePath -PathType Leaf)) {
    throw "Overlay executable not found: $ExePath`nBuild it first with -DOPEN_REFLEX_BUILD_OVERLAY=ON (target: open-framewarp-overlay)."
}
if (-not (Test-Path -LiteralPath $ReadmePath -PathType Leaf)) {
    throw "Overlay README not found: $ReadmePath"
}
if (-not (Test-Path -LiteralPath $LicensePath -PathType Leaf)) {
    throw "LICENSE file not found: $LicensePath"
}

$resolvedSampleIni = $null
if (-not [string]::IsNullOrWhiteSpace($SampleIniPath)) {
    if (-not (Test-Path -LiteralPath $SampleIniPath -PathType Leaf)) {
        throw "Requested sample INI not found: $SampleIniPath"
    }
    $resolvedSampleIni = (Resolve-Path -LiteralPath $SampleIniPath).Path
} else {
    $candidates = @(
        (Join-Path $RepoRoot "apps\rot_overlay\open-framewarp-overlay.ini.example"),
        (Join-Path $RepoRoot "apps\rot_overlay\open-framewarp-overlay.ini.sample")
    )
    foreach ($cand in $candidates) {
        if (Test-Path -LiteralPath $cand -PathType Leaf) {
            $resolvedSampleIni = (Resolve-Path -LiteralPath $cand).Path
            break
        }
    }
}

$outDir = Split-Path -Parent $OutputZip
if (-not [string]::IsNullOrWhiteSpace($outDir) -and -not (Test-Path -LiteralPath $outDir)) {
    New-Item -ItemType Directory -Path $outDir -Force | Out-Null
}

$stageDir = Join-Path ([System.IO.Path]::GetTempPath()) ("open-framewarp-overlay-pkg-" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Path $stageDir -Force | Out-Null

try {
    Copy-Item -LiteralPath $ExePath -Destination (Join-Path $stageDir "open-framewarp-overlay.exe") -Force
    Copy-Item -LiteralPath $ReadmePath -Destination (Join-Path $stageDir "README.md") -Force
    Copy-Item -LiteralPath $LicensePath -Destination (Join-Path $stageDir "LICENSE") -Force

    if ($null -ne $resolvedSampleIni) {
        $iniLeaf = Split-Path -Leaf $resolvedSampleIni
        Copy-Item -LiteralPath $resolvedSampleIni -Destination (Join-Path $stageDir $iniLeaf) -Force
    }

    $hashLines = @()
    $payloadFiles = Get-ChildItem -LiteralPath $stageDir -File | Sort-Object Name
    foreach ($file in $payloadFiles) {
        $sha = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
        $hashLines += "$sha  $($file.Name)"
    }
    $manifestPath = Join-Path $stageDir "SHA256SUMS.txt"
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllLines($manifestPath, $hashLines, $utf8NoBom)

    if (Test-Path -LiteralPath $OutputZip) {
        Remove-Item -LiteralPath $OutputZip -Force
    }
    Compress-Archive -Path (Join-Path $stageDir "*") -DestinationPath $OutputZip -CompressionLevel Optimal -Force

    $zipInfo = Get-Item -LiteralPath $OutputZip
    Write-Host "Packaged: $($zipInfo.FullName) ($($zipInfo.Length) bytes)"
    foreach ($line in $hashLines) {
        Write-Host "  $line"
    }
} finally {
    if (Test-Path -LiteralPath $stageDir) {
        Remove-Item -LiteralPath $stageDir -Recurse -Force
    }
}
