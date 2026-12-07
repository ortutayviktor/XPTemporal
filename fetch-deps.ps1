# Downloads the two SDKs that can't live in this repo into third_party/:
#   - NVIDIA DLSS SDK 310.9.16 (NVIDIA's license doesn't allow it in an open-source repo)
#   - X-Plane Plugin SDK 4.3.0
# The DLSS download is a ~700 MB zip; only include/, the static NGX lib, nvngx_dlss.dll and
# the license are kept.
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'   # Invoke-WebRequest is very slow with the progress bar
$tp = Join-Path $PSScriptRoot "third_party"
$tmp = Join-Path $tp "_download"
New-Item -ItemType Directory -Force $tmp | Out-Null

function Get-Zip($url, $zip) {
    if (-not (Test-Path $zip)) {
        Write-Host "Downloading $url"
        Invoke-WebRequest $url -OutFile "$zip.part"
        Move-Item "$zip.part" $zip
    }
}

# --- X-Plane SDK
if (-not (Test-Path "$tp\xpsdk\SDK\CHeaders\XPLM\XPLMPlugin.h")) {
    $zip = "$tmp\XPSDK430.zip"
    Get-Zip "https://developer.x-plane.com/wp-content/plugins/code-sample-generation/sdk_zip_files/XPSDK430.zip" $zip
    Expand-Archive $zip "$tp\xpsdk" -Force
    Write-Host "X-Plane SDK -> third_party\xpsdk\SDK"
}

# --- NVIDIA DLSS SDK
if (-not (Test-Path "$tp\dlss\lib\nvsdk_ngx_s.lib")) {
    $zip = "$tmp\dlss-310.9.16.zip"
    Get-Zip "https://github.com/NVIDIA/DLSS/archive/refs/tags/v310.9.16.zip" $zip
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $want = @{
        'DLSS-310.9.16/LICENSE.txt'                                = 'lib\LICENSE.txt'
        'DLSS-310.9.16/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib'      = 'lib\nvsdk_ngx_s.lib'
        'DLSS-310.9.16/lib/Windows_x86_64/rel/nvngx_dlss.dll'       = 'lib\nvngx_dlss.dll'
    }
    $z = [IO.Compression.ZipFile]::OpenRead($zip)
    try {
        foreach ($e in $z.Entries) {
            $rel = $null
            if ($want.ContainsKey($e.FullName)) { $rel = $want[$e.FullName] }
            elseif ($e.FullName -like 'DLSS-310.9.16/include/*' -and $e.Name) { $rel = 'include\' + $e.Name }
            if (-not $rel) { continue }
            $dst = Join-Path "$tp\dlss" $rel
            New-Item -ItemType Directory -Force (Split-Path $dst) | Out-Null
            [IO.Compression.ZipFileExtensions]::ExtractToFile($e, $dst, $true)
        }
    } finally { $z.Dispose() }
    if (-not (Test-Path "$tp\dlss\lib\nvngx_dlss.dll")) { throw "DLSS SDK layout changed - nvngx_dlss.dll not found in the zip" }
    Write-Host "DLSS SDK -> third_party\dlss"
}

Remove-Item -Recurse -Force $tmp
Write-Host "Done. Now run build.ps1."
