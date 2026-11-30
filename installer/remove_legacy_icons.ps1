# Copyright 2026, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# Remove the launcher icons this demo used to install under GENERIC names
# (icon.png / icon_sbs.png) into the shared registered-apps folder
# (%ProgramData%\DisplayXR\apps). That folder holds every DisplayXR app's
# manifest + icons, so a generic name can belong to another app — the
# modelviewer demo once clobbered ours with its own icon.png.
#
# A file is deleted only when BOTH hold:
#   1. its SHA-256 equals an icon this demo actually shipped under that name
#      (so it is our file, not another app's that happens to share the name);
#   2. no other *.displayxr.json in the folder references it (so no app's
#      launcher tile loses its icon — the shell rejects an app whose icon is
#      missing).
# Anything else is left alone and logged.
#
# Run by the installer (after it writes the per-app-named icons + manifest)
# and by the uninstaller.

param(
    [Parameter(Mandatory = $true)][string]$AppsDir,
    [Parameter(Mandatory = $true)][string]$OwnManifest
)

$ErrorActionPreference = 'Stop'

# Every blob ever shipped under these names (git history of
# windows/displayxr/ and macos/displayxr/ before the rename).
$known = @{
    'icon.png'     = @(
        '55575932ADC597A886B0D3489716854CE78C563C2A2CA7500A048D163AC98713',
        '0A43D0578431F169ECC7A24E3CAA8606B3C320385025CC8F74C8371475878967')
    'icon_sbs.png' = @(
        'B69CEBB4C21A788AE140D96A834D499D56E3C5F71BB7500FBC7FF5DFD66F70DC',
        '7D38B3766B061D58E3D4F1EE3058A59159D22C9E32A2C3820F3A272F6F6EF4DF')
}

if (-not (Test-Path -LiteralPath $AppsDir -PathType Container)) { exit 0 }

$others = @(Get-ChildItem -LiteralPath $AppsDir -Filter '*.displayxr.json' -File |
    Where-Object { $_.Name -ne $OwnManifest })

foreach ($name in $known.Keys) {
    $path = Join-Path $AppsDir $name
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { continue }

    $hash = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash
    if ($known[$name] -notcontains $hash) {
        Write-Output "legacy icon ${name}: kept (content is not this demo's)"
        continue
    }

    $needle = '"' + $name + '"'
    $claimedBy = $others | Where-Object {
        (Get-Content -LiteralPath $_.FullName -Raw).IndexOf($needle,
            [StringComparison]::OrdinalIgnoreCase) -ge 0
    } | Select-Object -First 1
    if ($claimedBy) {
        Write-Output "legacy icon ${name}: kept (referenced by $($claimedBy.Name))"
        continue
    }

    Remove-Item -LiteralPath $path -Force
    Write-Output "legacy icon ${name}: removed"
}
exit 0
