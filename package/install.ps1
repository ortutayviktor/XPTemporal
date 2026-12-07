# XPTemporal installer / uninstaller. Run it through Install.cmd / Uninstall.cmd.
#
# What it does: registers XPTemporal's layer (layer\XPTLayer.dll) with the Windows Vulkan and
# OpenXR loaders, machine-wide (HKLM). That needs admin rights, so the script asks for them.
# HKLM is required: X-Plane started from Steam does not pick up per-user (HKCU) layers.
#
#   HKLM\SOFTWARE\Khronos\Vulkan\ImplicitLayers          <this folder>\layer\XPTLayer.json   = 0
#   HKLM\SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit    <this folder>\layer\XPTXrLayer.json = 0
#
# -Uninstall removes those entries (and any older XPTemporal entries). It does not delete files.
param([switch]$Uninstall)
$ErrorActionPreference = 'Stop'

$me = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
if (-not $me.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    $argList = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$PSCommandPath`"")
    if ($Uninstall) { $argList += '-Uninstall' }
    try { Start-Process powershell -Verb RunAs -ArgumentList $argList -Wait }
    catch { Write-Host "Admin rights are needed (Windows asked and it was declined)."; Read-Host "Press Enter to close" }
    exit
}

$plug = $PSScriptRoot
$vkJson = Join-Path $plug "layer\XPTLayer.json"
$xrJson = Join-Path $plug "layer\XPTXrLayer.json"
$keys = @(
    @{ Path = "HKLM:\SOFTWARE\Khronos\Vulkan\ImplicitLayers";       Json = $vkJson; Leaf = "\layer\XPTLayer.json" },
    @{ Path = "HKLM:\SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit"; Json = $xrJson; Leaf = "\layer\XPTXrLayer.json" }
)
$userKeys = @("HKCU:\SOFTWARE\Khronos\Vulkan\ImplicitLayers", "HKCU:\SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit")

# Removes XPTemporal entries from a key, except the one named $keep.
function Remove-Old($path, $leaf, $keep) {
    if (-not (Test-Path $path)) { return }
    $props = (Get-Item $path).Property
    foreach ($name in $props) {
        if ($name -like "*\XPTemporal$leaf" -and $name -ne $keep) {
            Remove-ItemProperty -Path $path -Name $name
            Write-Host "  removed $name"
        }
    }
}

try {
    if ($Uninstall) {
        Write-Host "Removing XPTemporal's layer registration..."
        foreach ($k in $keys) {
            Remove-Old $k.Path $k.Leaf $null
            foreach ($u in $userKeys) { Remove-Old $u $k.Leaf $null }
        }
        Write-Host ""
        Write-Host "Done. X-Plane no longer loads XPTemporal's layer."
        Write-Host "To remove XPTemporal completely, delete this folder:"
        Write-Host "  $plug"
    } else {
        $xpRoot = Split-Path (Split-Path (Split-Path $plug -Parent) -Parent) -Parent
        if ((Split-Path $plug -Leaf) -ne "XPTemporal") {
            Write-Host "WARNING: this folder must be called XPTemporal (it is '$(Split-Path $plug -Leaf)')."
            Write-Host "         Rename it to X-Plane 12\Resources\plugins\XPTemporal and run Install.cmd again."
            Read-Host "Press Enter to close"
            exit 1
        }
        if (-not (Test-Path (Join-Path $xpRoot "X-Plane.exe"))) {
            Write-Host "WARNING: this folder does not look like X-Plane 12\Resources\plugins\XPTemporal."
            Write-Host "         Copy the XPTemporal folder into X-Plane 12\Resources\plugins first, then run Install.cmd from there."
            Read-Host "Press Enter to close"
            exit 1
        }
        foreach ($f in $vkJson, $xrJson, (Join-Path $plug "layer\XPTLayer.dll")) {
            if (-not (Test-Path $f)) { throw "Missing $f - the package is incomplete" }
        }
        # Files from a downloaded zip carry a "downloaded from the internet" mark; clear it.
        Get-ChildItem $plug -Recurse -File | Unblock-File -ErrorAction SilentlyContinue

        Write-Host "Registering XPTemporal's layer for X-Plane in"
        Write-Host "  $xpRoot"
        foreach ($k in $keys) {
            if (-not (Test-Path $k.Path)) { New-Item -Path $k.Path -Force | Out-Null }
            Remove-Old $k.Path $k.Leaf $k.Json                              # an older install somewhere else
            foreach ($u in $userKeys) { Remove-Old $u $k.Leaf $null }      # never load it twice
            New-ItemProperty -Path $k.Path -Name $k.Json -Value 0 -PropertyType DWord -Force | Out-Null
            Write-Host "  $($k.Path)"
            Write-Host "    $($k.Json)"
        }
        Write-Host ""
        Write-Host "Done. Start X-Plane as usual (Steam is fine)."
        Write-Host "In the sim: Plugins > XPTemporal > Settings..."
    }
} catch {
    Write-Host ""
    Write-Host "FAILED: $($_.Exception.Message)"
}
Write-Host ""
Read-Host "Press Enter to close"
