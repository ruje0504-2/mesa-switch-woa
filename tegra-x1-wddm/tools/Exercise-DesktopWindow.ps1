# SPDX-License-Identifier: MIT
param(
    [Parameter(Mandatory)][string]$OutputPrefix,
    [ValidateRange(3,400)][int]$DurationSeconds=360,
    [string]$CandidateVersion='0.1.0.161',
    [switch]$FullInteraction
)
# Keep the D3D10 trial entry point and share the window visibility checks.
$ErrorActionPreference='Stop'
& (Join-Path $PSScriptRoot 'tgd3d-trial/Exercise-DesktopWindow.ps1') -OutputPrefix $OutputPrefix -DurationSeconds $DurationSeconds -CandidateVersion $CandidateVersion -FullInteraction:$FullInteraction
if(!$?){exit 1}
