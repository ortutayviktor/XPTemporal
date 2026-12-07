# Builds XPTemporal and puts the ready-to-install plugin folder in dist\XPTemporal\
# plus a zip next to it.
#
#   .\fetch-deps.ps1          (once: downloads the DLSS SDK and the X-Plane SDK)
#   .\build.ps1               (needs Visual Studio 2022 with C++, CMake and Ninja)
#
# Nothing is installed. To install, run dist\XPTemporal\Install.cmd (see README.md).
param([string]$Version = "0.1.0")
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) { throw "vswhere.exe not found - install Visual Studio 2022 with the C++ workload" }
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
if (-not $vs) { throw "No Visual Studio with C++ tools found" }
$vcvars = Join-Path $vs "VC\Auxiliary\Build\vcvars64.bat"

cmd /c "`"$vcvars`" >nul && cmake -S `"$root`" -B `"$root\build`" -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build `"$root\build`""
if ($LASTEXITCODE -ne 0) { throw "build failed" }

# Offline check that the shader still compiles with the engine's FX compiler
& "$root\build\XPTFxCheck.exe" "$root\shaders\XPTemporal.fx" "$root\shaders" 1920 1080 | Out-Null
if ($LASTEXITCODE -ne 0) { throw "shaders\XPTemporal.fx does not compile" }

# ---- package
$dist = Join-Path $root "dist"
$pkg = Join-Path $dist "XPTemporal"
if (Test-Path $pkg) { Remove-Item -Recurse -Force $pkg }
foreach ($d in "win_x64", "layer", "dlss", "shaders") { New-Item -ItemType Directory -Force "$pkg\$d" | Out-Null }
Copy-Item "$root\build\XPTemporal.xpl" "$pkg\win_x64\"
Copy-Item "$root\build\XPTLayer.dll" "$pkg\layer\"
Copy-Item "$root\package\layer\*.json" "$pkg\layer\"
Copy-Item "$root\third_party\dlss\lib\nvngx_dlss.dll" "$pkg\dlss\"
Copy-Item "$root\third_party\dlss\lib\LICENSE.txt" "$pkg\dlss\NVIDIA_DLSS_LICENSE.txt"
Copy-Item "$root\shaders\XPTemporal.fx", "$root\shaders\ReShade.fxh" "$pkg\shaders\"
Copy-Item "$root\third_party\reshadefx\LICENSE.md" "$pkg\shaders\ReShadeFX_LICENSE.md"
Copy-Item "$root\package\Install.cmd", "$root\package\Uninstall.cmd", "$root\package\install.ps1", "$root\package\README.txt" "$pkg\"
Copy-Item "$root\LICENSE" "$pkg\LICENSE.txt"
Copy-Item "$root\THIRD_PARTY_NOTICES.md" "$pkg\"

$zip = Join-Path $dist "XPTemporal-$Version.zip"
if (Test-Path $zip) { Remove-Item $zip }
Compress-Archive -Path $pkg -DestinationPath $zip
Write-Host "Package: $pkg"
Write-Host "Zip:     $zip"
