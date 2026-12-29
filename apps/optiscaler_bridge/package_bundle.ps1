param(
    [string]$BuildDir = "",
    [string]$OptiScalerDll = "",
    [string]$OutputZip = "",
    [switch]$AllowMissingOptiScaler
)

$ErrorActionPreference = "Stop"

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$repoRoot = (Resolve-Path (Join-Path $scriptDir "..\..")).Path

if ([string]::IsNullOrWhiteSpace($BuildDir)) {
    $BuildDir = Join-Path $repoRoot "build"
}
if ([string]::IsNullOrWhiteSpace($OptiScalerDll)) {
    $OptiScalerDll = Join-Path $repoRoot "refs\OptiScaler-upstream\x64\Release\a\OptiScaler.dll"
}
if ([string]::IsNullOrWhiteSpace($OutputZip)) {
    $OutputZip = Join-Path $BuildDir "open-reflex-optiscaler-win64.zip"
}

$dx12Provider = Join-Path $BuildDir "open_latewarp_provider.dll"
$vkProvider = Join-Path $BuildDir "open_latewarp_provider_vk.dll"
$spvDir = Join-Path $BuildDir "shaders"
$readmePath = Join-Path $scriptDir "README.md"
$iniExamplePath = Join-Path $scriptDir "OptiScaler-openreflex.ini.example"
$licensePath = Join-Path $repoRoot "LICENSE"
$patchPath = Join-Path $scriptDir "optiscaler-7c16370.patch"

foreach ($required in @($dx12Provider, $vkProvider, $readmePath, $iniExamplePath, $licensePath, $patchPath)) {
    if (-not (Test-Path -LiteralPath $required -PathType Leaf)) {
        throw "Required file missing: $required"
    }
}

$spvFiles = Get-ChildItem -LiteralPath $spvDir -Filter "*.spv" -File -ErrorAction SilentlyContinue
if (-not $spvFiles -or $spvFiles.Count -eq 0) {
    throw "No SPIR-V files found in: $spvDir"
}

$hasOptiScaler = Test-Path -LiteralPath $OptiScalerDll -PathType Leaf
if (-not $hasOptiScaler -and -not $AllowMissingOptiScaler) {
    throw "OptiScaler.dll not found at '$OptiScalerDll'. Build OptiScaler or pass -OptiScalerDll <path> or -AllowMissingOptiScaler."
}

$stageDir = Join-Path ([System.IO.Path]::GetTempPath()) ("open-reflex-optiscaler-bundle-" + [System.Guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Force -Path $stageDir | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $stageDir "shaders") | Out-Null

try {
    if ($hasOptiScaler) {
        Copy-Item -LiteralPath $OptiScalerDll -Destination (Join-Path $stageDir "OptiScaler.dll") -Force
    }
    Copy-Item -LiteralPath $dx12Provider -Destination (Join-Path $stageDir "open_latewarp_provider.dll") -Force
    Copy-Item -LiteralPath $vkProvider -Destination (Join-Path $stageDir "open_latewarp_provider_vk.dll") -Force
    foreach ($spv in $spvFiles) {
        Copy-Item -LiteralPath $spv.FullName -Destination (Join-Path (Join-Path $stageDir "shaders") $spv.Name) -Force
    }

    Copy-Item -LiteralPath $readmePath -Destination (Join-Path $stageDir "README.md") -Force
    Copy-Item -LiteralPath $iniExamplePath -Destination (Join-Path $stageDir "OptiScaler-openreflex.ini.example") -Force
    Copy-Item -LiteralPath $licensePath -Destination (Join-Path $stageDir "LICENSE-OpenReflex-MIT.txt") -Force
    Copy-Item -LiteralPath $patchPath -Destination (Join-Path $stageDir "optiscaler-7c16370.patch") -Force

    $notice = @"
Open Reflex + OptiScaler Bundle Licensing Notice
================================================

- Open Reflex files (open_latewarp_provider.dll, open_latewarp_provider_vk.dll,
  shaders/*.spv, optiscaler_bridge*.hpp, README.md, OptiScaler-openreflex.ini.example)
  are licensed under the MIT License (see LICENSE-OpenReflex-MIT.txt).

- OptiScaler.dll (when included) and optiscaler-7c16370.patch contain/modify
  OptiScaler source code licensed under the GNU General Public License v3.0 (GPL-3.0).
  Upstream source: https://github.com/optiscaler/OptiScaler/tree/7c1637024a855841db088d96e5eb40f22ab5317f
  Corresponding bridge patch is included in this archive (optiscaler-7c16370.patch).
"@
    Set-Content -LiteralPath (Join-Path $stageDir "LICENSING.txt") -Value $notice -Encoding UTF8

    $hashLines = Get-ChildItem -LiteralPath $stageDir -Recurse -File |
        Sort-Object FullName |
        ForEach-Object {
            $rel = $_.FullName.Substring($stageDir.Length + 1).Replace("\", "/")
            $hash = (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
            "$hash  $rel"
        }
    Set-Content -LiteralPath (Join-Path $stageDir "SHA256SUMS.txt") -Value $hashLines -Encoding ASCII

    $outParent = Split-Path -Parent $OutputZip
    if ($outParent -and -not (Test-Path -LiteralPath $outParent)) {
        New-Item -ItemType Directory -Force -Path $outParent | Out-Null
    }
    if (Test-Path -LiteralPath $OutputZip) {
        Remove-Item -LiteralPath $OutputZip -Force
    }

    Add-Type -AssemblyName System.IO.Compression
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $zip = [System.IO.Compression.ZipFile]::Open($OutputZip, [System.IO.Compression.ZipArchiveMode]::Create)
    try {
        $filesToAdd = Get-ChildItem -LiteralPath $stageDir -Recurse -File | Sort-Object FullName
        foreach ($file in $filesToAdd) {
            # Always emit POSIX '/' separators for Linux/Proton/7-Zip and SHA256SUMS.txt compatibility.
            $entryName = $file.FullName.Substring($stageDir.Length + 1).Replace("\", "/")
            [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
                $zip, $file.FullName, $entryName, [System.IO.Compression.CompressionLevel]::Optimal) | Out-Null
        }
    }
    finally {
        $zip.Dispose()
    }
    $zipItem = Get-Item -LiteralPath $OutputZip
    Write-Host ("Packaged: {0} ({1:N0} bytes, OptiScalerIncluded={2}, SpvCount={3})" -f $zipItem.FullName, $zipItem.Length, $hasOptiScaler, $spvFiles.Count)
}
finally {
    if (Test-Path -LiteralPath $stageDir) {
        Remove-Item -LiteralPath $stageDir -Recurse -Force -ErrorAction SilentlyContinue
    }
}
